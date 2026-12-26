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

#if defined(MICROBLOSSOM_WINDOW_SERVICE)
#if !defined(MICROBLOSSOM_RUST_DECODER_LINKED)
#error "the window service requires the Rust decoder"
#endif
#include "microblossom_window_table.h"
#define WINDOW_REQUEST_PACKET_BYTES \
    ((size_t)QSHELL_HEADER_BYTES + 8u + 8u * (size_t)MICROBLOSSOM_WINDOW_BITMAP_WORDS)
#define WINDOW_REQUEST_BEATS \
    ((WINDOW_REQUEST_PACKET_BYTES + QSHELL_BEAT_BYTES - 1u) / QSHELL_BEAT_BYTES)
/* The longest correction: one frame entry and one residual word (88 bytes). */
#define WINDOW_RESPONSE_BEATS 2u
#define WINDOW_FLAG_RESIDUALS UINT16_C(2)
#define WINDOW_PREFIX_BYTES 8u
#define WINDOW_ENTRY_BYTES 20u
#define WINDOW_RESIDUAL_BYTES 12u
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
/* The provider-sized packet buffer receives a record, which is decoded where it lies once
 * its length is checked against the graph-specific request size; the response is then
 * built over it. The provider's packet mover writes and reads it in place, which
 * needs bus-width (16-byte) alignment. */
static uint8_t response_packet[MICROBLOSSOM_PACKET_STORAGE_BYTES] __attribute__((aligned(16)));
#define REQUEST_STORAGE_BYTES ((size_t)MICROBLOSSOM_REQUEST_BEATS * QSHELL_BEAT_BYTES)
static uint16_t correction_edges[MICROBLOSSOM_MAX_CORRECTION_EDGES];
static struct cyt_provider_packet_metadata request_metadata;
static struct cyt_provider_packet_metadata response_metadata;
/* The sent response's bytes and correction entries, cleared before the next receive once
 * the mover has read the response (cyt_provider_send_complete). */
static size_t sent_response_bytes;
static uint16_t sent_correction_entries;
static bool sent_clear_pending;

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
 * response send to this request's receive, 1 receive, 2 busy marking, 3 decode, 4 response build, idle marking and status check, 5 send.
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

/* Word-wide clear and copy for the per-request packet buffers (response build and request
 * staging). The buffers are handled as bytes up to a 4-byte boundary, then as 32-bit words,
 * then as bytes. Other callers keep the byte helpers above. */
typedef uint32_t __attribute__((may_alias)) packet_word;

static void fill_packet_bytes(uint8_t *bytes, uint8_t value, size_t length) {
    const uint32_t word = UINT32_C(0x01010101) * value;
    while (length != 0u && ((uintptr_t)bytes & 3u) != 0u) {
        *bytes++ = value;
        --length;
    }
    while (length >= 4u) {
        *(packet_word *)bytes = word;
        bytes += 4u;
        length -= 4u;
    }
    while (length-- != 0u) {
        *bytes++ = value;
    }
}

static void clear_packet_bytes(uint8_t *bytes, size_t length) {
    fill_packet_bytes(bytes, 0u, length);
}

static void copy_packet_bytes(uint8_t *destination, const uint8_t *source, size_t length) {
    if (((uintptr_t)destination & 3u) != ((uintptr_t)source & 3u)) {
        copy_bytes(destination, source, length);
        return;
    }
    while (length != 0u && ((uintptr_t)destination & 3u) != 0u) {
        *destination++ = *source++;
        --length;
    }
    while (length >= 4u) {
        *(packet_word *)destination = *(const packet_word *)source;
        destination += 4u;
        source += 4u;
        length -= 4u;
    }
    while (length-- != 0u) {
        *destination++ = *source++;
    }
}

/* Zero test of a request region, as bytes up to a 4-byte boundary, then as 32-bit
 * words, then as bytes. */
