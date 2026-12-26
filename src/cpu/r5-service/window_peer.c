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
 * edge indices (u16) and the u32 total weight, for the experiment's checks.
 *
 * With MICROBLOSSOM_WINDOW_PEER_RTL set, the service's accelerator accesses go to the
 * generated accelerator RTL in Verilator (the Scala MicroBlossomHost over its TCP protocol,
 * as the RTL co-simulation of the R5 decoder does), with the seven-register window mapped
 * to the accelerator's AXI4 map as microblossom_coprocessor_mmio.sv does. The correction
 * reported for the checks comes from the software accelerator, or from the RTL with
 * MICROBLOSSOM_WINDOW_PEER_EDGES=rtl. Inputs: JAVA, MICROBLOSSOM_SCALA_JAR,
 * MICROBLOSSOM_SIM_WORKDIR, MICROBLOSSOM_JAVA_HEAP, MICROBLOSSOM_RTL_GRAPH (graph.json) and
 * MICROBLOSSOM_RTL_CONFIG (the simulator's named configuration values, one per line). */
#include "service.h"

#include "microblossom_rust_service.h"
#include "microblossom_window_table.h"
#include "qshell_abi_generated.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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
static FILE *rtl_in;
static FILE *rtl_out;

static uint64_t rtl_native(uint16_t offset) {
    switch (offset) {
    case 0x000: return 0x000008u;
    case 0x008: return 0x000010u;
    case 0x010: return 0x001000u;
    case 0x018: return 0x020000u;
    case 0x020: return 0x020010u;
    case 0x028: return 0x020020u;
    case 0x030: return 0x020028u;
    default: return UINT64_MAX;
    }
}

static bool rtl_read64(uint16_t offset, uint64_t *value) {
    char line[128];
    const uint64_t address = rtl_native(offset);
    if (address == UINT64_MAX) {
        return false;
    }
    fprintf(rtl_out, "read(8, %llu)\n", (unsigned long long)address);
    fflush(rtl_out);
    if (fgets(line, sizeof(line), rtl_in) == (void *)0) {
        return false;
    }
    *value = strtoull(line, (void *)0, 10);
    return true;
}

static bool rtl_write64(uint16_t offset, uint64_t value, uint8_t strobe) {
    const uint64_t address = rtl_native(offset);
    unsigned bytes;
    if (address == UINT64_MAX) {
        return false;
    }
    if (strobe == 0xffu) {
        bytes = 8u;
    } else if (strobe == 0x03u) {
        bytes = 2u;
        value &= 0xffffu;
    } else {
        return false;
    }
    fprintf(rtl_out, "write(%u, %llu, %llu)\n", bytes, (unsigned long long)address,
            (unsigned long long)value);
    fflush(rtl_out);
    return true;
}

static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    long length;
    char *text;
    if (file == (void *)0 || fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0) {
        return (void *)0;
    }
    rewind(file);
    text = malloc((size_t)length + 1u);
    if (text == (void *)0 || fread(text, 1u, (size_t)length, file) != (size_t)length) {
        return (void *)0;
    }
    text[length] = 0;
    fclose(file);
    return text;
}

