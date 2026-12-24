#include "service.h"

#include "provider_platform.h"
#include "qshell_abi_generated.h"
#include "microblossom_schema.h"

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
#include "microblossom_rust_service.h"
#endif

#if defined(MICROBLOSSOM_PRODUCTION_FIRMWARE) && \
    !defined(MICROBLOSSOM_RUST_DECODER_LINKED)
#error "graph-specific production firmware requires the Rust decoder archive"
#endif
#if defined(MICROBLOSSOM_PRODUCTION_FIRMWARE) && \
    defined(MICROBLOSSOM_TEST_SMOKE_DECODER)
#error "the test-only smoke decoder is forbidden in production firmware"
#endif
#if defined(MICROBLOSSOM_RUST_SOFTWARE_ACCELERATOR_LINKED) && \
    !defined(MICROBLOSSOM_SERVICE_MODEL)
#error "the software accelerator is restricted to hosted service models"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REQUEST_MAGIC UINT32_C(0x314a424d)
#define RESULT_MAGIC UINT32_C(0x3152424d)
#define SERVICE_VERSION UINT16_C(1)
#define REQUEST_PREFIX_BYTES 40u
#define RESPONSE_PREFIX_BYTES 44u
#define MMIO_POLLS UINT32_C(4096)
#if defined(MICROBLOSSOM_TEST_SMOKE_DECODER)
#define MMIO_HARDWARE_INFO UINT16_C(0x000)
#define MMIO_INSTRUCTION UINT16_C(0x010)
#define MMIO_CLEAR_GROWN UINT16_C(0x018)
#define MMIO_MAXIMUM_GROWTH UINT16_C(0x020)
#define MMIO_READOUT_LOW UINT16_C(0x028)
#define MMIO_READOUT_HIGH UINT16_C(0x030)
#define ACCELERATOR_VERSION UINT32_C(0x240123c0)
#define INSTRUCTION_RESET UINT32_C(0x24)
#endif

#if defined(MICROBLOSSOM_RPU_DIRECT) && \
    !(defined(MICROBLOSSOM_RUST_DECODER_LINKED) || defined(MICROBLOSSOM_TEST_SMOKE_DECODER))
#error "the direct R5 window requires a decoder that issues accelerator accesses"
#endif

#if !defined(CYT_PROVIDER_IDENTITY_WORD_0) || !defined(CYT_PROVIDER_IDENTITY_WORD_1) || \
    !defined(CYT_PROVIDER_IDENTITY_WORD_2) || !defined(CYT_PROVIDER_IDENTITY_WORD_3) || \
    !defined(CYT_PROVIDER_IDENTITY_WORD_4) || !defined(CYT_PROVIDER_IDENTITY_WORD_5) || \
    !defined(CYT_PROVIDER_IDENTITY_WORD_6) || !defined(CYT_PROVIDER_IDENTITY_WORD_7)
#error "The reproducible build must provide the firmware image identity"
#endif

_Static_assert(CYT_PROVIDER_MAX_PACKET_BYTES == MICROBLOSSOM_PACKET_STORAGE_BYTES,
               "firmware and provider packet storage must match");
_Static_assert(CYT_PROVIDER_MAX_PACKET_BEATS * QSHELL_BEAT_BYTES ==
                   MICROBLOSSOM_PACKET_STORAGE_BYTES,
               "provider beat and byte capacities must agree");
_Static_assert(MICROBLOSSOM_REQUEST_PAYLOAD_BYTES ==
                   REQUEST_PREFIX_BYTES + 2u * MICROBLOSSOM_MAX_DEFECTS,
               "request capacity does not match its defect bound");
_Static_assert(MICROBLOSSOM_RESPONSE_PAYLOAD_BYTES ==
                   RESPONSE_PREFIX_BYTES + 2u * MICROBLOSSOM_MAX_CORRECTION_EDGES,
               "response capacity does not match its correction bound");
_Static_assert(MICROBLOSSOM_REQUEST_PACKET_BYTES <=
                   MICROBLOSSOM_REQUEST_BEATS * QSHELL_BEAT_BYTES,
               "request exceeds its beat-rounded CPU storage");
_Static_assert(MICROBLOSSOM_REQUEST_BEATS * QSHELL_BEAT_BYTES <=
                   MICROBLOSSOM_PACKET_STORAGE_BYTES,
               "request storage exceeds provider packet storage");
#if !defined(MICROBLOSSOM_R5_LINK_MAP_ONLY)
_Static_assert(MICROBLOSSOM_RESPONSE_PACKET_BYTES <= MICROBLOSSOM_PACKET_STORAGE_BYTES,
               "response exceeds provider packet storage");
#endif
_Static_assert(MICROBLOSSOM_GRAPH_VIRTUAL_VERTEX_COUNT > 0u,
               "service graph must identify virtual vertices");
_Static_assert(MICROBLOSSOM_GRAPH_NONVIRTUAL_VERTEX_COUNT +
                       MICROBLOSSOM_GRAPH_VIRTUAL_VERTEX_COUNT ==
                   MICROBLOSSOM_GRAPH_VERTEX_COUNT,
               "virtual and non-virtual vertex counts must cover the graph");
_Static_assert(MICROBLOSSOM_MAX_DEFECTS >=
                   MICROBLOSSOM_GRAPH_NONVIRTUAL_VERTEX_COUNT,
               "defect storage must cover every non-virtual vertex");
_Static_assert(MICROBLOSSOM_MAX_DEFECTS <= MICROBLOSSOM_GRAPH_VERTEX_COUNT,
               "defect storage cannot exceed the graph vertex count");
_Static_assert(MICROBLOSSOM_MAX_CORRECTION_EDGES <=
                   MICROBLOSSOM_GRAPH_EDGE_COUNT,
               "correction storage cannot exceed the graph edge count");
_Static_assert(!MICROBLOSSOM_EXACT_GRAPH_CAPACITY ||
                   MICROBLOSSOM_MAX_DEFECTS ==
                       MICROBLOSSOM_GRAPH_NONVIRTUAL_VERTEX_COUNT,
               "exact service defect capacity must match the graph");
_Static_assert(!MICROBLOSSOM_EXACT_GRAPH_CAPACITY ||
                   MICROBLOSSOM_MAX_CORRECTION_EDGES ==
                       MICROBLOSSOM_GRAPH_EDGE_COUNT,
               "exact service correction capacity must match the graph");
_Static_assert(MICROBLOSSOM_VIRTUAL_VERTEX_BITMAP_BYTES ==
                   (MICROBLOSSOM_GRAPH_VERTEX_COUNT + 7u) / 8u,
               "virtual bitmap must cover exactly the graph vertex range");
