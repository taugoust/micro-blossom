/* Hosted window service: the R5 service (service.c, MICROBLOSSOM_WINDOW_SERVICE) with the
 * Rust decoder and the software accelerator, behind a byte pipe.
 *
 * Each request on stdin is a u32 little-endian length followed by a QShell window
 * request record; each answer on stdout is a u32 length followed by the correction record
 * the service sent (length 0 when the service failed the job). The service runs its real
 * step loop: the provider below hands it the request, the service decodes, builds the
 * correction and sends it, exactly as on the R5. Only the transport and the accelerator
 * (software model instead of the RTL) differ.
 *
 * With MICROBLOSSOM_WINDOW_PEER_EDGES set, every answer is followed by the decoder's
 * correction for the same window (decoded again, deterministically): u16 edge count, the
 * edge indices (u16) and the u32 total weight, for the experiment's checks. */
#include "service.h"

#include "microblossom_rust_service.h"
#include "microblossom_window_table.h"
#include "qshell_abi_generated.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(MICROBLOSSOM_WINDOW_SERVICE) || !defined(MICROBLOSSOM_RUST_SOFTWARE_ACCELERATOR_LINKED)
#error "the window peer is the hosted window service model"
#endif

extern void *microblossom_rust_software_accelerator_create(void);
extern uint16_t microblossom_rust_software_accelerator_read64(void *context, uint16_t offset,
                                                              uint64_t *value);
extern uint16_t microblossom_rust_software_accelerator_write64(void *context, uint16_t offset,
                                                               uint64_t value, uint8_t strobe);
extern uint16_t microblossom_rust_software_accelerator_edge(uint16_t edge_index, uint16_t *left,
                                                            uint16_t *right, uint16_t *weight);

void print_char(char value) { (void)value; }

static void *accelerator;
static uint8_t request[MICROBLOSSOM_PACKET_STORAGE_BYTES];
static size_t request_length;
static bool request_pending;
static uint8_t sent[MICROBLOSSOM_PACKET_STORAGE_BYTES];
static size_t sent_length;
static bool sent_valid;
static unsigned long long operations;

enum cyt_provider_result cyt_provider_app_read64(cyt_provider *provider, uint16_t offset,
                                                 uint64_t *value,
                                                 struct cyt_provider_wait *wait) {
    (void)provider;
    (void)wait;
    ++operations;
    return microblossom_rust_software_accelerator_read64(accelerator, offset, value) == 0u
               ? CYT_PROVIDER_OK
               : CYT_PROVIDER_BUS_ERROR;
}

enum cyt_provider_result cyt_provider_app_write64(cyt_provider *provider, uint16_t offset,
                                                  uint64_t value, uint8_t strobe,
                                                  struct cyt_provider_wait *wait) {
    (void)provider;
    (void)wait;
    ++operations;
    return microblossom_rust_software_accelerator_write64(accelerator, offset, value,
                                                          strobe) == 0u
               ? CYT_PROVIDER_OK
               : CYT_PROVIDER_BUS_ERROR;
}

void cyt_provider_install_r5_transport(void) {}

static const struct cyt_provider_identity identity = {
    .protocol_version = 1u,
    .stream_abi = 1u,
    .mmio_abi = 1u,
    .receive_depth = 4u,
    .transmit_depth = 4u,
    .max_packet_beats = CYT_PROVIDER_MAX_PACKET_BEATS,
    .data_words_per_beat = 16u,
    .endpoint_generation = 7u,
};

