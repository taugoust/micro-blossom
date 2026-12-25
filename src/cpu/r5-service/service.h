#ifndef MICROBLOSSOM_R5_SERVICE_H
#define MICROBLOSSOM_R5_SERVICE_H

#include "microblossom_graph_contract.h"
#include "provider.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Receive configuration (service.c, serve_request): read and check the defect list's
 * unused entries (1), and decode the syndrome while the rest of the record arrives (1). */
#ifndef MICROBLOSSOM_RECEIVE_PADDING_CHECK
#define MICROBLOSSOM_RECEIVE_PADDING_CHECK 1
#endif
#ifndef MICROBLOSSOM_RECEIVE_OVERLAP
#define MICROBLOSSOM_RECEIVE_OVERLAP 1
#endif
/* With the padding check and without the overlap: read the unused entries that the
 * receive did not read by DMA while the response is staged, and check them before the
 * commit (1). Needs a provider with cyt_provider_receive_words_start and
 * cyt_provider_send_stage. */
#ifndef MICROBLOSSOM_RECEIVE_PADDING_DEFER
#define MICROBLOSSOM_RECEIVE_PADDING_DEFER 0
#endif
#if MICROBLOSSOM_RECEIVE_PADDING_DEFER && \
    (!MICROBLOSSOM_RECEIVE_PADDING_CHECK || MICROBLOSSOM_RECEIVE_OVERLAP)
#error "MICROBLOSSOM_RECEIVE_PADDING_DEFER needs the padding check and no overlap"
#endif

enum microblossom_decode_status {
    MICROBLOSSOM_DECODE_OK = 0,
    MICROBLOSSOM_DECODE_MALFORMED_RECORD = 1,
    MICROBLOSSOM_DECODE_INVALID_SYNDROME = 2,
    MICROBLOSSOM_DECODE_ACCELERATOR_FAILURE = 3,
    MICROBLOSSOM_DECODE_ACCELERATOR_INCOMPLETE = 4,
    MICROBLOSSOM_DECODE_UNSUPPORTED_SYNDROME = 5,
};

enum microblossom_service_connection_state {
    MICROBLOSSOM_SERVICE_CLOSED = 0,
    MICROBLOSSOM_SERVICE_OPEN_UNBOUND,
    MICROBLOSSOM_SERVICE_BOUND,
};

enum microblossom_service_step_result {
    MICROBLOSSOM_SERVICE_WAITING = 0,
    MICROBLOSSOM_SERVICE_CONNECTION_CHANGED,
    MICROBLOSSOM_SERVICE_RESPONSE_SENT,
    MICROBLOSSOM_SERVICE_JOB_FAILED,
};

struct microblossom_service_runtime {
    cyt_provider *provider;
    struct cyt_provider_identity identity;
    enum microblossom_service_connection_state connection;
    uint32_t binding_generation;
};

void microblossom_service_runtime_init(
    struct microblossom_service_runtime *runtime);

enum microblossom_service_step_result microblossom_service_step(
    struct microblossom_service_runtime *runtime,
    const struct cyt_provider_firmware_identity *firmware);

bool microblossom_service_provider_compatible(
    const struct cyt_provider_identity *identity);

bool microblossom_service_prepare_response_metadata(
    const struct cyt_provider_packet_metadata *request_metadata,
    struct cyt_provider_packet_metadata *response_metadata);

bool microblossom_service_generation_current(
    const struct cyt_provider_status *status,
    uint32_t binding_generation,
    uint32_t endpoint_generation);

uint16_t microblossom_service_decode(
    cyt_provider *provider,
    const uint8_t *packet,
    size_t length,
    uint16_t *edges,
    size_t edge_capacity,
    uint16_t *edge_count,
    uint16_t *operations);

size_t microblossom_service_make_response(
    const uint8_t *input,
    size_t input_length,
    uint8_t *output,
    size_t output_capacity,
    uint16_t status,
    const uint16_t *edges,
    uint16_t edge_count,
    uint16_t operations);

#endif