#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
_Static_assert(MICROBLOSSOM_RUST_SERVICE_DECODE_OK == MICROBLOSSOM_DECODE_OK,
               "Rust and C success status values must agree");
_Static_assert(MICROBLOSSOM_RUST_SERVICE_INVALID_SYNDROME ==
                   MICROBLOSSOM_DECODE_INVALID_SYNDROME,
               "Rust and C invalid-syndrome status values must agree");
_Static_assert(MICROBLOSSOM_RUST_SERVICE_ACCELERATOR_FAILURE ==
                   MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
               "Rust and C accelerator-failure status values must agree");
_Static_assert(MICROBLOSSOM_RUST_SERVICE_ACCELERATOR_INCOMPLETE ==
                   MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE,
               "Rust and C incomplete status values must agree");
_Static_assert(sizeof(struct microblossom_rust_service_contract) == 76u,
               "Rust service contract ABI size changed");
#endif

struct service_status {
    uint32_t words[16];
};

__attribute__((section(".fixture_status"), aligned(64), used))
static struct service_status resident_status;

/* Packet-sized and graph-sized storage lives in BTCM, never on the R5 stack. */
static uint8_t request_packet[MICROBLOSSOM_REQUEST_BEATS * QSHELL_BEAT_BYTES];
/* The provider-sized response buffer also stages a received record before its
 * declared length is checked against the smaller graph-specific request store. */
static uint8_t response_packet[MICROBLOSSOM_PACKET_STORAGE_BYTES];
static uint16_t correction_edges[MICROBLOSSOM_MAX_CORRECTION_EDGES];
static struct cyt_provider_packet_metadata request_metadata;
static struct cyt_provider_packet_metadata response_metadata;

static void record_status(uint32_t phase, uint32_t result, uint32_t detail,
                          uint32_t generation) {
    size_t index;
    for (index = 0u; index < 16u; ++index) {
        resident_status.words[index] = 0u;
    }
    resident_status.words[0] = UINT32_C(0x5352424d);
    resident_status.words[1] = MICROBLOSSOM_GRAPH_CONTRACT_VERSION;
    resident_status.words[2] = (uint32_t)sizeof(resident_status);
    resident_status.words[3] = phase;
    resident_status.words[4] = result;
    resident_status.words[5] = detail;
    resident_status.words[6] = CYT_PROVIDER_IDENTITY_WORD_0;
    resident_status.words[7] = CYT_PROVIDER_IDENTITY_WORD_1;
    resident_status.words[8] = (uint32_t)microblossom_graph_identity[0] |
                                ((uint32_t)microblossom_graph_identity[1] << 8u) |
                                ((uint32_t)microblossom_graph_identity[2] << 16u) |
                                ((uint32_t)microblossom_graph_identity[3] << 24u);
    resident_status.words[9] = generation;
    resident_status.words[10] = (uint32_t)MICROBLOSSOM_REQUEST_BEATS |
                                 ((uint32_t)MICROBLOSSOM_RESPONSE_BEATS << 16u);
    resident_status.words[15] = UINT32_C(0xc05e17ed);
}

/* Per-request cycle accounting from the Cortex-R5 PMU cycle counter, published in
 * BTCM for the debugger (symbol r5_service_timing). Phases: 0 gap from the previous
 * response send to this request's receive, 1 receive, 2 request copy and busy
 * marking, 3 decode, 4 response build, idle marking and status check, 5 send.
 * The accelerator register accesses made by the decode are counted separately. */
#define SERVICE_TIMING_PHASES 6u
struct service_timing {
    uint32_t magic;
    uint32_t phases;
    uint32_t requests;
    uint32_t mmio_last_operations;
    uint32_t mmio_last_cycles;
    uint32_t mmio_max_cycles;
    uint32_t last[SERVICE_TIMING_PHASES];
    uint32_t max[SERVICE_TIMING_PHASES];
    uint64_t sum[SERVICE_TIMING_PHASES];
    uint64_t mmio_operations;
    uint64_t mmio_cycles;
};

__attribute__((aligned(64), used))
volatile struct service_timing r5_service_timing;
static uint32_t service_timing_last_send;
static uint32_t service_timing_mmio_operations;
static uint32_t service_timing_mmio_cycles;
static uint32_t service_timing_mmio_reads;
static uint32_t service_timing_mmio_writes;

static void service_timing_start(void) {
#if defined(__arm__)
    uint32_t control;
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(control));
    control |= UINT32_C(1) | UINT32_C(4); /* enable, reset the cycle counter */
    control &= ~UINT32_C(8);              /* count every cycle */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" ::"r"(control));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"(UINT32_C(0x80000000)));
#endif
    r5_service_timing.magic = UINT32_C(0x54494d45);
    r5_service_timing.phases = SERVICE_TIMING_PHASES;
}

static inline uint32_t service_cycles(void) {
#if defined(__arm__)
    uint32_t value;
    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(value));
    return value;
#else
    return 0u;
#endif
}

static void service_timing_record(const uint32_t marks[SERVICE_TIMING_PHASES + 1u]) {
    uint32_t phase;
    /* Phase 0: idle polling from the previous send to the receive call that
     * returned this request (host, H2C, QShell and poll-loop time). */
    const uint32_t gap = r5_service_timing.requests == 0u
                             ? 0u
                             : marks[1] - service_timing_last_send;
    for (phase = 0u; phase < SERVICE_TIMING_PHASES; ++phase) {
        const uint32_t cycles = phase == 0u ? gap : marks[phase + 1u] - marks[phase];
        r5_service_timing.last[phase] = cycles;
        r5_service_timing.sum[phase] += cycles;
        if (cycles > r5_service_timing.max[phase]) {
            r5_service_timing.max[phase] = cycles;
        }
    }
    r5_service_timing.mmio_last_operations = service_timing_mmio_operations;
    r5_service_timing.mmio_last_cycles = service_timing_mmio_cycles;
    if (service_timing_mmio_cycles > r5_service_timing.mmio_max_cycles) {
        r5_service_timing.mmio_max_cycles = service_timing_mmio_cycles;
    }
    r5_service_timing.mmio_operations += service_timing_mmio_operations;
    r5_service_timing.mmio_cycles += service_timing_mmio_cycles;
    service_timing_last_send = marks[SERVICE_TIMING_PHASES];
    r5_service_timing.requests += 1u;
}

static uint16_t load16(const uint8_t *bytes) {
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8u);
}

static uint32_t load32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8u) |
           ((uint32_t)bytes[2] << 16u) | ((uint32_t)bytes[3] << 24u);
}

static void store16(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8u);
}

static void store32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8u);
    bytes[2] = (uint8_t)(value >> 16u);
    bytes[3] = (uint8_t)(value >> 24u);
}