enum cyt_provider_result cyt_provider_open(const struct cyt_provider_firmware_identity *firmware,
                                           cyt_provider **provider,
                                           struct cyt_provider_identity *out) {
    (void)firmware;
    *provider = (cyt_provider *)(uintptr_t)1u;
    *out = identity;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_refresh_binding(cyt_provider *provider) {
    (void)provider;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_read_status(cyt_provider *provider,
                                                  struct cyt_provider_status *status) {
    (void)provider;
    memset(status, 0, sizeof(*status));
    status->endpoint_generation = 7u;
    status->binding_generation = 11u;
    status->available = true;
    status->healthy = true;
    status->selected = true;
    status->generation_acknowledged = true;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_receive(cyt_provider *provider, void *buffer,
                                              size_t capacity, size_t *length,
                                              struct cyt_provider_packet_metadata *metadata,
                                              struct cyt_provider_wait *wait) {
    size_t beat;
    (void)provider;
    (void)wait;
    if (!request_pending) {
        return CYT_PROVIDER_WOULD_BLOCK;
    }
    if (capacity < request_length) {
        return CYT_PROVIDER_BUFFER_TOO_SMALL;
    }
    request_pending = false;
    memcpy(buffer, request, request_length);
    *length = request_length;
    memset(metadata, 0, sizeof(*metadata));
    metadata->beat_count = (uint16_t)((request_length + QSHELL_BEAT_BYTES - 1u) / QSHELL_BEAT_BYTES);
    for (beat = 0u; beat < metadata->beat_count; ++beat) {
        metadata->beat_id[beat] = 5u;
    }
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_send(cyt_provider *provider, const void *buffer,
                                           size_t length,
                                           const struct cyt_provider_packet_metadata *metadata,
                                           struct cyt_provider_wait *wait) {
    (void)provider;
    (void)wait;
    assert(length <= sizeof(sent));
    assert(metadata->beat_count == (length + QSHELL_BEAT_BYTES - 1u) / QSHELL_BEAT_BYTES);
    memcpy(sent, buffer, length);
    sent_length = length;
    sent_valid = true;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_send_complete(cyt_provider *provider,
                                                    struct cyt_provider_wait *wait) {
    (void)provider;
    (void)wait;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_set_idle(cyt_provider *provider, bool idle) {
    (void)provider;
    (void)idle;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_ack_quiesce(cyt_provider *provider) {
    (void)provider;
    return CYT_PROVIDER_OK;
}

enum cyt_provider_result cyt_provider_report_fault(cyt_provider *provider, uint16_t code,
                                                   uint16_t detail) {
    (void)provider;
    (void)code;
    (void)detail;
    return CYT_PROVIDER_OK;
}

static bool read_exact(void *buffer, size_t length) {
    return fread(buffer, 1u, length, stdin) == length;
}

static void write_answer(const uint8_t *bytes, uint32_t length) {
    uint8_t prefix[4] = {(uint8_t)length, (uint8_t)(length >> 8u), (uint8_t)(length >> 16u),
                         (uint8_t)(length >> 24u)};
    fwrite(prefix, 1u, 4u, stdout);
    if (length != 0u) {
        fwrite(bytes, 1u, length, stdout);
    }
    fflush(stdout);
}

static uint16_t peer_read64(void *context, uint16_t offset, uint64_t *value) {
    return microblossom_rust_software_accelerator_read64(context, offset, value);
}

static uint16_t peer_write64(void *context, uint16_t offset, uint64_t value, uint8_t strobe) {
    return microblossom_rust_software_accelerator_write64(context, offset, value, strobe);
}

/* The decoder's correction of the window in `record` (a request). */
static void write_edges(const uint8_t *record) {
    static uint8_t defects[2u * MICROBLOSSOM_MAX_DEFECTS];
    static uint16_t edges[MICROBLOSSOM_MAX_CORRECTION_EDGES];
    const uint8_t *payload = record + QSHELL_HEADER_BYTES;
    const uint16_t window = (uint16_t)(payload[4] | (payload[5] << 8u));
    const struct microblossom_rust_mmio mmio = {
        .context = accelerator, .read64 = peer_read64, .write64 = peer_write64};
    uint16_t count = 0u;
    uint16_t edge_count = 0u;
    uint16_t ops = 0u;
    uint32_t weight = 0u;
    uint8_t out[2];
    size_t bit;
    uint16_t index;
    if (window < MICROBLOSSOM_WINDOW_COUNT) {
        for (bit = 0u; bit < microblossom_window_detectors[window]; ++bit) {
            const uint16_t vertex = microblossom_window_vertex_of_detector[window][bit];
            if ((payload[8u + bit / 8u] >> (bit % 8u)) & 1u && vertex != MICROBLOSSOM_WINDOW_NO_VERTEX) {
                defects[2u * count] = (uint8_t)vertex;
                defects[2u * count + 1u] = (uint8_t)(vertex >> 8u);
                ++count;
            }
        }
        if (microblossom_rust_service_decode(&mmio, defects, count, edges,
                                             MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count,
                                             &ops) != 0u) {
            edge_count = 0u;
        }
    }
    out[0] = (uint8_t)edge_count;
    out[1] = (uint8_t)(edge_count >> 8u);
    fwrite(out, 1u, 2u, stdout);
    for (index = 0u; index < edge_count; ++index) {
        uint16_t left;
        uint16_t right;
        uint16_t w;
        out[0] = (uint8_t)edges[index];
        out[1] = (uint8_t)(edges[index] >> 8u);
        fwrite(out, 1u, 2u, stdout);
        if (microblossom_rust_software_accelerator_edge(edges[index], &left, &right, &w) == 0u) {
            weight += w;
        }
    }
    {
        uint8_t w4[4] = {(uint8_t)weight, (uint8_t)(weight >> 8u), (uint8_t)(weight >> 16u),
                         (uint8_t)(weight >> 24u)};
        fwrite(w4, 1u, 4u, stdout);
    }
    fflush(stdout);
}

int main(void) {
    static uint8_t copy[MICROBLOSSOM_PACKET_STORAGE_BYTES];
    const bool edges = getenv("MICROBLOSSOM_WINDOW_PEER_EDGES") != (void *)0;
    static const struct cyt_provider_firmware_identity firmware = {
        .runtime_abi = 1u,
        .firmware_abi = 1u,
        .image_identity = {0u},
    };
    struct microblossom_service_runtime runtime;
    enum microblossom_service_step_result step;
    unsigned binding;

    accelerator = microblossom_rust_software_accelerator_create();
    if (accelerator == (void *)0) {
        return 2;
    }
    microblossom_service_runtime_init(&runtime);
    for (binding = 0u; binding < 8u && runtime.connection != MICROBLOSSOM_SERVICE_BOUND; ++binding) {
        (void)microblossom_service_step(&runtime, &firmware);
    }
    if (runtime.connection != MICROBLOSSOM_SERVICE_BOUND) {
        fprintf(stderr, "window peer: service did not bind\n");
        return 2;
    }
    for (;;) {
        uint8_t prefix[4];
        uint32_t length;
        if (!read_exact(prefix, 4u)) {
            break;
        }
        length = (uint32_t)prefix[0] | ((uint32_t)prefix[1] << 8u) |
                 ((uint32_t)prefix[2] << 16u) | ((uint32_t)prefix[3] << 24u);
        if (length > sizeof(request) || !read_exact(request, length)) {
            fprintf(stderr, "window peer: bad request\n");
            return 2;
        }
        request_length = length;
        request_pending = true;
        memcpy(copy, request, length);
        sent_valid = false;
        do {
            step = microblossom_service_step(&runtime, &firmware);
        } while (step == MICROBLOSSOM_SERVICE_WAITING && request_pending);
        if (step == MICROBLOSSOM_SERVICE_RESPONSE_SENT && sent_valid) {
            write_answer(sent, (uint32_t)sent_length);
        } else {
            write_answer(sent, 0u);
            if (runtime.connection != MICROBLOSSOM_SERVICE_BOUND) {
                fprintf(stderr, "window peer: service lost its binding\n");
                return 2;
            }
        }
        if (edges) {
            write_edges(copy);
        }
    }
    fprintf(stderr, "window peer: accelerator operations %llu\n", operations);
    return 0;
}