/* Starts the Scala simulator host and hands it the graph and configuration. */
static bool rtl_open(void) {
    const char *java = getenv("JAVA");
    const char *jar = getenv("MICROBLOSSOM_SCALA_JAR");
    const char *work = getenv("MICROBLOSSOM_SIM_WORKDIR");
    const char *heap = getenv("MICROBLOSSOM_JAVA_HEAP");
    const char *graph_path = getenv("MICROBLOSSOM_RTL_GRAPH");
    const char *config_path = getenv("MICROBLOSSOM_RTL_CONFIG");
    char *graph;
    char *config;
    char line[256];
    char port_text[16];
    char name[64];
    char heap_flag[32];
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int listener;
    int socket_fd;
    pid_t child;

    if (java == (void *)0 || jar == (void *)0 || work == (void *)0 || graph_path == (void *)0 ||
        config_path == (void *)0) {
        fprintf(stderr, "window peer: the RTL backend needs its environment\n");
        return false;
    }
    graph = read_file(graph_path);
    config = read_file(config_path);
    if (graph == (void *)0 || config == (void *)0) {
        return false;
    }
    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(listener, 1) != 0 ||
        getsockname(listener, (struct sockaddr *)&address, &length) != 0) {
        return false;
    }
    snprintf(port_text, sizeof(port_text), "%u", (unsigned)ntohs(address.sin_port));
    snprintf(name, sizeof(name), "windowpeer%ld", (long)getpid());
    snprintf(heap_flag, sizeof(heap_flag), "-Xmx%s", heap != (void *)0 ? heap : "16G");
    fprintf(stderr, "window peer: RTL simulation %s/simWorkspace/MicroBlossomHost/%s\n", work, name);
    child = fork();
    if (child == 0) {
        /* The simulator's output must not reach the answer pipe. */
        dup2(STDERR_FILENO, STDOUT_FILENO);
        if (chdir(work) != 0) {
            _exit(127);
        }
        execl(java, java, heap_flag, "-cp", jar, "microblossom.MicroBlossomHost", "127.0.0.1",
              port_text, name, (char *)0);
        _exit(127);
    }
    if (child < 0 || (socket_fd = accept(listener, (void *)0, (void *)0)) < 0) {
        return false;
    }
    close(listener);
    rtl_in = fdopen(socket_fd, "r");
    rtl_out = fdopen(dup(socket_fd), "w");
    if (rtl_in == (void *)0 || rtl_out == (void *)0 || fgets(line, sizeof(line), rtl_in) == (void *)0 ||
        strcmp(line, "MicroBlossomHost v0.0.1, ask for decoding graph\n") != 0) {
        fprintf(stderr, "window peer: simulator handshake failed\n");
        return false;
    }
    fprintf(rtl_out, "%s\n", graph);
    fputs(config, rtl_out);
    fflush(rtl_out);
    if (fgets(line, sizeof(line), rtl_in) == (void *)0 || strcmp(line, "simulation started\n") != 0) {
        fprintf(stderr, "window peer: simulator did not start\n");
        return false;
    }
    free(graph);
    free(config);
    return true;
}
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
    if (rtl_in != (void *)0) {
        return rtl_read64(offset, value) ? CYT_PROVIDER_OK : CYT_PROVIDER_BUS_ERROR;
    }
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
    if (rtl_out != (void *)0) {
        return rtl_write64(offset, value, strobe) ? CYT_PROVIDER_OK : CYT_PROVIDER_BUS_ERROR;
    }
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

static uint16_t peer_rtl_read64(void *context, uint16_t offset, uint64_t *value) {
    (void)context;
    return rtl_read64(offset, value) ? 0u : 1u;
}

static uint16_t peer_rtl_write64(void *context, uint16_t offset, uint64_t value, uint8_t strobe) {
    (void)context;
    return rtl_write64(offset, value, strobe) ? 0u : 1u;
}

/* The decoder's correction of the window in `record` (a request): on the accelerator the
 * service used (MICROBLOSSOM_WINDOW_PEER_EDGES=rtl) or on the software accelerator. */
static void write_edges(const uint8_t *record) {
    static uint8_t defects[2u * MICROBLOSSOM_MAX_DEFECTS];
    static uint16_t edges[MICROBLOSSOM_MAX_CORRECTION_EDGES];
    const uint8_t *payload = record + QSHELL_HEADER_BYTES;
    const uint16_t window = (uint16_t)(payload[4] | (payload[5] << 8u));
    const char *source = getenv("MICROBLOSSOM_WINDOW_PEER_EDGES");
    const bool rtl = rtl_in != (void *)0 && source != (void *)0 && strcmp(source, "rtl") == 0;
    const struct microblossom_rust_mmio mmio = {
        .context = accelerator,
        .read64 = rtl ? peer_rtl_read64 : peer_read64,
        .write64 = rtl ? peer_rtl_write64 : peer_write64};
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
    if (getenv("MICROBLOSSOM_WINDOW_PEER_RTL") != (void *)0 && !rtl_open()) {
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