static void clear_bytes(uint8_t *bytes, size_t length) {
    while (length-- != 0u) {
        *bytes++ = 0u;
    }
}

static void clear_correction_output(uint16_t *edges, size_t edge_capacity,
                                    uint16_t *edge_count) {
    size_t index;
    const size_t bounded_capacity =
        edge_capacity < MICROBLOSSOM_MAX_CORRECTION_EDGES
            ? edge_capacity
            : MICROBLOSSOM_MAX_CORRECTION_EDGES;
    if (edge_count != (void *)0) {
        *edge_count = 0u;
    }
    if (edges != (void *)0) {
        for (index = 0u; index < bounded_capacity; ++index) {
            edges[index] = 0u;
        }
    }
}

static uint16_t decode_failure(uint16_t status, uint16_t *edges,
                               size_t edge_capacity, uint16_t *edge_count) {
    clear_correction_output(edges, edge_capacity, edge_count);
    return status;
}

static void copy_bytes(uint8_t *destination, const uint8_t *source, size_t length) {
    while (length-- != 0u) {
        *destination++ = *source++;
    }
}

static bool equal_bytes(const uint8_t *left, const uint8_t *right, size_t length) {
    while (length-- != 0u) {
        if (*left++ != *right++) {
            return false;
        }
    }
    return true;
}

static bool zero_bytes(const uint8_t *bytes, size_t length) {
    while (length-- != 0u) {
        if (*bytes++ != 0u) {
            return false;
        }
    }
    return true;
}

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
static bool rust_service_contract_matches(void) {
    const struct microblossom_rust_service_contract *contract =
        &microblossom_rust_service_contract;
    return contract->abi_version == MICROBLOSSOM_RUST_SERVICE_ABI_VERSION &&
           contract->decode_ok_status == MICROBLOSSOM_RUST_SERVICE_DECODE_OK &&
           contract->vertex_count == MICROBLOSSOM_GRAPH_VERTEX_COUNT &&
           contract->edge_count == MICROBLOSSOM_GRAPH_EDGE_COUNT &&
           contract->max_defects == MICROBLOSSOM_MAX_DEFECTS &&
           contract->max_correction_edges ==
               MICROBLOSSOM_MAX_CORRECTION_EDGES &&
           contract->max_mmio_operations == MMIO_POLLS &&
           equal_bytes(contract->graph_identity, microblossom_graph_identity,
                       MICROBLOSSOM_RUST_SERVICE_GRAPH_IDENTITY_BYTES) &&
           contract->service_workspace_bytes != 0u &&
           contract->service_workspace_alignment >= 4u &&
           (contract->service_workspace_alignment &
            (contract->service_workspace_alignment - 1u)) == 0u &&
           contract->primal_workspace_bytes != 0u &&
           contract->dual_workspace_bytes != 0u &&
           contract->materializer_workspace_bytes != 0u &&
           contract->materializer_workspace_bytes <=
               MICROBLOSSOM_MATERIALIZER_WORKSPACE_BYTES &&
           contract->defect_workspace_bytes ==
               2u * (uint32_t)MICROBLOSSOM_MAX_DEFECTS &&
           contract->matching_workspace_bytes ==
               6u * (uint32_t)MICROBLOSSOM_MAX_DEFECTS &&
           contract->service_workspace_bytes >=
               contract->primal_workspace_bytes +
                   contract->dual_workspace_bytes +
                   contract->materializer_workspace_bytes +
                   contract->defect_workspace_bytes +
                   contract->matching_workspace_bytes;
}
#endif

static bool vertex_is_virtual(uint16_t vertex) {
    return (microblossom_virtual_vertex_bitmap[vertex >> 3u] &
            (uint8_t)(UINT8_C(1) << (vertex & 7u))) != 0u;
}

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED) || \
    defined(MICROBLOSSOM_TEST_SMOKE_DECODER)
#if defined(MICROBLOSSOM_RPU_DIRECT)
/* Direct R5 window (EN_RPU_DIRECT_CTRL): page 0 holds the identity and scratch
 * registers, page 1 maps the accelerator 1:1. One R5 access is one accelerator access. */
#define RPU_DIRECT_BASE ((uintptr_t)UINT32_C(0x80020000))
#define RPU_ACCELERATOR_BASE (RPU_DIRECT_BASE + UINT32_C(0x1000))
#define RPU_IDENTITY UINT32_C(0x52505543)
#define RPU_VERSION UINT32_C(1)

static uint32_t rpu_load32(uintptr_t address) {
    return *(volatile uint32_t *)address;
}

static void rpu_store32(uintptr_t address, uint32_t value) {
    *(volatile uint32_t *)address = value;
}

static void rpu_store16(uintptr_t address, uint16_t value) {
    *(volatile uint16_t *)address = value;
}
#endif

static enum cyt_provider_result read64(cyt_provider *provider, uint16_t offset,
                                       uint64_t *value) {
    const uint32_t start = service_cycles();
    enum cyt_provider_result result = CYT_PROVIDER_OK;
#if defined(MICROBLOSSOM_RPU_DIRECT)
    const uintptr_t address = RPU_ACCELERATOR_BASE + offset;
    (void)provider;
    *value = (uint64_t)rpu_load32(address) |
             ((uint64_t)rpu_load32(address + 4u) << 32);
#else
    struct cyt_provider_wait wait = {.polls_left = MMIO_POLLS};
    result = cyt_provider_app_read64(provider, offset, value, &wait);
#endif
    service_timing_mmio_cycles += service_cycles() - start;
    service_timing_mmio_operations += 1u;
    service_timing_mmio_reads += 1u;
    return result;
}

static enum cyt_provider_result write64(cyt_provider *provider, uint16_t offset,
                                        uint64_t value, uint8_t strobe) {
    const uint32_t start = service_cycles();
    enum cyt_provider_result result = CYT_PROVIDER_OK;
#if defined(MICROBLOSSOM_RPU_DIRECT)
    const uintptr_t address = RPU_ACCELERATOR_BASE + offset;
    (void)provider;
    /* Each accelerator write is one store, so the accelerator sees one command.
     * Instruction words are below 2^32 and the growth fields are 16 bits; the
     * decoder never writes the high word, so a 32-bit store leaves it unchanged. */
    if (strobe == 0xffu && (value >> 32) == 0u) {
        rpu_store32(address, (uint32_t)value);
    } else if (strobe == 0x03u && value <= UINT16_MAX) {
        rpu_store16(address, (uint16_t)value);
    } else {
        result = CYT_PROVIDER_PROTOCOL_ERROR;
    }
#else
    struct cyt_provider_wait wait = {.polls_left = MMIO_POLLS};
    result = cyt_provider_app_write64(provider, offset, value, strobe, &wait);
#endif
    service_timing_mmio_cycles += service_cycles() - start;
    service_timing_mmio_operations += 1u;
    service_timing_mmio_writes += 1u;
    return result;
}
#endif

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
static uint16_t rust_read64(void *context, uint16_t offset, uint64_t *value) {
    if (context == (void *)0 || value == (void *)0) {
        return UINT16_C(1);
    }
    return read64((cyt_provider *)context, offset, value) == CYT_PROVIDER_OK
               ? UINT16_C(0)
               : UINT16_C(1);
}