static bool zero_packet_bytes(const uint8_t *bytes, size_t length) {
    uint32_t any = 0u;
    while (length != 0u && ((uintptr_t)bytes & 3u) != 0u) {
        any |= *bytes++;
        --length;
    }
    while (length >= 32u) {
        const packet_word *words = (const packet_word *)bytes;
        any |= (words[0] | words[1] | words[2] | words[3]) |
               (words[4] | words[5] | words[6] | words[7]);
        bytes += 32u;
        length -= 32u;
    }
    while (length >= 4u) {
        any |= *(const packet_word *)bytes;
        bytes += 4u;
        length -= 4u;
    }
    while (length-- != 0u) {
        any |= *bytes++;
    }
    return any == 0u;
}

/* Equality of two request regions: as 32-bit words when both are 4-byte aligned. */
static bool equal_packet_bytes(const uint8_t *left, const uint8_t *right, size_t length) {
    uint32_t differ = 0u;
    if ((((uintptr_t)left | (uintptr_t)right) & 3u) == 0u) {
        while (length >= 4u) {
            differ |= *(const packet_word *)left ^ *(const packet_word *)right;
            left += 4u;
            right += 4u;
            length -= 4u;
        }
    }
    while (length-- != 0u) {
        differ |= (uint32_t)(*left++ ^ *right++);
    }
    return differ == 0u;
}

/* The graph identity, copied once into word-aligned storage for the request check. */
static const uint8_t *aligned_graph_identity(void) {
    static uint8_t identity[32] __attribute__((aligned(4)));
    static bool copied;
    if (!copied) {
        copy_bytes(identity, microblossom_graph_identity, sizeof(identity));
        copied = true;
    }
    return identity;
}

static bool equal_bytes(const uint8_t *left, const uint8_t *right, size_t length) {
    while (length-- != 0u) {
        if (*left++ != *right++) {
            return false;
        }
    }
    return true;
}

