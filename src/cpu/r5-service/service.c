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

/* Little-endian field access. A field at its natural alignment (every header and
 * defect field of the word-aligned packet buffers) is one load or store; other
 * addresses go byte by byte. Both orders give the same value on the little-endian R5
 * and on the hosted models. */
typedef uint16_t __attribute__((may_alias)) packet_half;

static inline __attribute__((always_inline)) uint16_t load16(const uint8_t *bytes) {
    if (((uintptr_t)bytes & 1u) == 0u) {
        return *(const packet_half *)bytes;
    }
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8u);
}

static inline __attribute__((always_inline)) uint32_t load32(const uint8_t *bytes) {
    if (((uintptr_t)bytes & 3u) == 0u) {
        return *(const uint32_t __attribute__((may_alias)) *)bytes;
    }
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8u) |
           ((uint32_t)bytes[2] << 16u) | ((uint32_t)bytes[3] << 24u);
}

static inline __attribute__((always_inline)) void store16(uint8_t *bytes, uint16_t value) {
    if (((uintptr_t)bytes & 1u) == 0u) {
        *(packet_half *)bytes = value;
        return;
    }
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8u);
}

static inline __attribute__((always_inline)) void store32(uint8_t *bytes, uint32_t value) {
    if (((uintptr_t)bytes & 3u) == 0u) {
        *(uint32_t __attribute__((may_alias)) *)bytes = value;
        return;
    }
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

/* Zero test of a request region: the OR of all its bytes, as bytes up to a 4-byte boundary,
 * then as 32-bit words (on the R5 eight at a time by one load-multiple from TCM), then as
 * bytes. No early exit: the time does not depend on the contents. */
static bool zero_packet_bytes(const uint8_t *bytes, size_t length) {
    uint32_t any = 0u;
    while (length != 0u && ((uintptr_t)bytes & 3u) != 0u) {
        any |= *bytes++;
        --length;
    }
#if defined(__arm__)
    if (length >= 32u) {
        size_t blocks = length / 32u;
        length -= blocks * 32u;
        __asm__("1:\n\t"
                "ldm %[p]!, {r4-r10, r12}\n\t"
                "orr r4, r4, r5\n\t"
                "orr r6, r6, r7\n\t"
                "orr r8, r8, r9\n\t"
                "orr r10, r10, r12\n\t"
                "orr r4, r4, r6\n\t"
                "orr r8, r8, r10\n\t"
                "orr %[any], %[any], r4\n\t"
                "subs %[n], %[n], #1\n\t"
                "orr %[any], %[any], r8\n\t"
                "bne 1b"
                : [any] "+r"(any), [p] "+r"(bytes), [n] "+r"(blocks)
                :
                : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r12", "cc", "memory");
    }
#else
    while (length >= 32u) {
        const packet_word *words = (const packet_word *)bytes;
        any |= (words[0] | words[1] | words[2] | words[3]) |
               (words[4] | words[5] | words[6] | words[7]);
        bytes += 32u;
        length -= 32u;
    }
#endif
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

/* Zero test of request bytes [start, end) of a received packet of `length` bytes, with the
 * provider's nonzero-beat summary of that packet (cyt_provider_rx_nonzero_beats) when
 * there is one: a 64-byte beat wholly inside the range (or, in the final beat, up to the
 * packet end) is zero exactly when its summary bit is clear, so it is not read. Partial
 * beats, and beats the summary does not cover (32 and after), are scanned. Without a
 * summary the whole range is scanned. Both give the same result. */
/* Zero test of [start, end) with `packet` word-aligned, `start` even, `end` a multiple of 4
 * and end - start < 64 (the partial beat before the summarized beats): an optional
 * halfword, then up to 15 words read without a loop, by entry into an unrolled run. */
static inline __attribute__((always_inline)) bool zero_short_range(const uint8_t *packet,
                                                                    size_t start, size_t end) {
    const packet_word *words = (const packet_word *)(packet + end);
    uint32_t any = (start & 2u) != 0u ? *(const packet_half *)(packet + start) : 0u;
    switch ((end - ((start + 3u) & ~(size_t)3u)) / 4u) {
    case 15: any |= words[-15]; /* fall through */
    case 14: any |= words[-14]; /* fall through */
    case 13: any |= words[-13]; /* fall through */
    case 12: any |= words[-12]; /* fall through */
    case 11: any |= words[-11]; /* fall through */
    case 10: any |= words[-10]; /* fall through */
    case 9: any |= words[-9]; /* fall through */
    case 8: any |= words[-8]; /* fall through */
    case 7: any |= words[-7]; /* fall through */
    case 6: any |= words[-6]; /* fall through */
    case 5: any |= words[-5]; /* fall through */
    case 4: any |= words[-4]; /* fall through */
    case 3: any |= words[-3]; /* fall through */
    case 2: any |= words[-2]; /* fall through */
    case 1: any |= words[-1]; /* fall through */
    default: break;
    }
    return any == 0u;
}

static bool zero_request_range(const uint8_t *packet, size_t start, size_t end, size_t length,
                               const uint32_t *nonzero_beats) {
    size_t first_whole;
    size_t end_whole;
    size_t head_end;
    if (nonzero_beats == (const void *)0 || start >= end) {
        return zero_packet_bytes(packet + start, end - start);
    }
    /* Whole beats: from the first beat starting at or after `start` to the last beat
     * ending at or before `end` (or, at the packet end, the final partial beat). */
    first_whole = (start + 63u) / 64u;
    end_whole = end == length ? (end + 63u) / 64u : end / 64u;
    head_end = first_whole * 64u < end ? first_whole * 64u : end;
    if (start < head_end) {
        const bool head_zero =
            ((((uintptr_t)packet | start) & 1u) | ((uintptr_t)packet & 2u) | (head_end & 3u)) == 0u
                ? zero_short_range(packet, start, head_end)
                : zero_packet_bytes(packet + start, head_end - start);
        if (!head_zero) {
            return false;
        }
    }
    if (first_whole < end_whole) {
        const size_t summarized_end = end_whole < 32u ? end_whole : 32u;
        if (first_whole < summarized_end) {
            const uint32_t below_end = summarized_end == 32u ? UINT32_MAX
                                                             : (UINT32_C(1) << summarized_end) - 1u;
            const uint32_t below_first = (UINT32_C(1) << first_whole) - 1u;
            if ((*nonzero_beats & below_end & ~below_first) != 0u) {
                return false;
            }
        }
        if (end_whole > 32u) {
            const size_t from = (first_whole > 32u ? first_whole : 32u) * 64u;
            const size_t to = end_whole * 64u < end ? end_whole * 64u : end;
            if (from < to && !zero_packet_bytes(packet + from, to - from)) {
                return false;
            }
        }
    }
    /* A partial beat at the end of the range that is not the packet's final beat. */
    if (end != length && end % 64u != 0u && end_whole * 64u >= head_end &&
        end_whole >= first_whole) {
        if (!zero_packet_bytes(packet + end_whole * 64u, end - end_whole * 64u)) {
            return false;
        }
    }
    return true;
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
static inline __attribute__((always_inline)) const uint8_t *aligned_graph_identity(void) {
    static uint8_t identity[32] __attribute__((aligned(4)));
    static bool copied;
    if (!copied) {
        copy_bytes(identity, microblossom_graph_identity, sizeof(identity));
        copied = true;
    }
    return identity;
}

/* The 32-byte graph identity field of a packet against, or from, the aligned copy: eight
 * word accesses without a loop when the field is word-aligned (always, in the packet
 * buffers), the general helpers otherwise. */
static inline __attribute__((always_inline)) bool identity_field_equal(const uint8_t *field, const uint8_t *identity) {
    if (((uintptr_t)field & 3u) == 0u) {
        const packet_word *a = (const packet_word *)field;
        const packet_word *b = (const packet_word *)identity;
        return (((a[0] ^ b[0]) | (a[1] ^ b[1])) | ((a[2] ^ b[2]) | (a[3] ^ b[3])) |
                ((a[4] ^ b[4]) | (a[5] ^ b[5])) | ((a[6] ^ b[6]) | (a[7] ^ b[7]))) == 0u;
    }
    return equal_packet_bytes(field, identity, 32u);
}

static void identity_field_copy(uint8_t *field, const uint8_t *identity) {
    if (((uintptr_t)field & 3u) == 0u) {
        packet_word *a = (packet_word *)field;
        const packet_word *b = (const packet_word *)identity;
        a[0] = b[0]; a[1] = b[1]; a[2] = b[2]; a[3] = b[3];
        a[4] = b[4]; a[5] = b[5]; a[6] = b[6]; a[7] = b[7];
        return;
    }
    copy_packet_bytes(field, identity, 32u);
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

static inline __attribute__((always_inline)) bool generation_current(
    const struct cyt_provider_status *status, uint32_t binding_generation,
    uint32_t endpoint_generation);

bool microblossom_service_generation_current(
    const struct cyt_provider_status *status, uint32_t binding_generation,
    uint32_t endpoint_generation) {
    return generation_current(status, binding_generation, endpoint_generation);
}

static inline __attribute__((always_inline)) bool generation_current(
    const struct cyt_provider_status *status, uint32_t binding_generation,
    uint32_t endpoint_generation) {
    return status != (const void *)0 && binding_generation != 0u &&
           endpoint_generation != 0u && status->available && status->healthy &&
           status->selected && status->generation_acknowledged && !status->aborted &&
           status->binding_generation == binding_generation &&
           status->endpoint_generation == endpoint_generation;
}

/* The bound service's binding check. STATUS alone (cyt_provider_read_binding_status, which
 * reports the generations this firmware published and acknowledged) decides a current
 * binding: while the provider is healthy, selected and the generation acknowledged, the
 * provider's generation registers equal them. Otherwise the registers are read, so a
 * status change sees the provider's own values. */
static enum cyt_provider_result service_read_bound_status(
    cyt_provider *provider, uint32_t binding_generation, uint32_t endpoint_generation,
    struct cyt_provider_status *status, bool *current) {
    enum cyt_provider_result result = cyt_provider_read_binding_status(provider, status);
    if (result != CYT_PROVIDER_OK) {
        return result;
    }
    *current = generation_current(status, binding_generation,
                                                       endpoint_generation);
    if (*current) {
        return CYT_PROVIDER_OK;
    }
    result = cyt_provider_read_status(provider, status);
    if (result == CYT_PROVIDER_OK) {
        *current = generation_current(status, binding_generation,
                                                           endpoint_generation);
    }
    return result;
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
    if (input == (const void *)0 ||
        input->beat_count != MICROBLOSSOM_REQUEST_BEATS ||
        (packet_id = input->beat_id[0]) >= 64u) {
        clear_packet_bytes(output->beat_id, sizeof(output->beat_id));
        return false;
    }
    if (((uintptr_t)input->beat_id & 3u) == 0u) {
        /* The request's identities a word at a time (four per word), then the tail. */
        const packet_word pattern = UINT32_C(0x01010101) * packet_id;
        const packet_word *ids = (const packet_word *)input->beat_id;
        packet_word differ = 0u;
        for (beat = 0u; beat + 4u <= MICROBLOSSOM_REQUEST_BEATS; beat += 4u) {
            differ |= ids[beat / 4u] ^ pattern;
        }
        for (; beat < MICROBLOSSOM_REQUEST_BEATS; ++beat) {
            differ |= (packet_word)(input->beat_id[beat] ^ packet_id);
        }
        if (differ != 0u) {
            clear_packet_bytes(output->beat_id, sizeof(output->beat_id));
            return false;
        }
    } else {
        for (beat = 1u; beat < MICROBLOSSOM_REQUEST_BEATS; ++beat) {
            if (input->beat_id[beat] != packet_id) {
                clear_packet_bytes(output->beat_id, sizeof(output->beat_id));
                return false;
            }
        }
    }
    output->beat_count = MICROBLOSSOM_RESPONSE_BEATS;
    /* The response beats carry the request's identity, the entries after them are zero:
     * one pass over the identity array, a word at a time where it is word-aligned. */
#if (MICROBLOSSOM_RESPONSE_BEATS % 4) == 0 && (CYT_PROVIDER_MAX_PACKET_BEATS % 4) == 0
    if (((uintptr_t)output->beat_id & 3u) == 0u) {
        const packet_word pattern = UINT32_C(0x01010101) * packet_id;
        packet_word *ids = (packet_word *)output->beat_id;
        for (beat = 0u; beat < MICROBLOSSOM_RESPONSE_BEATS / 4u; ++beat) {
            ids[beat] = pattern;
        }
        for (; beat < CYT_PROVIDER_MAX_PACKET_BEATS / 4u; ++beat) {
            ids[beat] = 0u;
        }
        return true;
    }
#endif
    fill_packet_bytes(output->beat_id, packet_id, MICROBLOSSOM_RESPONSE_BEATS);
    clear_packet_bytes(output->beat_id + MICROBLOSSOM_RESPONSE_BEATS,
                       sizeof(output->beat_id) - MICROBLOSSOM_RESPONSE_BEATS);
    return true;
}

/* The request's QShell header and request-prefix fields (all but the graph identity).
 * In a word-aligned packet each header word is one load; the byte, halfword and
 * reserved fields that share a word are compared together. Other addresses check field
 * by field; both accept exactly the same records. */
static __attribute__((noinline)) bool request_header_fields_valid_unaligned(
    const uint8_t *packet) {
    return !(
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
        load16(packet + QSHELL_HEADER_BYTES + 4u) != SERVICE_VERSION);
}

static inline __attribute__((always_inline)) bool request_header_fields_valid(const uint8_t *packet) {
    if (__builtin_expect(((uintptr_t)packet & 3u) == 0u, 1)) {
        const packet_word *w = (const packet_word *)packet;
        return w[QSHELL_OFFSET_MAGIC / 4u] == QSHELL_MAGIC &&
               w[QSHELL_OFFSET_ABI_VERSION / 4u] ==
                   ((uint32_t)QSHELL_ABI_VERSION |
                    ((uint32_t)QSHELL_CLASS_SYNDROME << 8u) |
                    ((uint32_t)QSHELL_FLAG_END_OF_ROUND << 16u)) &&
               w[QSHELL_OFFSET_HEADER_BYTES / 4u] == (uint32_t)QSHELL_HEADER_BYTES &&
               w[QSHELL_OFFSET_PAYLOAD_BYTES / 4u] == MICROBLOSSOM_REQUEST_PAYLOAD_BYTES &&
               w[QSHELL_OFFSET_SCHEMA_ID / 4u] == MICROBLOSSOM_SCHEMA_DECODE_REQUEST &&
               w[QSHELL_OFFSET_DESTINATION_ENDPOINT_ID / 4u] != 0u &&
               w[QSHELL_OFFSET_ROUTE_VERSION / 4u] != 0u &&
               w[QSHELL_OFFSET_RECORD_SEQUENCE / 4u] == 0u &&
               w[QSHELL_HEADER_BYTES / 4u] == REQUEST_MAGIC &&
               (uint16_t)w[QSHELL_HEADER_BYTES / 4u + 1u] == SERVICE_VERSION;
    }
    return request_header_fields_valid_unaligned(packet);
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
                               size_t *nonzero_extent, const uint32_t *nonzero_beats) {
    uint16_t count;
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
        !request_header_fields_valid(packet) ||
        !identity_field_equal(packet + QSHELL_HEADER_BYTES + 8u, aligned_graph_identity())) {
        return decode_failure(MICROBLOSSOM_DECODE_MALFORMED_RECORD, edges,
                              edge_capacity, edge_count);
    }

    count = load16(packet + QSHELL_HEADER_BYTES + 6u);
    if (count > MICROBLOSSOM_MAX_DEFECTS) {
        return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                              edge_capacity, edge_count);
    }
    {
        /* Every defect is a real vertex, strictly above the one before it; the tests of
         * all defects are accumulated and branched on once. The virtual-vertex lookup
         * reads vertex 0 for an out-of-range defect, which the range test rejects. */
        int32_t before = -1;
        uint32_t invalid = 0u;
        for (index = 0u; index < count; ++index) {
            const uint16_t defect =
                load16(packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * index);
            const uint32_t in_range = defect < MICROBLOSSOM_GRAPH_VERTEX_COUNT;
            invalid |= (in_range ^ 1u) |
                       (uint32_t)vertex_is_virtual(in_range ? defect : 0u) |
                       (uint32_t)((int32_t)defect <= before);
            before = (int32_t)defect;
        }
        if (invalid != 0u) {
            return decode_failure(MICROBLOSSOM_DECODE_INVALID_SYNDROME, edges,
                                  edge_capacity, edge_count);
        }
    }
    if (!zero_request_range(packet, QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES + 2u * count,
                            QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES +
                                2u * (size_t)MICROBLOSSOM_MAX_DEFECTS,
                            length, nonzero_beats)) {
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
        if (count == 0u) {
            /* The empty syndrome, validated above: the decoder returns the empty
             * correction without an accelerator operation, so it is not entered. The
             * correction output and the operation count are already zero. */
#if defined(MICROBLOSSOM_RPU_DIRECT)
            service_timing_mmio_operations = 0u;
#endif
            return MICROBLOSSOM_DECODE_OK;
        }
#if defined(MICROBLOSSOM_RPU_DIRECT)
        /* The service step's decode reaches the accelerator through the direct window
         * itself: one device access per register operation, no callbacks. */
        if (edges_zeroed) {
            rust_status = microblossom_rust_service_decode_window(
                RPU_ACCELERATOR_BASE, packet + QSHELL_HEADER_BYTES + REQUEST_PREFIX_BYTES,
                count, edges, MICROBLOSSOM_MAX_CORRECTION_EDGES, edge_count, operations);
            service_timing_mmio_operations = *operations;
        } else
#endif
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
        {
            /* Every edge exists and is strictly above the one before it; accumulated
             * and branched on once. */
            const uint16_t edges_written = *edge_count;
            int32_t before = -1;
            uint32_t invalid = 0u;
            for (index = 0u; index < edges_written; ++index) {
                const int32_t edge = (int32_t)edges[index];
                invalid |= (uint32_t)(edge >= (int32_t)MICROBLOSSOM_GRAPH_EDGE_COUNT) |
                           (uint32_t)(edge <= before);
                before = edge;
            }
            if (invalid != 0u) {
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
                          operations, false, (void *)0, (const uint32_t *)0);
}

/* Writes the response record over a copy of the request header in `output`: the header
 * fields that differ from the request, then the result payload. Context, round, route
 * capability, route version and record sequence stay those of the request. */
static void write_response_record(uint8_t *output, uint32_t request_source,
                                  uint32_t request_destination, uint16_t status,
                                  const uint16_t *edges, uint16_t edge_count,
                                  uint16_t operations) {
    size_t index;
    if (((uintptr_t)output & 3u) == 0u) {
        /* Word-aligned record: the fields that share a word are written together. */
        packet_word *w = (packet_word *)output;
        w[QSHELL_OFFSET_MAGIC / 4u] = QSHELL_MAGIC;
        w[QSHELL_OFFSET_ABI_VERSION / 4u] = (uint32_t)QSHELL_ABI_VERSION |
                                             ((uint32_t)QSHELL_CLASS_CORRECTION << 8u) |
                                             ((uint32_t)QSHELL_FLAG_END_OF_ROUND << 16u);
        w[QSHELL_OFFSET_HEADER_BYTES / 4u] = (uint32_t)QSHELL_HEADER_BYTES;
        w[QSHELL_OFFSET_PAYLOAD_BYTES / 4u] = MICROBLOSSOM_RESPONSE_PAYLOAD_BYTES;
        w[QSHELL_OFFSET_SCHEMA_ID / 4u] = MICROBLOSSOM_SCHEMA_DECODE_RESULT;
        w[QSHELL_OFFSET_SOURCE_ENDPOINT_ID / 4u] = request_destination;
        w[QSHELL_OFFSET_DESTINATION_ENDPOINT_ID / 4u] = request_source;
        w[QSHELL_HEADER_BYTES / 4u] = RESULT_MAGIC;
        w[QSHELL_HEADER_BYTES / 4u + 1u] = (uint32_t)SERVICE_VERSION | ((uint32_t)status << 16u);
        identity_field_copy(output + QSHELL_HEADER_BYTES + 8u, aligned_graph_identity());
        w[(QSHELL_HEADER_BYTES + 40u) / 4u] = (uint32_t)edge_count | ((uint32_t)operations << 16u);
    } else {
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
        identity_field_copy(output + QSHELL_HEADER_BYTES + 8u, aligned_graph_identity());
        store16(output + QSHELL_HEADER_BYTES + 40u, edge_count);
        store16(output + QSHELL_HEADER_BYTES + 42u, operations);
    }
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
#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
    /* The decoder workspace is initialized here, not by the first request, and the
     * accelerator is verified again by the next decode. */
    (void)microblossom_rust_service_prepare();
    (void)microblossom_rust_service_unprepare();
#endif
}

static void service_unbind(struct microblossom_service_runtime *runtime) {
    runtime->connection = MICROBLOSSOM_SERVICE_OPEN_UNBOUND;
    runtime->binding_generation = 0u;
    clear_job_storage();
#if defined(MICROBLOSSOM_RUST_DECODER_LINKED)
    /* The next binding's first decode verifies and resets the accelerator again. */
    (void)microblossom_rust_service_unprepare();
#endif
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

/* ---- On-core decode bench (MICROBLOSSOM_ONCORE_BENCH) ----
 * The host preloads a batch of shots into the OCM bench region (oncore_shots) through the debugger,
 * sets go = 1 and waits for state 2. The core decodes each shot of the batch once. The timed span is the
 * call to the accelerator decode, microblossom_rust_service_decode_window, with the defects already
 * parsed into the shot record: the request-packet checks of decode_request, the graph contract check and
 * the response build are outside it. The Rust decoder stamps the PMU cycle counter at its phase
 * boundaries (MICROBLOSSOM_BENCH_STAMPS, decoder.rs); the stamps give the phases of each decode. The
 * correction output is checked against the expected CRC32 after the timed call, outside every span.
 *
 * Shot batch layout (OCM, shot buffer at oncore_shots):
 *   u32 count, then the shot records: u16 n, then n u16 defect vertices (little-endian), each record
 *   padded to a multiple of 4 bytes; shot_bytes counts the records;
 *   at expected_offset (a multiple of 4, after the records): u32 count, then count u32 CRC32 values
 *   (IEEE, one per shot) over the correction output as bytes: u16 correction count, then the correction
 *   edges as u16. */
#if defined(MICROBLOSSOM_ONCORE_BENCH) && defined(MICROBLOSSOM_RUST_DECODER_LINKED) && \
    defined(MICROBLOSSOM_RPU_DIRECT)
#define ONCORE_AVAILABLE 1
#define ONCORE_MAGIC UINT32_C(0x4f4e4342)
#define ONCORE_BATCH_SHOTS 1024u
#define ONCORE_SHOT_BYTES (96u * 1024u)
#define ONCORE_RESULT_WORDS 8u
#define ONCORE_STATE_IDLE 0u
#define ONCORE_STATE_RUNNING 1u
#define ONCORE_STATE_DONE 2u
#define ONCORE_STATE_REFUSED 3u
#define ONCORE_NO_BAD_SHOT UINT32_C(0xffffffff)

/* Per-shot result words: PMU cycles of pre (entry to the add-defect stamp), solve (add-defect to the obstacle
 * loop end), readout (matching readout), prematch (offloading pre-match completion), materialize (correction
 * materialization), reset (final primal and dual reset), total (the whole call); then operations, the
 * accelerator operations of the decode (one per 64-bit window read and one per window write, as the Rust
 * decoder counts them). The per-shot status and CRC checks are not stored: a shot that fails either is
 * counted in mismatches or status_failures and its index is in first_bad. */
#define ONCORE_R_PRE 0u
#define ONCORE_R_SOLVE 1u
#define ONCORE_R_READOUT 2u
#define ONCORE_R_PREMATCH 3u
#define ONCORE_R_MATERIALIZE 4u
#define ONCORE_R_RESET 5u
#define ONCORE_R_TOTAL 6u
#define ONCORE_R_OPERATIONS 7u

struct oncore_block {
    uint32_t magic;            /* core: ONCORE_MAGIC once initialised */
    uint32_t go;               /* host: 1 starts a batch; the core clears it when the batch is done */
    uint32_t state;            /* core: 0 idle, 1 running, 2 done, 3 refused */
    uint32_t shots;            /* host: shots in the batch (1..ONCORE_BATCH_SHOTS) */
    uint32_t shot_bytes;       /* host: bytes of shot records, after the u32 count */
    uint32_t expected_offset;  /* host: byte offset of the expected CRC table in oncore_shots */
    uint32_t mismatches;       /* core: shots whose correction CRC differs from the expected one */
    uint32_t status_failures;  /* core: shots whose decode status is not OK */
    uint32_t first_bad;        /* core: first shot index that failed either check */
    uint32_t probe;            /* host: a value written before the batch */
    uint32_t probe_back;       /* core: copy of probe, written by the core (OCM write check) */
    uint32_t pmu_start;        /* core: PMU cycle counter at the start of the batch */
    uint32_t pmu_end;          /* core: PMU cycle counter at the end of the batch */
    uint32_t log_enable;       /* host: 1 keeps the first mismatches of a batch in oncore_log */
    uint32_t log_count;        /* core: entries of oncore_log written by the batch */
    uint32_t lever;            /* host (batch): a lever id, 0 is the production decode (oncore_lever_features) */
    uint32_t results[ONCORE_BATCH_SHOTS][ONCORE_RESULT_WORDS];
};

/* The bench region is OCM after the correction table, from the first 4 KiB boundary past
 * __correction_table_end (linker.ld). It is not an ELF section: the R5 image contract allows only the
 * read-only table among allocated sections outside TCM. oncore_run refuses to run if the region does
 * not fit below the OCM end. */
#define ONCORE_SHOT_OFFSET UINT32_C(0xc000)
/* Mismatch log: the first ONCORE_LOG_ENTRIES mismatched shots of a batch (when log_enable is set): the shot
 * index, the observed CRC, edge count, status, operations, and the first ONCORE_LOG_EDGES correction edges. */
#define ONCORE_LOG_ENTRIES 64u
#define ONCORE_LOG_EDGES 32u
#define ONCORE_LOG_OFFSET UINT32_C(0x8100)
struct oncore_log_entry {
    uint32_t shot;
    uint32_t crc;
    uint32_t edge_count;
    uint32_t status;
    uint32_t operations;
    uint16_t edges[ONCORE_LOG_EDGES];
};
extern char __correction_table_end[];
static inline uintptr_t oncore_base_address(void) {
    return ((uintptr_t)__correction_table_end + UINT32_C(0xfff)) & ~(uintptr_t)UINT32_C(0xfff);
}
#define oncore_bench (*(volatile struct oncore_block *)oncore_base_address())
#define oncore_shots ((uint8_t *)(oncore_base_address() + ONCORE_SHOT_OFFSET))
#define oncore_log ((volatile struct oncore_log_entry *)(oncore_base_address() + ONCORE_LOG_OFFSET))
/* The probe's mode and variant words, after the results (bench + 0x8040): the batch path does not use them. */
#define ONCORE_EXT_OFFSET UINT32_C(0x8040)
struct oncore_ext_block {
    uint32_t mode;             /* host: ONCORE_MODE_BATCH decodes the batch; ONCORE_MODE_PROBE runs the access probe */
    uint32_t variant;          /* host (probe): window attribute variant, ONCORE_PROBE_VARIANT_* */
    uint32_t reserved[6];
};
#define oncore_ext (*(volatile struct oncore_ext_block *)(oncore_base_address() + ONCORE_EXT_OFFSET))

extern uint32_t MICROBLOSSOM_BENCH_STAMPS[6];
extern uint32_t MICROBLOSSOM_BENCH_LEVER;

#define ONCORE_MODE_BATCH 0u
#define ONCORE_MODE_PROBE 1u
#define ONCORE_LEVER_PRODUCTION 0u
/* Lever ids, written by the host. Each id is a set of feature bits (oncore_lever_features): 1 skip the unused low
 * readout word (the high word first), 2 keep the accumulated growth (no clear store per readout), 4 defer the speed
 * writes of a match past its link writes, 8 skip the final readout when no node grows. Ids 1..4 are the single
 * features; 5, 6, 7 combine them (5 = 1 + 8, 6 = 2 + 8, 7 = 4 + 8). */
#define ONCORE_LEVER_MAX 8u
/* Lever 3 (feature 4, defer the match's speed writes) is compiled out of an image that does not fit ATCM with it. */
#ifdef MICROBLOSSOM_ONCORE_NO_DEFER
#define ONCORE_DEFER_BUILT 0u
#else
#define ONCORE_DEFER_BUILT 1u
#endif
/* Lever 4 (feature 8, skip the final readout) is compiled out of an image that does not fit ATCM with it. */
#ifdef MICROBLOSSOM_ONCORE_NO_SKIP_FINAL
#define ONCORE_SKIP_FINAL_BUILT 0u
#else
#define ONCORE_SKIP_FINAL_BUILT 1u
#endif
static const uint32_t oncore_lever_features[ONCORE_LEVER_MAX + 1u] = {0u, 1u, 2u, 4u, 8u, 9u, 10u, 12u, 16u};
#ifndef MICROBLOSSOM_ONCORE_DEFAULT_LEVER
#define MICROBLOSSOM_ONCORE_DEFAULT_LEVER ONCORE_LEVER_PRODUCTION
#endif

static uint32_t oncore_crc32_update(uint32_t crc, const uint8_t *bytes, size_t length) {
    size_t i;
    uint32_t bit;
    for (i = 0u; i < length; ++i) {
        crc ^= bytes[i];
        for (bit = 0u; bit < 8u; ++bit) {
            crc = (crc >> 1u) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static void oncore_refuse(void) {
    oncore_bench.state = ONCORE_STATE_REFUSED;
    oncore_bench.go = 0u;
}

#if defined(MICROBLOSSOM_OCM_SHOT_CACHED)
/* The shot area is host-written OCM that the core only reads, and it is mapped cacheable (the enable is
 * correction_table_cache_enable). The host writes a batch through the debugger while the core's cache may hold
 * lines of an earlier batch, so the area is cleaned and invalidated (by MVA, every 32-byte line) at each batch
 * handshake, after go and before the batch's checks and its PMU start. */
static void oncore_shot_clean_invalidate(void) {
    uintptr_t line;
    for (line = (uintptr_t)oncore_shots; line < (uintptr_t)oncore_shots + ONCORE_SHOT_BYTES; line += 32u) {
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" ::"r"(line) : "memory"); /* DCCIMVAC */
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

static void oncore_run(void) {
    const uint32_t shots = oncore_bench.shots;
    const uint32_t shot_bytes = oncore_bench.shot_bytes;
    const uint32_t expected_offset = oncore_bench.expected_offset;
    uint32_t mismatches = 0u;
    uint32_t status_failures = 0u;
    uint32_t first_bad = ONCORE_NO_BAD_SHOT;
    uint32_t i;
    size_t offset = 0u;

    oncore_bench.state = ONCORE_STATE_RUNNING;
    oncore_bench.probe_back = oncore_bench.probe;
#if defined(MICROBLOSSOM_OCM_SHOT_CACHED)
    oncore_shot_clean_invalidate();
#endif
    if (oncore_base_address() > UINT32_C(0xffffffff) - (ONCORE_SHOT_OFFSET + ONCORE_SHOT_BYTES) ||
        shots == 0u || shots > ONCORE_BATCH_SHOTS || shot_bytes > ONCORE_SHOT_BYTES - 4u ||
        oncore_bench.lever > ONCORE_LEVER_MAX ||
        (ONCORE_DEFER_BUILT == 0u && (oncore_lever_features[oncore_bench.lever] & 4u) != 0u) ||
        (ONCORE_SKIP_FINAL_BUILT == 0u && (oncore_lever_features[oncore_bench.lever] & (8u | 16u)) != 0u) ||
        (shot_bytes & 3u) != 0u || load32(oncore_shots) != shots ||
        (expected_offset & 3u) != 0u || expected_offset < 4u + shot_bytes ||
        expected_offset > ONCORE_SHOT_BYTES ||
        ONCORE_SHOT_BYTES - expected_offset < 4u + 4u * shots ||
        load32(oncore_shots + expected_offset) != shots) {
        oncore_refuse();
        return;
    }

    MICROBLOSSOM_BENCH_LEVER = oncore_lever_features[oncore_bench.lever];
    oncore_bench.log_count = 0u;
    oncore_bench.pmu_start = service_cycles();
    for (i = 0u; i < shots; ++i) {
        const uint8_t *shot = oncore_shots + 4u + offset;
        const uint32_t count = load16(shot);
        uint16_t edge_count = 0u;
        uint16_t operations = 0u;
        uint16_t status;
        uint32_t expected;
        uint32_t crc;
        uint32_t start;
        uint32_t end;
        volatile uint32_t *row = oncore_bench.results[i];
        const uint32_t *stamps = MICROBLOSSOM_BENCH_STAMPS;
        uint32_t k;

        if (count > MICROBLOSSOM_MAX_DEFECTS || offset + 2u + 2u * count > shot_bytes) {
            oncore_refuse();
            return;
        }
        for (k = 0u; k < 6u; ++k) {
            MICROBLOSSOM_BENCH_STAMPS[k] = 0u;
        }
        start = service_cycles();
        status = microblossom_rust_service_decode_window(
            RPU_ACCELERATOR_BASE, shot + 2u, (uint16_t)count, correction_edges,
            MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count, &operations);
        end = service_cycles();

        /* Outside the timed span from here on. */
        expected = load32(oncore_shots + expected_offset + 4u + 4u * i);
        if (edge_count > MICROBLOSSOM_MAX_CORRECTION_EDGES) {
            edge_count = 0u;
        }
        crc = oncore_crc32_update(UINT32_C(0xffffffff), (const uint8_t *)&edge_count, 2u);
        crc = oncore_crc32_update(crc, (const uint8_t *)correction_edges, 2u * (size_t)edge_count);
        crc = ~crc;
        if (status != MICROBLOSSOM_DECODE_OK) {
            ++status_failures;
            if (first_bad == ONCORE_NO_BAD_SHOT) {
                first_bad = i;
            }
        }
        if (crc != expected || status != MICROBLOSSOM_DECODE_OK) {
            ++mismatches;
            if (first_bad == ONCORE_NO_BAD_SHOT) {
                first_bad = i;
            }
            if (oncore_bench.log_enable != 0u && oncore_bench.log_count < ONCORE_LOG_ENTRIES) {
                volatile struct oncore_log_entry *entry = &oncore_log[oncore_bench.log_count];
                uint32_t j;
                entry->shot = i;
                entry->crc = crc;
                entry->edge_count = edge_count;
                entry->status = status;
                entry->operations = operations;
                for (j = 0u; j < ONCORE_LOG_EDGES && j < (uint32_t)edge_count; ++j) {
                    entry->edges[j] = correction_edges[j];
                }
                ++oncore_bench.log_count;
            }
        }
        for (k = 0u; k < (uint32_t)edge_count; ++k) {
            correction_edges[k] = 0u;
        }
        row[ONCORE_R_PRE] = stamps[0] - start;
        row[ONCORE_R_SOLVE] = stamps[1] - stamps[0];
        row[ONCORE_R_READOUT] = stamps[2] - stamps[1];
        row[ONCORE_R_PREMATCH] = stamps[3] - stamps[2];
        row[ONCORE_R_MATERIALIZE] = stamps[4] - stamps[3];
        row[ONCORE_R_RESET] = stamps[5] - stamps[4];
        row[ONCORE_R_TOTAL] = end - start;
        row[ONCORE_R_OPERATIONS] = operations;
        offset += (2u + 2u * (size_t)count + 3u) & ~(size_t)3u;
    }
    oncore_bench.pmu_end = service_cycles();
    oncore_bench.mismatches = mismatches;
    oncore_bench.status_failures = status_failures;
    oncore_bench.first_bad = first_bad;
    oncore_bench.state = ONCORE_STATE_DONE;
    oncore_bench.go = 0u;
}

#if !defined(MICROBLOSSOM_ONCORE_NO_PROBE)
/* ---- Access probe (ONCORE_MODE_PROBE) ----
 * Times the accelerator accesses of the direct window with the PMU: ONCORE_PROBE_REPS repetitions of
 * ONCORE_PROBE_PER_REP iterations per case, in oncore_probe (after the results). Every access is one the decoder
 * already makes in this state, at the same window offset: loads of the information words (0x000, 0x008, the
 * decoder's verify) and 16- or 32-bit stores of zero to the clear-growth register (0x018, which the decoder
 * writes after every plain readout). The clear changes nothing while the accumulated growth is zero, and the
 * decoder leaves it zero after each readout, so the probe runs on a state the decoder itself produces. The
 * probe never reads a readout word (0x028, 0x030: a read starts a find), never writes the instruction (0x010)
 * or the maximum growth (0x020), and never stores 64 bits (0x01c is not a register of the bus, so a 64-bit
 * store to 0x018 would also write there). The attribute variants set the MPU region that covers the window
 * (ONCORE_PROBE_REGION, 8 KiB at RPU_DIRECT_BASE) for the run only; SCTLR and the region are restored after. */
#define ONCORE_PROBE_MAGIC UINT32_C(0x50524f42)
#define ONCORE_PROBE_OFFSET UINT32_C(0x9600)
#define ONCORE_PROBE_CASES 16u
#define ONCORE_PROBE_REPS 8u
#define ONCORE_PROBE_PER_REP 32u
#define ONCORE_PROBE_REGION 11u
#define ONCORE_PROBE_VARIANTS 4u
#define ONCORE_PROBE_VERSION UINT32_C(0x240123c0)

struct oncore_probe_case {
    uint32_t total;    /* core: PMU cycles of all repetitions */
    uint32_t best;     /* core: PMU cycles of the fastest repetition */
    uint32_t ops;      /* core: window accesses per iteration (0 for the empty baseline) */
    uint32_t reserved;
};

struct oncore_probe_block {
    uint32_t magic;          /* core: ONCORE_PROBE_MAGIC once the probe ran */
    uint32_t status;         /* core: 0 ok, 1 refused (variant or MPU regions), 2 version check failed */
    uint32_t variant;        /* core: the variant run (0 default map, 1 Strongly-ordered, 2 Shareable Device, 3 Normal NC) */
    uint32_t reps;           /* core: ONCORE_PROBE_REPS */
    uint32_t per_rep;        /* core: ONCORE_PROBE_PER_REP */
    uint32_t sctlr_before;   /* core: SCTLR before the run */
    uint32_t sctlr_after;    /* core: SCTLR after the run (equal to sctlr_before) */
    uint32_t mpu_regions;    /* core: MPUIR data regions */
    struct oncore_probe_case cases[ONCORE_PROBE_CASES];
};

#define oncore_probe (*(volatile struct oncore_probe_block *)(oncore_base_address() + ONCORE_PROBE_OFFSET))

/* Cases (index: window accesses per iteration):
 *  0 empty loop (baseline, 0)        1 LDR 0x000 (1)           2 LDR 0x008 (1)          3 LDRD 0x000 (1)
 *  4 LDRD 0x008 (1)                  5 STRH 0 0x018 (1)        6 STR 0 0x018 (1)        7 LDR 0x000 + LDR 0x008 (2)
 *  8 LDRD 0x000 + LDRD 0x008 (2)     9 STR + STR 0x018 (2)     10 STR 0x018, LDR 0x000 (2, store then read)
 * 11 LDR 0x000, STR 0x018 (2, read then store)   12 STR 0x018, DSB (1, the barrier after a store)
 * 13 STR 0x018, DSB, LDR 0x000 (2)  14 four STR 0x018 (4)  15 four LDR 0x000 (4) */
static const uint8_t oncore_probe_ops[ONCORE_PROBE_CASES] = {
    0u, 1u, 1u, 1u, 1u, 1u, 1u, 2u, 2u, 2u, 2u, 2u, 1u, 2u, 4u, 4u};

static inline __attribute__((always_inline)) uint32_t probe_ldr32(uintptr_t address) {
    uint32_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static inline __attribute__((always_inline)) uint64_t probe_ldrd(uintptr_t address) {
    uint64_t value;
    __asm__ volatile("ldrd %Q0, %R0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static inline __attribute__((always_inline)) void probe_str32(uintptr_t address, uint32_t value) {
    __asm__ volatile("str %0, [%1]" : : "r"(value), "r"(address) : "memory");
}

static inline __attribute__((always_inline)) void probe_strh(uintptr_t address, uint32_t value) {
    __asm__ volatile("strh %0, [%1]" : : "r"(value), "r"(address) : "memory");
}

static inline __attribute__((always_inline)) void probe_dsb(void) {
    __asm__ volatile("dsb" : : : "memory");
}

static uint32_t oncore_probe_rep(uint32_t kase) {
    const uintptr_t info0 = RPU_ACCELERATOR_BASE + UINT32_C(0x000);
    const uintptr_t info1 = RPU_ACCELERATOR_BASE + UINT32_C(0x008);
    const uintptr_t clear = RPU_ACCELERATOR_BASE + UINT32_C(0x018);
    uint32_t i;
    uint32_t start;
    uint32_t end;

    start = service_cycles();
    switch (kase) {
    case 0u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            __asm__ volatile("" : : : "memory");
        }
        break;
    case 1u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldr32(info0);
        }
        break;
    case 2u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldr32(info1);
        }
        break;
    case 3u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldrd(info0);
        }
        break;
    case 4u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldrd(info1);
        }
        break;
    case 5u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_strh(clear, 0u);
        }
        break;
    case 6u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
        }
        break;
    case 7u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldr32(info0);
            (void)probe_ldr32(info1);
        }
        break;
    case 8u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldrd(info0);
            (void)probe_ldrd(info1);
        }
        break;
    case 9u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
            probe_str32(clear, 0u);
        }
        break;
    case 10u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
            (void)probe_ldr32(info0);
        }
        break;
    case 11u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldr32(info0);
            probe_str32(clear, 0u);
        }
        break;
    case 12u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
            probe_dsb();
        }
        break;
    case 13u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
            probe_dsb();
            (void)probe_ldr32(info0);
        }
        break;
    case 14u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            probe_str32(clear, 0u);
            probe_str32(clear, 0u);
            probe_str32(clear, 0u);
            probe_str32(clear, 0u);
        }
        break;
    case 15u:
        for (i = 0u; i < ONCORE_PROBE_PER_REP; ++i) {
            (void)probe_ldr32(info0);
            (void)probe_ldr32(info0);
            (void)probe_ldr32(info0);
            (void)probe_ldr32(info0);
        }
        break;
    default:
        break;
    }
    end = service_cycles();
    return end - start;
}