static uint16_t rust_write64(void *context, uint16_t offset, uint64_t value,
                             uint8_t strobe) {
    if (context == (void *)0) {
        return UINT16_C(1);
    }
    return write64((cyt_provider *)context, offset, value, strobe) ==
                   CYT_PROVIDER_OK
               ? UINT16_C(0)
               : UINT16_C(1);
}
#endif

bool microblossom_service_provider_compatible(
    const struct cyt_provider_identity *identity) {
    return identity != (const void *)0 && identity->stream_abi == 1u &&
           identity->mmio_abi == 1u && identity->receive_depth != 0u &&
           identity->transmit_depth != 0u && identity->data_words_per_beat == 16u &&
           identity->max_packet_beats >= MICROBLOSSOM_MAX_PACKET_BEATS &&
           identity->max_packet_beats <= CYT_PROVIDER_MAX_PACKET_BEATS &&
           identity->endpoint_generation != 0u;
}

bool microblossom_service_generation_current(
    const struct cyt_provider_status *status, uint32_t binding_generation,
    uint32_t endpoint_generation) {
    return status != (const void *)0 && binding_generation != 0u &&
           endpoint_generation != 0u && status->available && status->healthy &&
           status->selected && status->generation_acknowledged && !status->aborted &&
           status->binding_generation == binding_generation &&
           status->endpoint_generation == endpoint_generation;
}

bool microblossom_service_prepare_response_metadata(
    const struct cyt_provider_packet_metadata *input,
    struct cyt_provider_packet_metadata *output) {
    size_t beat;
    uint8_t packet_id;
    if (output == (void *)0) {
        return false;
    }
    output->beat_count = 0u;
    for (beat = 0u; beat < CYT_PROVIDER_MAX_PACKET_BEATS; ++beat) {
        output->beat_id[beat] = 0u;
    }
    if (input == (const void *)0 ||
        input->beat_count != MICROBLOSSOM_REQUEST_BEATS) {
        return false;
    }
    packet_id = input->beat_id[0];
    if (packet_id >= 64u) {
        return false;
    }
    for (beat = 1u; beat < input->beat_count; ++beat) {
        if (input->beat_id[beat] != packet_id) {
            return false;
        }
    }
    output->beat_count = MICROBLOSSOM_RESPONSE_BEATS;
    for (beat = 0u; beat < output->beat_count; ++beat) {
        output->beat_id[beat] = packet_id;
    }
    return true;
}

uint16_t microblossom_service_decode(cyt_provider *provider, const uint8_t *packet,
                                     size_t length, uint16_t *edges,
                                     size_t edge_capacity, uint16_t *edge_count,
                                     uint16_t *operations) {
    uint16_t count;
    uint16_t previous = 0u;
    uint16_t index;
#if defined(MICROBLOSSOM_TEST_SMOKE_DECODER)
    uint64_t value;
    uint64_t low;
    uint64_t high;
    enum cyt_provider_result result;
    bool smoke_fixture;
#endif

    clear_correction_output(edges, edge_capacity, edge_count);
    if (operations != (void *)0) {
        *operations = 0u;
    }
    if (edge_count == (void *)0 || operations == (void *)0 || edges == (void *)0 ||
        provider == (void *)0 || packet == (const void *)0 ||
        length != MICROBLOSSOM_REQUEST_PACKET_BYTES ||
        edge_capacity < MICROBLOSSOM_MAX_CORRECTION_EDGES ||
        load32(packet + QSHELL_OFFSET_MAGIC) != QSHELL_MAGIC ||
        packet[QSHELL_OFFSET_ABI_VERSION] != QSHELL_ABI_VERSION ||
        packet[QSHELL_OFFSET_RECORD_CLASS] != QSHELL_CLASS_SYNDROME ||
        load16(packet + QSHELL_OFFSET_FLAGS) != QSHELL_FLAG_END_OF_ROUND ||
        load16(packet + QSHELL_OFFSET_HEADER_BYTES) != QSHELL_HEADER_BYTES ||
        load16(packet + QSHELL_OFFSET_RESERVED) != 0u ||
        load32(packet + QSHELL_OFFSET_PAYLOAD_BYTES) !=
            MICROBLOSSOM_REQUEST_PAYLOAD_BYTES ||
        load32(packet + QSHELL_OFFSET_SCHEMA_ID) !=
            MICROBLOSSOM_SCHEMA_DECODE_REQUEST ||
        load32(packet + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID) == 0u ||
        load32(packet + QSHELL_OFFSET_ROUTE_VERSION) == 0u ||
        load32(packet + QSHELL_OFFSET_RECORD_SEQUENCE) != 0u ||
        load32(packet + QSHELL_HEADER_BYTES) != REQUEST_MAGIC ||
        load16(packet + QSHELL_HEADER_BYTES + 4u) != SERVICE_VERSION ||
        !equal_bytes(packet + QSHELL_HEADER_BYTES + 8u,
                     microblossom_graph_identity, 32u)) {
        return decode_failure(MICROBLOSSOM_DECODE_MALFORMED_RECORD, edges,
                              edge_capacity, edge_count);
    }

    count = load16(packet + QSHELL_HEADER_BYTES + 6u);
    if (count > MICROBLOSSOM_MAX_DEFECTS) {
        return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                              edge_capacity, edge_count);
    }
    for (index = 0u; index < count; ++index) {
        const uint16_t defect =
            load16(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * index);
        if (defect >= MICROBLOSSOM_GRAPH_VERTEX_COUNT || vertex_is_virtual(defect) ||
            (index != 0u && defect <= previous)) {
            return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                                  edge_capacity, edge_count);
        }
        previous = defect;
    }
    if (!zero_bytes(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * count,
                    2u * (MICROBLOSSOM_MAX_DEFECTS - count))) {
        return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                              edge_capacity, edge_count);
    }

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
    {
        const struct microblossom_rust_mmio mmio = {
            .context = provider,
            .read64 = rust_read64,
            .write64 = rust_write64,
        };
        uint16_t rust_status;

        if (!rust_service_contract_matches()) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
        rust_status = microblossom_rust_service_decode(
            &mmio, packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES, count,
            edges, MICROBLOSSOM_MAX_CORRECTION_EDGES, edge_count, operations);
        if (rust_status != MICROBLOSSOM_DECODE_OK) {
            if (rust_status != MICROBLOSSOM_DECODE_INVALID_SYNDROME &&
                rust_status != MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE &&
                rust_status != MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE) {
                rust_status = MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE;
            }
            return decode_failure(rust_status, edges, edge_capacity, edge_count);
        }
        if (*operations > MMIO_POLLS ||
            *edge_count > MICROBLOSSOM_MAX_CORRECTION_EDGES ||
            (count == 0u) != (*edge_count == 0u)) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
        for (index = 0u; index < *edge_count; ++index) {
            if (edges[index] >= MICROBLOSSOM_GRAPH_EDGE_COUNT ||
                (index != 0u && edges[index] <= edges[index - 1u])) {
                return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
                                      edges, edge_capacity, edge_count);
            }
        }
        for (; index < MICROBLOSSOM_MAX_CORRECTION_EDGES; ++index) {
            if (edges[index] != 0u) {
                return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE,
                                      edges, edge_capacity, edge_count);
            }
        }
        return MICROBLOSSOM_DECODE_OK;
    }
