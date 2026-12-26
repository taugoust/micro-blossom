/* Hosted reference for the on-core expected outputs: decodes every shot of a default-format set
 * (shots.bin: u32 count, then u16 n and n x u16 defects per shot, padded to 4 bytes) through the hosted
 * software accelerator of the Rust service-model library, exactly as the service model does
 * (microblossom_rust_service_decode with the software accelerator callbacks). Output (binary, to stdout):
 * per shot, u16 status, u16 correction count, then the count correction edges as u16 (little-endian).
 *
 *   cc -std=c11 -O2 -I<rust include> oncore_model.c <libmicroblossom_r5_service.a> -lpthread -ldl -lm
 *   ./a.out shots.bin > model.bin
 *
 * The library is the service-model build of the same Rust decoder the firmware links (plain or offloading,
 * per the library used).
 *
 * One software accelerator serves all shots: the decoder verifies and resets it at every decode through the
 * callbacks, so no decode sees the previous one (the correction does not depend on the history). A fresh
 * accelerator per shot (as the trace tool creates one per case) gives the same output; pass --fresh to check:
 * the cross-check of the expected outputs compares the two modes on the first 2,048 shots. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "microblossom_rust_service.h"

void *microblossom_rust_software_accelerator_create(void);
uint16_t microblossom_rust_software_accelerator_read64(void *, uint16_t, uint64_t *);
uint16_t microblossom_rust_software_accelerator_write64(void *, uint16_t, uint64_t, uint8_t);

static uint16_t rd(void *c, uint16_t off, uint64_t *v) {
    return microblossom_rust_software_accelerator_read64(c, off, v);
}
static uint16_t wr(void *c, uint16_t off, uint64_t v, uint8_t st) {
    return microblossom_rust_software_accelerator_write64(c, off, v, st);
}

void print_char(char c) { (void)c; }

static uint16_t edges[65536];

int main(int argc, char **argv) {
    int fresh = argc == 3 && strcmp(argv[2], "--fresh") == 0;
    if (argc < 2 || (argc == 3 && !fresh) || argc > 3) {
        fprintf(stderr, "usage: %s shots.bin [--fresh] > model.bin\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror("shots.bin");
        return 1;
    }
    uint8_t head[4];
    if (fread(head, 1, 4, f) != 4) return 1;
    uint32_t shots = (uint32_t)head[0] | ((uint32_t)head[1] << 8) | ((uint32_t)head[2] << 16) |
                     ((uint32_t)head[3] << 24);
    uint16_t capacity = microblossom_rust_service_contract.max_correction_edges;
    void *shared = fresh ? NULL : microblossom_rust_software_accelerator_create();
    if (capacity > 65535) capacity = 65535;
    for (uint32_t s = 0; s < shots; ++s) {
        uint8_t nb[2];
        if (fread(nb, 1, 2, f) != 2) return 1;
        uint16_t n = (uint16_t)(nb[0] | (nb[1] << 8));
        uint8_t defects[2 * 4096];
        if (n > 4096 || fread(defects, 1, 2u * n, f) != 2u * n) return 1;
        uint32_t used = 2 + 2u * n;
        uint32_t pad = (4 - (used & 3)) & 3;
        if (pad && fseek(f, pad, SEEK_CUR) != 0) return 1;
        void *accel = fresh ? microblossom_rust_software_accelerator_create() : shared;
        struct microblossom_rust_mmio mmio = {.context = accel, .read64 = rd, .write64 = wr};
        uint16_t count = 0, ops = 0;
        uint16_t status = microblossom_rust_service_decode(&mmio, defects, n, edges, capacity, &count, &ops);
        uint8_t out[4] = {(uint8_t)status, (uint8_t)(status >> 8), (uint8_t)count, (uint8_t)(count >> 8)};
        fwrite(out, 1, 4, stdout);
        for (uint16_t i = 0; i < count; ++i) {
            uint8_t e[2] = {(uint8_t)edges[i], (uint8_t)(edges[i] >> 8)};
            fwrite(e, 1, 2, stdout);
        }
    }
    fclose(f);
    return 0;
}
