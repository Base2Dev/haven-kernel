#ifndef HAVEN_SHA256_H
#define HAVEN_SHA256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HAVEN_SHA256_DIGEST_SIZE 32

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} haven_sha256_ctx_t;

void haven_sha256_init(haven_sha256_ctx_t *ctx);
void haven_sha256_update(haven_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void haven_sha256_final(haven_sha256_ctx_t *ctx, uint8_t hash[HAVEN_SHA256_DIGEST_SIZE]);

/*
 * Computes SHA-256 of up to `max_bytes` from `path`.
 * If `max_bytes == 0`, hashes the entire file.
 * Returns true on success, false on I/O error.
 */
bool haven_sha256_file(const char *path, size_t max_bytes,
                       uint8_t out_hash[HAVEN_SHA256_DIGEST_SIZE]);

#endif /* HAVEN_SHA256_H */