#elif defined(MICROBLOSSOM_TEST_SMOKE_DECODER)
    smoke_fixture =
        count == 1u &&
        load16(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES) ==
            MICROBLOSSOM_SMOKE_DEFECT_VERTEX;
    if (count != 0u && !smoke_fixture) {
        return decode_failure(MICROBLOSSOM_DECODE_UNSUPPORTED_SYNDROME, edges,
                              edge_capacity, edge_count);
    }

    result = read64(provider, MMIO_HARDWARE_INFO, &value);
    ++*operations;
    if (result != CYT_PROVIDER_OK || (uint32_t)value != ACCELERATOR_VERSION ||
        (uint32_t)(value >> 32u) != 1u) {
        return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                              edge_capacity, edge_count);
    }
    result = write64(provider, MMIO_INSTRUCTION, INSTRUCTION_RESET, 0xffu);
    ++*operations;
    if (result != CYT_PROVIDER_OK) {
        return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                              edge_capacity, edge_count);
    }
    result = read64(provider, MMIO_READOUT_LOW, &low);
    ++*operations;
    if (result != CYT_PROVIDER_OK) {
        return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                              edge_capacity, edge_count);
    }
    result = write64(provider, MMIO_CLEAR_GROWN, 0u, 0x03u);
    ++*operations;
    if (result != CYT_PROVIDER_OK) {
        return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                              edge_capacity, edge_count);
    }
    for (index = 0u; index < count; ++index) {
        const uint16_t defect =
            load16(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * index);
        const uint32_t instruction = ((uint32_t)defect << 17u) |
                                     ((uint32_t)index << 2u) | UINT32_C(2);
        result = write64(provider, MMIO_INSTRUCTION, instruction, 0xffu);
        ++*operations;
        if (result != CYT_PROVIDER_OK) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
    }
    if (count != 0u) {
        result = write64(provider, MMIO_MAXIMUM_GROWTH, UINT16_MAX, 0x03u);
        ++*operations;
        if (result != CYT_PROVIDER_OK) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
        result = read64(provider, MMIO_READOUT_LOW, &low);
        ++*operations;
        if (result != CYT_PROVIDER_OK) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
        result = read64(provider, MMIO_READOUT_HIGH, &high);
        ++*operations;
        if (result != CYT_PROVIDER_OK) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
        if (((high >> 48u) & UINT64_C(0xff)) == 0u) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE, edges,
                                  edge_capacity, edge_count);
        }
        result = write64(provider, MMIO_CLEAR_GROWN, 0u, 0x03u);
        ++*operations;
        if (result != CYT_PROVIDER_OK) {
            return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                                  edge_capacity, edge_count);
        }
    }

    result = write64(provider, MMIO_INSTRUCTION, INSTRUCTION_RESET, 0xffu);
    ++*operations;
    if (result != CYT_PROVIDER_OK) {
        return decode_failure(MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE, edges,
                              edge_capacity, edge_count);
    }
    if (smoke_fixture) {
        edges[0] = MICROBLOSSOM_SMOKE_CORRECTION_EDGE;
        *edge_count = 1u;
    }
    return MICROBLOSSOM_DECODE_OK;
#else
    if (count != 0u) {
        return MICROBLOSSOM_DECODE_UNSUPPORTED_SYNDROME;
    }
    return MICROBLOSSOM_DECODE_OK;
#endif
}

size_t microblossom_service_make_response(
    const uint8_t *input, size_t input_length, uint8_t *output,
    size_t output_capacity, uint16_t status, const uint16_t *edges,
    uint16_t edge_count, uint16_t operations) {
    size_t index;
    uint16_t request_defect_count;

    if (output != (void *)0 &&
        output_capacity >= MICROBLOSSOM_RESPONSE_PACKET_BYTES) {
        clear_bytes(output, MICROBLOSSOM_RESPONSE_PACKET_BYTES);
    }
    if (input == (const void *)0 || output == (void *)0 ||
        edges == (const void *)0 ||
        input_length != MICROBLOSSOM_REQUEST_PACKET_BYTES ||
        output_capacity < MICROBLOSSOM_RESPONSE_PACKET_BYTES) {
        return 0u;
    }
    request_defect_count = load16(input + QSHELL_HEADER_BYTES + 6u);
    if (status != MICROBLOSSOM_DECODE_OK) {
        edge_count = 0u;
    } else if (edge_count > MICROBLOSSOM_MAX_CORRECTION_EDGES ||
               (request_defect_count == 0u) != (edge_count == 0u)) {
        return 0u;
    }
    for (index = 0u; index < edge_count; ++index) {
        if (edges[index] >= MICROBLOSSOM_GRAPH_EDGE_COUNT ||
            (index != 0u && edges[index] <= edges[index - 1u])) {
            return 0u;
        }
    }

    copy_bytes(output, input, QSHELL_HEADER_BYTES);
    store32(output + QSHELL_OFFSET_MAGIC, QSHELL_MAGIC);
    output[QSHELL_OFFSET_ABI_VERSION] = QSHELL_ABI_VERSION;
    output[QSHELL_OFFSET_RECORD_CLASS] = QSHELL_CLASS_CORRECTION;
    store16(output + QSHELL_OFFSET_FLAGS, QSHELL_FLAG_END_OF_ROUND);
    store16(output + QSHELL_OFFSET_HEADER_BYTES, QSHELL_HEADER_BYTES);
    store16(output + QSHELL_OFFSET_RESERVED, 0u);
    store32(output + QSHELL_OFFSET_PAYLOAD_BYTES,
            MICROBLOSSOM_RESPONSE_PAYLOAD_BYTES);
    store32(output + QSHELL_OFFSET_SCHEMA_ID,
            MICROBLOSSOM_SCHEMA_DECODE_RESULT);
    store32(output + QSHELL_OFFSET_SOURCE_ENDPOINT_ID,
            load32(input + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID));
    store32(output + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID,
            load32(input + QSHELL_OFFSET_SOURCE_ENDPOINT_ID));
    store32(output + QSHELL_HEADER_BYTES, RESULT_MAGIC);
    store16(output + QSHELL_HEADER_BYTES + 4u, SERVICE_VERSION);
    store16(output + QSHELL_HEADER_BYTES + 6u, status);
    copy_bytes(output + QSHELL_HEADER_BYTES + 8u,
               microblossom_graph_identity, 32u);
    store16(output + QSHELL_HEADER_BYTES + 40u, edge_count);
    store16(output + QSHELL_HEADER_BYTES + 42u, operations);
    for (index = 0u; index < edge_count; ++index) {
        store16(output + QSHELL_HEADER_BYTES + RESPONSE_PREFIX_BYTES + 2u * index,
                edges[index]);
    }
    return MICROBLOSSOM_RESPONSE_PACKET_BYTES;
}