static uint32_t probe_read_sctlr(void) {
    uint32_t value;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(value));
    return value;
}

static void probe_write_sctlr(uint32_t value) {
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0" : : "r"(value) : "memory");
    __asm__ volatile("dsb" : : : "memory");
    __asm__ volatile("isb" : : : "memory");
}

/* One MPU data region (ARMv7-R PMSA): base (DRBAR), size and enable (DRSR), attributes (DRACR). */
static void probe_mpu_region(uint32_t base, uint32_t size_enable, uint32_t attributes) {
    __asm__ volatile("mcr p15, 0, %0, c6, c2, 0" : : "r"(ONCORE_PROBE_REGION) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c6, c1, 0" : : "r"(base) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c6, c1, 2" : : "r"(size_enable) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c6, c1, 4" : : "r"(attributes) : "memory");
    __asm__ volatile("dsb" : : : "memory");
    __asm__ volatile("isb" : : : "memory");
}

/* DRACR for the variant: AP 011 (full access), XN 0; TEX, C, B, S as named. */
static uint32_t oncore_probe_attributes(uint32_t variant) {
    switch (variant) {
    case 1u:
        return UINT32_C(0x300); /* Strongly-ordered: TEX 000, C 0, B 0 */
    case 2u:
        return UINT32_C(0x305); /* Shareable Device: TEX 000, C 0, B 1, S 1 */
    case 3u:
        return UINT32_C(0x30c); /* Normal non-cacheable, shareable: TEX 001, C 0, B 0, S 1 */
    default:
        return 0u;
    }
}

static void oncore_probe_run(void) {
    const uint32_t variant = oncore_ext.variant;
    const uint32_t sctlr_before = probe_read_sctlr();
    uint32_t mpu_regions = 0u;
    uint32_t status = 0u;
    uint32_t kase;
    uint32_t rep;

    oncore_bench.state = ONCORE_STATE_RUNNING;
    /* The host waits for this echo before it reads the probe block or restores mode: the state word alone
     * still reads DONE from the previous run until the core has taken go. */
    oncore_bench.probe_back = oncore_bench.probe;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 4" : "=r"(mpu_regions));
    mpu_regions = (mpu_regions >> 8) & 0xffu;
    oncore_probe.magic = ONCORE_PROBE_MAGIC;
    oncore_probe.status = 0u;
    oncore_probe.variant = variant;
    oncore_probe.reps = ONCORE_PROBE_REPS;
    oncore_probe.per_rep = ONCORE_PROBE_PER_REP;
    oncore_probe.sctlr_before = sctlr_before;
    oncore_probe.sctlr_after = sctlr_before;
    oncore_probe.mpu_regions = mpu_regions;
    for (kase = 0u; kase < ONCORE_PROBE_CASES; ++kase) {
        oncore_probe.cases[kase].total = 0u;
        oncore_probe.cases[kase].best = UINT32_C(0xffffffff);
        oncore_probe.cases[kase].ops = oncore_probe_ops[kase];
        oncore_probe.cases[kase].reserved = 0u;
    }
    if (variant >= ONCORE_PROBE_VARIANTS || (variant != 0u && mpu_regions <= ONCORE_PROBE_REGION)) {
        oncore_probe.status = 1u;
        oncore_ext.mode = ONCORE_MODE_BATCH;
        oncore_refuse();
        return;
    }

    if (variant != 0u) {
        /* 8 KiB region at RPU_DIRECT_BASE (size field 12, enable), background map for privileged accesses. */
        probe_mpu_region((uint32_t)RPU_DIRECT_BASE, UINT32_C(0x19), oncore_probe_attributes(variant));
        probe_write_sctlr(sctlr_before | (UINT32_C(1) << 17) | UINT32_C(1));
    }
    if (probe_ldr32(RPU_ACCELERATOR_BASE + UINT32_C(0x000)) != ONCORE_PROBE_VERSION) {
        status = 2u;
    }
    for (kase = 0u; status == 0u && kase < ONCORE_PROBE_CASES; ++kase) {
        for (rep = 0u; rep < ONCORE_PROBE_REPS; ++rep) {
            const uint32_t cycles = oncore_probe_rep(kase);
            oncore_probe.cases[kase].total += cycles;
            if (cycles < oncore_probe.cases[kase].best) {
                oncore_probe.cases[kase].best = cycles;
            }
        }
    }
    if (variant != 0u) {
        probe_mpu_region((uint32_t)RPU_DIRECT_BASE, 0u, 0u);
        probe_write_sctlr(sctlr_before);
    }
    oncore_probe.sctlr_after = probe_read_sctlr();
    oncore_probe.status = status;
    /* Back to the batch path: a later go without a mode write decodes, and the service loop resumes. */
    oncore_ext.mode = ONCORE_MODE_BATCH;
    oncore_bench.state = ONCORE_STATE_DONE;
    oncore_bench.go = 0u;
}
#endif /* !MICROBLOSSOM_ONCORE_NO_PROBE */
#endif

enum microblossom_service_step_result microblossom_service_step(
    struct microblossom_service_runtime *runtime,
    const struct cyt_provider_firmware_identity *firmware) {
    enum cyt_provider_result result;
    struct cyt_provider_status status;
    bool binding_current = false;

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

    result = service_read_bound_status(runtime->provider, runtime->binding_generation,
                                       runtime->identity.endpoint_generation, &status,
                                       &binding_current);
    if (result != CYT_PROVIDER_OK) {
        record_status(3u, (uint32_t)result, 0u,
                      runtime->binding_generation);
        service_provider_failure(runtime, result);
        return MICROBLOSSOM_SERVICE_JOB_FAILED;
    }
    if (!binding_current) {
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

#if defined(ONCORE_AVAILABLE)
    if (oncore_bench.magic != ONCORE_MAGIC) {
        oncore_bench.go = 0u;
        oncore_bench.state = ONCORE_STATE_IDLE;
        oncore_bench.lever = MICROBLOSSOM_ONCORE_DEFAULT_LEVER;
        oncore_ext.mode = ONCORE_MODE_BATCH;
        oncore_bench.magic = ONCORE_MAGIC;
    }
    if (oncore_bench.go == 1u) {
        if (oncore_ext.mode == ONCORE_MODE_PROBE) {
#if defined(MICROBLOSSOM_ONCORE_NO_PROBE)
            oncore_refuse();
#else
            oncore_probe_run();
#endif
        } else if (oncore_ext.mode == ONCORE_MODE_BATCH) {
            oncore_run();
        } else {
            oncore_refuse();
        }
        return MICROBLOSSOM_SERVICE_WAITING;
    }
#endif

    {
        struct cyt_provider_wait wait = {.polls_left = 0u};
        size_t request_length = 0u;
        size_t request_extent = 0u;
        size_t response_length;
        uint16_t edge_count = 0u;
        uint16_t operations = 0u;
        uint16_t decode_status;
        uint32_t marks[SERVICE_TIMING_PHASES + 1u];
        uint32_t request_summary = 0u;
        bool have_summary;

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
        /* The provider's nonzero-beat summary of the packet just received into
         * response_packet, if it gives one, stands in for reading its zero beats. */
        have_summary = cyt_provider_rx_nonzero_beats(runtime->provider, &request_summary);
        decode_status = decode_request(
            runtime->provider, response_packet, request_length, correction_edges,
            MICROBLOSSOM_MAX_CORRECTION_EDGES, &edge_count, &operations, true,
            &request_extent, have_summary ? &request_summary : (const uint32_t *)0);
        marks[4] = service_cycles();
        response_length = build_response_in_place(
            response_packet, sizeof(response_packet), request_length, request_extent,
            decode_status, correction_edges, edge_count, operations);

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

        result = service_read_bound_status(runtime->provider, runtime->binding_generation,
                                           runtime->identity.endpoint_generation, &status,
                                           &binding_current);
        if (result != CYT_PROVIDER_OK) {
            record_status(3u, (uint32_t)result, 7u,
                          runtime->binding_generation);
            service_provider_failure(runtime, result);
            return MICROBLOSSOM_SERVICE_JOB_FAILED;
        }
        if (!binding_current) {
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
        {
            const uint16_t sent_edges = decode_status == MICROBLOSSOM_DECODE_OK ? edge_count : 0u;
            sent_response_bytes = QSHELL_HEADER_BYTES + RESPONSE_PREFIX_BYTES + 2u * (size_t)sent_edges;
            sent_correction_entries = sent_edges;
            sent_clear_pending = true;
        }
        return MICROBLOSSOM_SERVICE_RESPONSE_SENT;
    }
}

#if defined(MICROBLOSSOM_OCM_TABLE_CACHED)
/* The correction table (read-only, OCM) is read uncached at reset: the reset path leaves the MPU and the caches
 * off. This maps the table cacheable, and nothing else: [0xFFFC0000, 0xFFFD5000) is the table and the 4 KiB pad
 * up to the on-core bench base (correction end rounded up to 4 KiB, linker.ld), covered by three MPU regions
 * (64 KiB, 16 KiB, 4 KiB). Every other address keeps its default-map attributes through the background region
 * (SCTLR.BR), which gives privileged accesses the map the core uses with the MPU off. The regions are read-only
 * (AP 110) and execute-never: the R5 writes the table nowhere. */
extern char __correction_table_start[];
extern char __correction_table_end[];

static void r5_dcache_invalidate_all(void) {
    /* Cortex-R5 level 1 data cache: 32 KiB, four ways, 32-byte lines, so set and way are
     * (i >> 2) and (i & 3) for i in 0..1023, and the DCISW operand is way << 30 | set << 5. */
    uint32_t index;
    for (index = 0u; index < 1024u; ++index) {
        __asm__ volatile("mcr p15, 0, %0, c7, c6, 2" ::"r"(((index & 3u) << 30) | ((index >> 2) << 5)));
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void correction_table_cache_enable(void) {
    uint32_t sctlr;
    uint32_t base = UINT32_C(0xfffc0000);
    uint32_t index;

    /* Three regions tile [0xfffc0000, 0xfffd5000): 64 KiB, 16 KiB and 4 KiB. Region i has DRSR size field
     * 15 - 2i (2^(field + 1) bytes) and starts where region i - 1 ends. DRACR 0x160b: XN, AP 110 (read-only),
     * TEX 001, C, B (Normal write-back). */
    if ((uint32_t)(uintptr_t)__correction_table_start != UINT32_C(0xfffc0000) ||
        (uint32_t)(uintptr_t)__correction_table_end > UINT32_C(0xfffd5000)) {
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (index = 0u; index < 3u; ++index) {
        const uint32_t size_field = 15u - 2u * index;
        __asm__ volatile("mcr p15, 0, %0, c6, c2, 0" ::"r"(index));                                  /* RGNR */
        __asm__ volatile("mcr p15, 0, %0, c6, c1, 0" ::"r"(base));                                   /* DRBAR */
        __asm__ volatile("mcr p15, 0, %0, c6, c1, 2" ::"r"((size_field << 1) | 1u));                 /* DRSR */
        __asm__ volatile("mcr p15, 0, %0, c6, c1, 4" ::"r"(UINT32_C(0x160b)));                       /* DRACR */
        base += UINT32_C(1) << (size_field + 1u);
    }
#if defined(MICROBLOSSOM_OCM_SHOT_CACHED)
    /* The shot area [oncore_base + ONCORE_SHOT_OFFSET, + ONCORE_SHOT_BYTES) is [0xFFFE1000, 0xFFFF9000) with the
     * bench base at 0xFFFD5000. Six regions, each aligned to its size: 4 KiB, 8 KiB, 16 KiB, 32 KiB, 32 KiB and
     * 4 KiB, numbered from 3. The host writes batches here through the debugger, and those writes go through the
     * core's MPU (a write to a read-only region faults with DFSR 0x80d), so the regions are read-write (AP 011,
     * DRACR 0x130b: XN, Normal write-back write-allocate). The layout is checked first, and the regions are
     * programmed only when the MPU has the nine regions they need. */
    {
        static const uint32_t shot_bases[6] = {
            UINT32_C(0xfffe1000), UINT32_C(0xfffe2000), UINT32_C(0xfffe4000),
            UINT32_C(0xfffe8000), UINT32_C(0xffff0000), UINT32_C(0xffff8000)};
        static const uint32_t shot_size_fields[6] = {11u, 12u, 13u, 14u, 14u, 11u};
        const uint32_t bench_base = (((uint32_t)(uintptr_t)__correction_table_end) + UINT32_C(0xfff)) &
                                    ~UINT32_C(0xfff);
        uint32_t mpu_regions = 0u;
        __asm__ volatile("mrc p15, 0, %0, c0, c0, 4" : "=r"(mpu_regions));
        mpu_regions = (mpu_regions >> 8) & 0xffu;
        if (bench_base + ONCORE_SHOT_OFFSET == UINT32_C(0xfffe1000) && ONCORE_SHOT_BYTES == UINT32_C(0x18000) &&
            mpu_regions >= 9u) {
            for (index = 0u; index < 6u; ++index) {
                __asm__ volatile("mcr p15, 0, %0, c6, c2, 0" ::"r"(3u + index));                  /* RGNR */
                __asm__ volatile("mcr p15, 0, %0, c6, c1, 0" ::"r"(shot_bases[index]));           /* DRBAR */
                __asm__ volatile("mcr p15, 0, %0, c6, c1, 2" ::"r"((shot_size_fields[index] << 1) | 1u)); /* DRSR */
                __asm__ volatile("mcr p15, 0, %0, c6, c1, 4" ::"r"(UINT32_C(0x130b)));              /* DRACR */
            }
        }
    }
#endif
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb sy" ::: "memory");
    /* The D-cache is invalidated before it is enabled (no line is valid, whatever the image before left). */
    r5_dcache_invalidate_all();
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    sctlr |= UINT32_C(0x00020001); /* BR (background region) and M (MPU) */
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0" ::"r"(sctlr));
    __asm__ volatile("isb sy" ::: "memory");
    sctlr |= UINT32_C(0x00000004); /* C (D-cache) */
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0" ::"r"(sctlr));
    __asm__ volatile("isb sy" ::: "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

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
#if defined(MICROBLOSSOM_OCM_TABLE_CACHED)
    correction_table_cache_enable();
#endif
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