#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
static bool rust_service_contract_fields_match(void) {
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

/* The contract is a constant of the linked image: it is compared once, and a match is
 * remembered. */
static bool rust_service_contract_matched;

static bool rust_service_contract_matches(void) {
    if (!rust_service_contract_matched) {
        rust_service_contract_matched = rust_service_contract_fields_match();
    }
    return rust_service_contract_matched;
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

/* One 64-bit load (LDRD) of an 8-byte aligned accelerator register: the core issues one
 * read instead of two dependent 32-bit loads, and the 32-bit window side receives it as
 * the low word and then the high word. */
static uint64_t rpu_load64(uintptr_t address) {
    return *(volatile uint64_t *)address;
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
    *value = rpu_load64(address);
#else
    struct cyt_provider_wait wait = {.polls_left = MMIO_POLLS};
    result = cyt_provider_app_read64(provider, offset, value, &wait);
#endif
    service_timing_mmio_cycles += service_cycles() - start;
    service_timing_mmio_operations += 1u;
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
    clear_packet_bytes(output->beat_id, sizeof(output->beat_id));
#if defined(MICROBLOSSOM_WINDOW_SERVICE)
    if (input == (const void *)0 || input->beat_count != WINDOW_REQUEST_BEATS) {
        return false;
    }
#else
    if (input == (const void *)0 ||
        input->beat_count != MICROBLOSSOM_REQUEST_BEATS) {
        return false;
    }
#endif
    packet_id = input->beat_id[0];
    if (packet_id >= 64u) {
        return false;
    }
    for (beat = 1u; beat < input->beat_count; ++beat) {
        if (input->beat_id[beat] != packet_id) {
            return false;
        }
    }
#if defined(MICROBLOSSOM_WINDOW_SERVICE)
    output->beat_count = WINDOW_RESPONSE_BEATS;
    fill_packet_bytes(output->beat_id, packet_id, WINDOW_RESPONSE_BEATS);
#else
    output->beat_count = MICROBLOSSOM_RESPONSE_BEATS;
    fill_packet_bytes(output->beat_id, packet_id, MICROBLOSSOM_RESPONSE_BEATS);
#endif
    return true;
}

/* Decodes one request. With `edges_zeroed`, the first MICROBLOSSOM_MAX_CORRECTION_EDGES
 * entries of `edges` are zero on entry: the entry clear and the zero check of the entries
 * after the correction are skipped, because the Rust decoder writes only the first
 * *edge_count entries. A failed decode leaves `edges` zero either way. When
 * `nonzero_extent` is given, it receives the length of the request prefix that can hold
 * nonzero bytes: the end of the defect list once the padding after it has been checked
 * to be zero, the whole request otherwise. */
static uint16_t decode_request(cyt_provider *provider, const uint8_t *packet,
                               size_t length, uint16_t *edges,
                               size_t edge_capacity, uint16_t *edge_count,
                               uint16_t *operations, bool edges_zeroed,
                               size_t *nonzero_extent) {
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

    if (nonzero_extent != (void *)0) {
        *nonzero_extent = length;
    }
    if (edges_zeroed) {
        if (edge_count != (void *)0) {
            *edge_count = 0u;
        }
    } else {
        clear_correction_output(edges, edge_capacity, edge_count);
    }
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
        !equal_packet_bytes(packet + QSHELL_HEADER_BYTES + 8u,
                            aligned_graph_identity(), 32u)) {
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
    if (!zero_packet_bytes(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * count,
                           2u * (MICROBLOSSOM_MAX_DEFECTS - count))) {
        return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                              edge_capacity, edge_count);
    }
    if (nonzero_extent != (void *)0) {
        *nonzero_extent = QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * (size_t)count;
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
        rust_status = edges_zeroed
                          ? microblossom_rust_service_decode_zeroed(
                                &mmio, packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES,
                                count, edges, MICROBLOSSOM_MAX_CORRECTION_EDGES, edge_count,
                                operations)
                          : microblossom_rust_service_decode(
                                &mmio, packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES,
                                count, edges, MICROBLOSSOM_MAX_CORRECTION_EDGES, edge_count,
                                operations);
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
        for (; !edges_zeroed && index < MICROBLOSSOM_MAX_CORRECTION_EDGES; ++index) {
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

uint16_t microblossom_service_decode(cyt_provider *provider, const uint8_t *packet,
                                     size_t length, uint16_t *edges,
                                     size_t edge_capacity, uint16_t *edge_count,
                                     uint16_t *operations) {
    return decode_request(provider, packet, length, edges, edge_capacity, edge_count,
                          operations, false, (void *)0);
}

/* Writes the response record over a copy of the request header in `output`: the header
 * fields that differ from the request, then the result payload. Context, round, route
 * capability, route version and record sequence stay those of the request. */
static void write_response_record(uint8_t *output, uint32_t request_source,
                                  uint32_t request_destination, uint16_t status,
                                  const uint16_t *edges, uint16_t edge_count,
                                  uint16_t operations) {
    size_t index;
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
    store32(output + QSHELL_OFFSET_SOURCE_ENDPOINT_ID, request_destination);
    store32(output + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID, request_source);
    store32(output + QSHELL_HEADER_BYTES, RESULT_MAGIC);
    store16(output + QSHELL_HEADER_BYTES + 4u, SERVICE_VERSION);
    store16(output + QSHELL_HEADER_BYTES + 6u, status);
    copy_packet_bytes(output + QSHELL_HEADER_BYTES + 8u, aligned_graph_identity(), 32u);
    store16(output + QSHELL_HEADER_BYTES + 40u, edge_count);
    store16(output + QSHELL_HEADER_BYTES + 42u, operations);
    for (index = 0u; index < edge_count; ++index) {
        store16(output + QSHELL_HEADER_BYTES + RESPONSE_PREFIX_BYTES + 2u * index,
                edges[index]);
    }
}

/* Builds the response. Only the first `dirty_bytes` bytes of `output` are cleared: the
 * rest of the response extent must already be zero. */
static size_t build_response(
    const uint8_t *input, size_t input_length, uint8_t *output,
    size_t output_capacity, uint16_t status, const uint16_t *edges,
    uint16_t edge_count, uint16_t operations, size_t dirty_bytes) {
    size_t index;
    uint16_t request_defect_count;

    if (output != (void *)0 &&
        output_capacity >= MICROBLOSSOM_RESPONSE_PACKET_BYTES) {
        clear_packet_bytes(output, dirty_bytes < MICROBLOSSOM_RESPONSE_PACKET_BYTES
                                       ? dirty_bytes
                                       : MICROBLOSSOM_RESPONSE_PACKET_BYTES);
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
    write_response_record(output, load32(input + QSHELL_OFFSET_SOURCE_ENDPOINT_ID),
                          load32(input + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID), status,
                          edges, edge_count, operations);
    return MICROBLOSSOM_RESPONSE_PACKET_BYTES;
}

/* Builds the response over the received request in `record`, which holds the
 * `request_length`-byte request and is zero after its first `nonzero_extent` bytes up to
 * the response extent. The request header is kept where the response repeats it, and
 * the request bytes after the response payload are cleared. Rejects the same inputs as
 * build_response. */
#if !defined(MICROBLOSSOM_WINDOW_SERVICE)
static size_t build_response_in_place(uint8_t *record, size_t record_capacity,
                                      size_t request_length, size_t nonzero_extent,
                                      uint16_t status, const uint16_t *edges,
                                      uint16_t edge_count, uint16_t operations) {
    size_t index;
    size_t written;
    uint16_t request_defect_count;

    if (record == (void *)0 || edges == (const void *)0 ||
        request_length != MICROBLOSSOM_REQUEST_PACKET_BYTES ||
        record_capacity < MICROBLOSSOM_RESPONSE_PACKET_BYTES) {
        return 0u;
    }
    request_defect_count = load16(record + QSHELL_HEADER_BYTES + 6u);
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
    write_response_record(record, load32(record + QSHELL_OFFSET_SOURCE_ENDPOINT_ID),
                          load32(record + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID), status,
                          edges, edge_count, operations);
    written = QSHELL_HEADER_BYTES + RESPONSE_PREFIX_BYTES + 2u * (size_t)edge_count;
    if (nonzero_extent > request_length) {
        nonzero_extent = request_length;
    }
    if (written < nonzero_extent) {
        clear_packet_bytes(record + written, nonzero_extent - written);
    }
    return MICROBLOSSOM_RESPONSE_PACKET_BYTES;
}
#endif

#if defined(MICROBLOSSOM_WINDOW_SERVICE)
/* Sliding-window decoding service.
 *
 * Request (schema MICROBLOSSOM_SCHEMA_WINDOW_REQUEST, END_OF_ROUND): u32 frame
 * generation | u16 window | u16 flags (bit 1: return residual syndromes), then the
 * window's detector bitmap from payload word 1, bit i = window detector i. The graph is
 * the disjoint union of the window graphs; the window table maps each window detector to
 * its vertex in that window's component (or to none: detectors outside the decoded
 * component are ignored).
 *
 * Correction (pauli_frame_xor, END_OF_ROUND): the request header with class CORRECTION
 * and endpoints swapped; one frame entry (word 0, X mask = committed observable flip),
 * and, with residuals requested, one residual word for the next window's request: the
 * committed edges that cross the commit boundary toggle their far endpoint's bitmap bit.
 * An edge is committed when the window table says so: an endpoint lies in the commit
 * region, or the window is final. */

_Static_assert(WINDOW_REQUEST_BEATS <= MICROBLOSSOM_REQUEST_BEATS,
               "window request exceeds the request storage");
_Static_assert((QSHELL_HEADER_BYTES + WINDOW_PREFIX_BYTES + WINDOW_ENTRY_BYTES +
                WINDOW_RESIDUAL_BYTES + QSHELL_BEAT_BYTES - 1u) / QSHELL_BEAT_BYTES ==
                   WINDOW_RESPONSE_BEATS,
               "window corrections fit their beat bound");
_Static_assert(MICROBLOSSOM_WINDOW_EDGE_COUNT == MICROBLOSSOM_GRAPH_EDGE_COUNT,
               "window table and graph disagree");

static uint8_t window_defects[2u * MICROBLOSSOM_MAX_DEFECTS] __attribute__((aligned(4)));

struct window_result {
    uint32_t generation;
    bool residuals;
    uint64_t flip;
    uint64_t residual_mask;
};

static uint16_t decode_window_request(cyt_provider *provider, const uint8_t *packet,
                                      size_t length, uint16_t *edges, uint16_t *edge_count,
                                      uint16_t *operations, struct window_result *window) {
    const uint8_t *payload = packet + QSHELL_HEADER_BYTES;
    uint16_t index;
    uint16_t flags;
    uint16_t count = 0u;
    uint16_t detectors;
    uint16_t rust_status;
    size_t bit;

    *edge_count = 0u;
    *operations = 0u;
    window->flip = 0u;
    window->residual_mask = 0u;
    if (length != WINDOW_REQUEST_PACKET_BYTES ||
        load32(packet + QSHELL_OFFSET_MAGIC) != QSHELL_MAGIC ||
        packet[QSHELL_OFFSET_ABI_VERSION] != QSHELL_ABI_VERSION ||
        packet[QSHELL_OFFSET_RECORD_CLASS] != QSHELL_CLASS_SYNDROME ||
        load16(packet + QSHELL_OFFSET_FLAGS) != QSHELL_FLAG_END_OF_ROUND ||
        load16(packet + QSHELL_OFFSET_HEADER_BYTES) != QSHELL_HEADER_BYTES ||
        load16(packet + QSHELL_OFFSET_RESERVED) != 0u ||
        load32(packet + QSHELL_OFFSET_PAYLOAD_BYTES) !=
            WINDOW_REQUEST_PACKET_BYTES - QSHELL_HEADER_BYTES ||
        load32(packet + QSHELL_OFFSET_SCHEMA_ID) != MICROBLOSSOM_SCHEMA_WINDOW_REQUEST ||
        load32(packet + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID) == 0u ||
        load32(packet + QSHELL_OFFSET_ROUTE_VERSION) == 0u ||
        load32(packet + QSHELL_OFFSET_RECORD_SEQUENCE) != 0u) {
        return MICROBLOSSOM_DECODE_MALFORMED_RECORD;
    }
    window->generation = load32(payload);
    index = load16(payload + 4u);
    flags = load16(payload + 6u);
    if (window->generation == 0u || index >= MICROBLOSSOM_WINDOW_COUNT ||
        (flags & (uint16_t)~WINDOW_FLAG_RESIDUALS) != 0u) {
        return MICROBLOSSOM_DECODE_MALFORMED_RECORD;
    }
    window->residuals = (flags & WINDOW_FLAG_RESIDUALS) != 0u &&
                        !microblossom_window_final[index];
    detectors = microblossom_window_detectors[index];
    for (bit = 0u; bit < 64u * (size_t)MICROBLOSSOM_WINDOW_BITMAP_WORDS; ++bit) {
        if ((payload[8u + bit / 8u] & (uint8_t)(1u << (bit % 8u))) == 0u) {
            continue;
        }
        if (bit >= detectors) {
            return MICROBLOSSOM_DECODE_INVALID_SYNDROME;
        }
        {
            const uint16_t vertex = microblossom_window_vertex_of_detector[index][bit];
            if (vertex == MICROBLOSSOM_WINDOW_NO_VERTEX) {
                continue;
            }
            store16(window_defects + 2u * count, vertex);
            ++count;
        }
    }
    if (!rust_service_contract_matches()) {
        return MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE;
    }
    {
        const struct microblossom_rust_mmio mmio = {
            .context = provider,
            .read64 = rust_read64,
            .write64 = rust_write64,
        };
        rust_status = microblossom_rust_service_decode_zeroed(
            &mmio, window_defects, count, edges, MICROBLOSSOM_MAX_CORRECTION_EDGES,
            edge_count, operations);
    }
    clear_bytes(window_defects, 2u * (size_t)count);
    if (rust_status != MICROBLOSSOM_DECODE_OK) {
        return rust_status;
    }
    if (*operations > MMIO_POLLS || *edge_count > MICROBLOSSOM_MAX_CORRECTION_EDGES ||
        (count == 0u) != (*edge_count == 0u)) {
        return MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE;
    }
    for (index = 0u; index < *edge_count; ++index) {
        const uint16_t edge = edges[index];
        uint8_t info;
        if (edge >= MICROBLOSSOM_GRAPH_EDGE_COUNT ||
            (index != 0u && edge <= edges[index - 1u])) {
            return MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE;
        }
        info = microblossom_window_edge_info[edge];
        if ((info & MICROBLOSSOM_WINDOW_EDGE_COMMITTED) == 0u) {
            continue;
        }
        if ((info & MICROBLOSSOM_WINDOW_EDGE_OBSERVABLE) != 0u) {
            window->flip ^= 1u;
        }
        if ((info & MICROBLOSSOM_WINDOW_EDGE_RESIDUAL) != 0u) {
            window->residual_mask ^= UINT64_C(1) << microblossom_window_edge_residual_bit[edge];
        }
    }
    if (!window->residuals) {
        window->residual_mask = 0u;
    }
    return MICROBLOSSOM_DECODE_OK;
}

/* Writes the correction over the request in `record` and returns its length. */
static size_t build_window_response_in_place(uint8_t *record, const struct window_result *window) {
    uint8_t *payload = record + QSHELL_HEADER_BYTES;
    const uint32_t source = load32(record + QSHELL_OFFSET_SOURCE_ENDPOINT_ID);
    const uint32_t destination = load32(record + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID);
    const uint16_t entry_count = window->flip != 0u ? 1u : 0u;
    const uint16_t residual_count = window->residual_mask != 0u ? 1u : 0u;
    const size_t residual_offset =
        WINDOW_PREFIX_BYTES + WINDOW_ENTRY_BYTES * (size_t)entry_count;
    const size_t payload_bytes = residual_offset + WINDOW_RESIDUAL_BYTES * (size_t)residual_count;
    size_t index;

    record[QSHELL_OFFSET_RECORD_CLASS] = QSHELL_CLASS_CORRECTION;
    store32(record + QSHELL_OFFSET_PAYLOAD_BYTES, (uint32_t)payload_bytes);
    store32(record + QSHELL_OFFSET_SCHEMA_ID, QSHELL_SCHEMA_PAULI_FRAME_XOR);
    store32(record + QSHELL_OFFSET_SOURCE_ENDPOINT_ID, destination);
    store32(record + QSHELL_OFFSET_DESTINATION_ENDPOINT_ID, source);
    clear_bytes(payload, WINDOW_REQUEST_PACKET_BYTES - QSHELL_HEADER_BYTES);
    store32(payload, window->generation);
    store16(payload + 4u, entry_count);
    store16(payload + 6u, residual_count);
    /* The shell rejects zero masks: a window that does not flip the frame commits with no
     * entry. Entry 0: word 0, X mask bit 0, Z mask 0. */
    if (entry_count != 0u) {
        payload[WINDOW_PREFIX_BYTES + 4u] = 1u;
    }
    if (residual_count != 0u) {
        store32(payload + residual_offset, MICROBLOSSOM_WINDOW_RESIDUAL_WORD);
        for (index = 0u; index < 8u; ++index) {
            payload[residual_offset + 4u + index] =
                (uint8_t)(window->residual_mask >> (8u * index));
        }
    }
    return QSHELL_HEADER_BYTES + payload_bytes;
}

size_t microblossom_window_service_respond(cyt_provider *provider, uint8_t *record,
                                           size_t length, uint16_t *status) {
    struct window_result window;
    uint16_t edge_count = 0u;
    uint16_t operations = 0u;
    *status = decode_window_request(provider, record, length, correction_edges, &edge_count,
                                    &operations, &window);
    for (; edge_count != 0u; --edge_count) {
        correction_edges[edge_count - 1u] = 0u;
    }
    if (*status != MICROBLOSSOM_DECODE_OK) {
        return 0u;
    }
    return build_window_response_in_place(record, &window);
}
#endif

size_t microblossom_service_make_response(
    const uint8_t *input, size_t input_length, uint8_t *output,
    size_t output_capacity, uint16_t status, const uint16_t *edges,
    uint16_t edge_count, uint16_t operations) {
    return build_response(input, input_length, output, output_capacity, status, edges,
                          edge_count, operations, MICROBLOSSOM_RESPONSE_PACKET_BYTES);
}

static void clear_packet_metadata(
    struct cyt_provider_packet_metadata *metadata) {
    metadata->beat_count = 0u;
    clear_packet_bytes(metadata->beat_id, sizeof(metadata->beat_id));
}

static void clear_job_storage(void) {
    sent_clear_pending = false;
    clear_packet_bytes(response_packet, sizeof(response_packet));
    clear_correction_output(correction_edges,
                            MICROBLOSSOM_MAX_CORRECTION_EDGES, (void *)0);
    clear_packet_metadata(&request_metadata);
    clear_packet_metadata(&response_metadata);
}

/* Job storage is all zero when a request is received. After a sent response only the
 * bytes and correction entries this request wrote are nonzero, so only those are cleared,
 * before the next receive. Every other exit from a request clears the whole storage
 * (clear_job_storage). */
static void clear_sent_job_storage(size_t response_bytes, uint16_t correction_entries) {
    size_t index;
    sent_clear_pending = false;
    clear_packet_bytes(response_packet, response_bytes);
    for (index = 0u; index < correction_entries; ++index) {
        correction_edges[index] = 0u;
    }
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

    {
        struct cyt_provider_wait wait = {.polls_left = 0u};
        size_t request_length = 0u;
        size_t request_extent = 0u;
        size_t response_length;
        uint16_t edge_count = 0u;
        uint16_t operations = 0u;
        uint16_t decode_status;
        uint32_t marks[SERVICE_TIMING_PHASES + 1u];

        /* The send returned when the pull was requested: the response may be cleared,
         * and the buffer armed for the next request, only once the mover has read it. */
        if (sent_clear_pending) {
            wait.polls_left = MMIO_POLLS;
            result = cyt_provider_send_complete(runtime->provider, &wait);
            if (result != CYT_PROVIDER_OK) {
                record_status(3u, (uint32_t)result, 9u,
                              runtime->binding_generation);
                service_provider_failure(runtime, result);
                return MICROBLOSSOM_SERVICE_JOB_FAILED;
            }
            clear_sent_job_storage(sent_response_bytes, sent_correction_entries);
            wait.polls_left = 0u;
        }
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
        if (request_length > REQUEST_STORAGE_BYTES) {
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
        /* correction_edges is all zero here, and response_packet is zero after the
         * received record (job storage invariant, clear_sent_job_storage). */
#if defined(MICROBLOSSOM_WINDOW_SERVICE)
        (void)request_extent;
        (void)edge_count;
        response_length = microblossom_window_service_respond(
            runtime->provider, response_packet, request_length, &decode_status);
        /* Corrections are one or two beats long. */
        response_metadata.beat_count =
            (uint16_t)((response_length + QSHELL_BEAT_BYTES - 1u) / QSHELL_BEAT_BYTES);
        marks[4] = service_cycles();
#else
        decode_status = decode_request(
            runtime->provider, response_packet, request_length, correction_edges,
            MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count, &operations, true,
            &request_extent);
        marks[4] = service_cycles();
        response_length = build_response_in_place(
            response_packet, sizeof(response_packet), request_length, request_extent,
            decode_status, correction_edges, edge_count, operations);
#endif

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
#if defined(MICROBLOSSOM_WINDOW_SERVICE)
        /* The correction overwrote the request; both lie within the request extent. */
        sent_response_bytes = request_length > response_length ? request_length : response_length;
        sent_correction_entries = 0u;
        sent_clear_pending = true;
#else
        {
            const uint16_t sent_edges = decode_status == MICROBLOSSOM_DECODE_OK ? edge_count : 0u;
            sent_response_bytes = QSHELL_HEADER_BYTES + RESPONSE_PREFIX_BYTES + 2u * (size_t)sent_edges;
            sent_correction_entries = sent_edges;
            sent_clear_pending = true;
        }
#endif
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