static void clear_packet_metadata(
    struct cyt_provider_packet_metadata *metadata) {
    size_t beat;
    metadata->beat_count = 0u;
    for (beat = 0u; beat < CYT_PROVIDER_MAX_PACKET_BEATS; ++beat) {
        metadata->beat_id[beat] = 0u;
    }
}

static void clear_job_storage(void) {
    clear_bytes(response_packet, sizeof(response_packet));
    clear_correction_output(correction_edges,
                            MICROBLOSSOM_MAX_CORRECTION_EDGES, (void *)0);
    clear_packet_metadata(&request_metadata);
    clear_packet_metadata(&response_metadata);
}

void microblossom_service_runtime_init(
    struct microblossom_service_runtime *runtime) {
    if (runtime != (void *)0) {
        clear_bytes((uint8_t *)runtime, sizeof(*runtime));
        runtime->connection = MICROBLOSSOM_SERVICE_CLOSED;
    }
    clear_job_storage();
}

static void service_unbind(struct microblossom_service_runtime *runtime) {
    runtime->connection = MICROBLOSSOM_SERVICE_OPEN_UNBOUND;
    runtime->binding_generation = 0u;
    clear_job_storage();
}

static void service_close(struct microblossom_service_runtime *runtime) {
    microblossom_service_runtime_init(runtime);
}

static void service_provider_failure(
    struct microblossom_service_runtime *runtime,
    enum cyt_provider_result result) {
    if (result == CYT_PROVIDER_UNBOUND || result == CYT_PROVIDER_QUIESCING) {
        service_unbind(runtime);
    } else {
        service_close(runtime);
    }
}

static void service_status_change(
    struct microblossom_service_runtime *runtime,
    const struct cyt_provider_status *status) {
    if (status->endpoint_generation != runtime->identity.endpoint_generation ||
        status->aborted || !status->available) {
        service_close(runtime);
    } else {
        service_unbind(runtime);
    }
}

/* ---- Decode and MMIO bench (perf/r5-decode-bench) ----
 * The host writes r5_decode_bench through the debugger and sets go = 1. In the bound state the core
 * runs one of the golden cases of this graph `repetitions` times. It times only
 * microblossom_service_decode, the span of the production decode phase, with the request already in
 * BTCM (no receive, no response, no send). Afterwards it builds the response once into response_packet,
 * so the host can compare its bytes with the golden response. command 3 times MMIO reads of the
 * read-only hardware information word. */
#if defined(MICROBLOSSOM_RUST_DECODER_LINKED) && \
    (MICROBLOSSOM_GRAPH_VERTEX_COUNT == 433u || MICROBLOSSOM_GRAPH_VERTEX_COUNT == 19u)
#if MICROBLOSSOM_GRAPH_VERTEX_COUNT == 433u
#include "bench_cases_d9.h"
#else
#include "bench_cases_d3.h"
#endif
#define BENCH_AVAILABLE 1
#define BENCH_RING 128u
#define BENCH_COMMAND_DECODE 1u
#define BENCH_COMMAND_MMIO_READ 3u
#define BENCH_MMIO_INFO_0 UINT16_C(0x000)

struct r5_decode_bench {
    uint32_t magic;            /* 0x42454e43 once the core has initialised the block */
    uint32_t go;               /* host: 1 starts a run; the core clears it when the run is done */
    uint32_t command;          /* host: 1 decode, 3 MMIO read */
    uint32_t state;            /* core: 0 idle, 1 running, 2 done, 3 refused */
    uint32_t case_index;       /* host: golden case (decode) */
    uint32_t repetitions;      /* host: timed operations in the run */
    uint32_t status;           /* core: last decode status (decode), last MMIO result (read) */
    uint32_t response_length;  /* core: response bytes in response_packet (decode), low word read (read) */
    uint32_t edge_count;       /* core: correction edges of the last decode */
    uint32_t operations;       /* core: MMIO operations of the last decode */
    uint32_t reads;            /* core: MMIO reads of the last decode */
    uint32_t writes;           /* core: MMIO writes of the last decode */
    uint32_t mmio_cycles;      /* core: PMU cycles inside MMIO of the last decode */
    uint32_t pmu_start;        /* core: PMU cycle counter at the start of the run */
    uint32_t pmu_end;          /* core: PMU cycle counter after the run and the response build */
    uint32_t sum;              /* core: sum of the timed cycles of the run */
    uint32_t min;              /* core: fastest timed operation of the run */
    uint32_t max;              /* core: slowest timed operation of the run */
    uint32_t ring_entries;     /* core: valid entries in ring, min(repetitions, BENCH_RING) */
    uint32_t ring[BENCH_RING]; /* core: timed cycles of the last BENCH_RING operations, in order */
};

volatile struct r5_decode_bench r5_decode_bench __attribute__((used));

static void bench_record(uint32_t index, uint32_t cycles) {
    if (cycles < r5_decode_bench.min) {
        r5_decode_bench.min = cycles;
    }
    if (cycles > r5_decode_bench.max) {
        r5_decode_bench.max = cycles;
    }
    r5_decode_bench.sum += cycles;
    r5_decode_bench.ring[index % BENCH_RING] = cycles;
}

static void bench_run_decode(cyt_provider *provider, uint32_t repetitions,
                             uint32_t case_index) {
    uint16_t edge_count = 0u;
    uint16_t operations = 0u;
    uint16_t decode_status = 0u;
    size_t response_length;
    uint32_t i;

    for (i = 0u; i < repetitions; ++i) {
        copy_bytes(request_packet, bench_requests[case_index], BENCH_REQUEST_BYTES);
        service_timing_mmio_operations = 0u;
        service_timing_mmio_cycles = 0u;
        service_timing_mmio_reads = 0u;
        service_timing_mmio_writes = 0u;
        const uint32_t start = service_cycles();
        decode_status = microblossom_service_decode(
            provider, request_packet, BENCH_REQUEST_BYTES, correction_edges,
            MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count, &operations);
        bench_record(i, service_cycles() - start);
        r5_decode_bench.operations = service_timing_mmio_operations;
        r5_decode_bench.reads = service_timing_mmio_reads;
        r5_decode_bench.writes = service_timing_mmio_writes;
        r5_decode_bench.mmio_cycles = service_timing_mmio_cycles;
    }
    r5_decode_bench.status = decode_status;
    r5_decode_bench.edge_count = edge_count;
    response_length = microblossom_service_make_response(
        request_packet, BENCH_REQUEST_BYTES, response_packet,
        sizeof(response_packet), decode_status, correction_edges, edge_count,
        operations);
    r5_decode_bench.response_length = (uint32_t)response_length;
}

static void bench_run_mmio_read(cyt_provider *provider, uint32_t repetitions) {
    uint64_t value = 0u;
    enum cyt_provider_result result = CYT_PROVIDER_OK;
    uint32_t i;

    for (i = 0u; i < repetitions; ++i) {
        service_timing_mmio_operations = 0u;
        service_timing_mmio_cycles = 0u;
        const uint32_t start = service_cycles();
        result = read64(provider, BENCH_MMIO_INFO_0, &value);
        bench_record(i, service_cycles() - start);
    }
    r5_decode_bench.status = (uint32_t)result;
    r5_decode_bench.response_length = (uint32_t)value;
}

static void bench_run(cyt_provider *provider) {
    const uint32_t repetitions = r5_decode_bench.repetitions;
    const uint32_t case_index = r5_decode_bench.case_index;

    r5_decode_bench.magic = UINT32_C(0x42454e43);
    r5_decode_bench.state = 1u;
    r5_decode_bench.sum = 0u;
    r5_decode_bench.min = UINT32_MAX;
    r5_decode_bench.max = 0u;
    r5_decode_bench.ring_entries = repetitions < BENCH_RING ? repetitions : BENCH_RING;
    if (repetitions == 0u ||
        (r5_decode_bench.command == BENCH_COMMAND_DECODE && case_index >= BENCH_CASE_COUNT) ||
        (r5_decode_bench.command != BENCH_COMMAND_DECODE &&
         r5_decode_bench.command != BENCH_COMMAND_MMIO_READ)) {
        r5_decode_bench.state = 3u;
        r5_decode_bench.go = 0u;
        return;
    }
    r5_decode_bench.pmu_start = service_cycles();
    if (r5_decode_bench.command == BENCH_COMMAND_DECODE) {
        bench_run_decode(provider, repetitions, case_index);
    } else {
        bench_run_mmio_read(provider, repetitions);
    }
    r5_decode_bench.pmu_end = service_cycles();
    r5_decode_bench.state = 2u;
    r5_decode_bench.go = 0u;
}
#endif

enum microblossom_service_step_result microblossom_service_step(
    struct microblossom_service_runtime *runtime,
    const struct cyt_provider_firmware_identity *firmware) {
    enum cyt_provider_result result;
    struct cyt_provider_status status;

    if (runtime == (void *)0 || firmware == (const void *)0) {
        clear_job_storage();
        return MICROBLOSSOM_SERVICE_JOB_FAILED;
    }

    if (runtime->connection == MICROBLOSSOM_SERVICE_CLOSED) {
        cyt_provider *provider = (void *)0;
        struct cyt_provider_identity identity;
        clear_bytes((uint8_t *)&identity, sizeof(identity));
        result = cyt_provider_open(firmware, &provider, &identity);
        if (result == CYT_PROVIDER_OK && provider == (void *)0) {
            result = CYT_PROVIDER_PROTOCOL_ERROR;
        }
        if (result != CYT_PROVIDER_OK) {
            service_close(runtime);
            record_status(1u, (uint32_t)result, 0u, 0u);
            return MICROBLOSSOM_SERVICE_WAITING;
        }
        if (!microblossom_service_provider_compatible(&identity)) {
            record_status(1u, CYT_PROVIDER_ABI_MISMATCH,
                          identity.max_packet_beats,
                          identity.endpoint_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
#if defined(MICROBLOSSOM_RPU_DIRECT)
        if (rpu_load32(RPU_DIRECT_BASE) != RPU_IDENTITY ||
            rpu_load32(RPU_DIRECT_BASE + 4u) != RPU_VERSION) {
            record_status(1u, CYT_PROVIDER_ABI_MISMATCH,
                          rpu_load32(RPU_DIRECT_BASE),
                          rpu_load32(RPU_DIRECT_BASE + 4u));
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
#endif
        runtime->provider = provider;
        runtime->identity = identity;
        runtime->connection = MICROBLOSSOM_SERVICE_OPEN_UNBOUND;
        runtime->binding_generation = 0u;
        record_status(2u, 0u, identity.max_packet_beats,
                      identity.endpoint_generation);
        return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
    }

    if (runtime->connection == MICROBLOSSOM_SERVICE_OPEN_UNBOUND) {
        result = cyt_provider_refresh_binding(runtime->provider);
        if (result == CYT_PROVIDER_UNBOUND || result == CYT_PROVIDER_QUIESCING) {
            return MICROBLOSSOM_SERVICE_WAITING;
        }
        if (result != CYT_PROVIDER_OK) {
            record_status(2u, (uint32_t)result, 0u,
                          runtime->identity.endpoint_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
        }
        result = cyt_provider_read_status(runtime->provider, &status);
        if (result != CYT_PROVIDER_OK) {
            record_status(2u, (uint32_t)result, 0u,
                          runtime->identity.endpoint_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
        }
        if (!microblossom_service_generation_current(
                &status, status.binding_generation,
                runtime->identity.endpoint_generation)) {
            service_status_change(runtime, &status);
            return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
        }
        result = cyt_provider_set_idle(runtime->provider, true);
        if (result != CYT_PROVIDER_OK) {
            record_status(2u, (uint32_t)result, 1u,
                          status.binding_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        runtime->binding_generation = status.binding_generation;
        if (status.quiesce_requested) {
            result = cyt_provider_ack_quiesce(runtime->provider);
            if (result != CYT_PROVIDER_OK) {
                record_status(2u, (uint32_t)result, 2u,
                              status.binding_generation);
                service_close(runtime);
                return MICROBLOSSOM_SERVICE_JOB_FAILED;
            }
            service_unbind(runtime);
            return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
        }
        runtime->connection = MICROBLOSSOM_SERVICE_BOUND;
        return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
    }

    if (runtime->connection != MICROBLOSSOM_SERVICE_BOUND ||
        runtime->binding_generation == 0u) {
        service_close(runtime);
        return MICROBLOSSOM_SERVICE_JOB_FAILED;
    }

    result = cyt_provider_read_status(runtime->provider, &status);
    if (result != CYT_PROVIDER_OK) {
        record_status(3u, (uint32_t)result, 0u,
                      runtime->binding_generation);
        service_provider_failure(runtime, result);
        return MICROBLOSSOM_SERVICE_JOB_FAILED;
    }
    if (!microblossom_service_generation_current(
            &status, runtime->binding_generation,
            runtime->identity.endpoint_generation)) {
        service_status_change(runtime, &status);
        return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
    }
    if (status.quiesce_requested) {
        result = cyt_provider_set_idle(runtime->provider, true);
        if (result == CYT_PROVIDER_OK) {
            result = cyt_provider_ack_quiesce(runtime->provider);
        }
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 2u,
                          runtime->binding_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        service_unbind(runtime);
        return MICROBLOSSOM_SERVICE_CONNECTION_CHANGED;
    }

#if defined(BENCH_AVAILABLE)
    if (r5_decode_bench.go == 1u) {
        bench_run(runtime->provider);
        return MICROBLOSSOM_SERVICE_WAITING;
    }
#endif

    {
        struct cyt_provider_wait wait = {.polls_left = 0u};
        size_t request_length = 0u;
        size_t response_length;
        uint16_t edge_count = 0u;
        uint16_t operations = 0u;
        uint16_t decode_status;
        uint32_t marks[SERVICE_TIMING_PHASES + 1u];

        marks[0] = 0u;
        marks[1] = service_cycles();
        result = cyt_provider_receive(
            runtime->provider, response_packet, sizeof(response_packet),
            &request_length, &request_metadata, &wait);
        if (result == CYT_PROVIDER_WOULD_BLOCK) {
            return MICROBLOSSOM_SERVICE_WAITING;
        }
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 3u,
                          runtime->binding_generation);
            service_provider_failure(runtime, result);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        if (request_length > sizeof(request_packet)) {
            record_status(3u, CYT_PROVIDER_PROTOCOL_ERROR,
                          (uint32_t)request_length,
                          runtime->binding_generation);
            clear_job_storage();
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        if (!microblossom_service_prepare_response_metadata(
                &request_metadata, &response_metadata)) {
            record_status(3u, CYT_PROVIDER_PROTOCOL_ERROR,
                          (uint32_t)request_metadata.beat_count,
                          runtime->binding_generation);
            clear_job_storage();
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        marks[2] = service_cycles();
        copy_bytes(request_packet, response_packet, request_length);

        result = cyt_provider_set_idle(runtime->provider, false);
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 4u,
                          runtime->binding_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        service_timing_mmio_operations = 0u;
        service_timing_mmio_cycles = 0u;
        marks[3] = service_cycles();
        decode_status = microblossom_service_decode(
            runtime->provider, request_packet, request_length, correction_edges,
            MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count, &operations);
        marks[4] = service_cycles();
        response_length = microblossom_service_make_response(
            request_packet, request_length, response_packet,
            sizeof(response_packet), decode_status, correction_edges,
            edge_count, operations);

        result = cyt_provider_set_idle(runtime->provider, true);
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 5u,
                          runtime->binding_generation);
            service_close(runtime);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        if (response_length == 0u) {
            record_status(3u, CYT_PROVIDER_PROTOCOL_ERROR, 6u,
                          runtime->binding_generation);
            clear_job_storage();
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }

        result = cyt_provider_read_status(runtime->provider, &status);
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 7u,
                          runtime->binding_generation);
            service_provider_failure(runtime, result);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        if (!microblossom_service_generation_current(
                &status, runtime->binding_generation,
                runtime->identity.endpoint_generation)) {
            service_status_change(runtime, &status);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }

        marks[5] = service_cycles();
        wait.polls_left = MMIO_POLLS;
        result = cyt_provider_send(runtime->provider, response_packet,
                                   response_length, &response_metadata, &wait);
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 8u,
                          runtime->binding_generation);
            service_provider_failure(runtime, result);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        marks[6] = service_cycles();
        /* marks: 1 before the receive that returned this request, 2 after it,
         * 3 before the decode, 4 after it, 5 before the send, 6 after it. */
        service_timing_record(marks);
        record_status(3u, decode_status, operations,
                      runtime->binding_generation);
        clear_job_storage();
        return MICROBLOSSOM_SERVICE_RESPONSE_SENT;
    }
}

void r5_main(void) {
    static const struct cyt_provider_firmware_identity firmware = {
        .runtime_abi = 1u,
        .firmware_abi = 1u,
        .image_identity = {CYT_PROVIDER_IDENTITY_WORD_0,
                           CYT_PROVIDER_IDENTITY_WORD_1,
                           CYT_PROVIDER_IDENTITY_WORD_2,
                           CYT_PROVIDER_IDENTITY_WORD_3,
                           CYT_PROVIDER_IDENTITY_WORD_4,
                           CYT_PROVIDER_IDENTITY_WORD_5,
                           CYT_PROVIDER_IDENTITY_WORD_6,
                           CYT_PROVIDER_IDENTITY_WORD_7},
    };
    struct microblossom_service_runtime runtime;

    record_status(1u, 0u, 0u, 0u);
    service_timing_start();
    cyt_provider_install_r5_transport();
    microblossom_service_runtime_init(&runtime);
    for (;;) {
        (void)microblossom_service_step(&runtime, &firmware);
    }
}

__attribute__((noreturn)) void r5_exception_trap(uint32_t exception_class,
                                                 uint32_t fault_address,
                                                 uint32_t syndrome) {
    /* Publish the exception in the status record (phase 255: class, fault
     * address or undefined-instruction PC, syndrome) before parking the core. */
    record_status(255u, exception_class, fault_address, syndrome);
#if defined(__arm__)
    for (;;) {
        __asm__ volatile("dsb sy\n\twfi" ::: "memory");
    }
#else
    for (;;) {
    }
#endif
}

__attribute__((noreturn)) void r5_internal_trap(void) {
    r5_exception_trap(0u, 0u, 0u);
}
