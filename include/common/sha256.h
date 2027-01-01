/*
 * sha256 — a small SHA-256 for hashing firmware images into a run's evidence
 * (result.json / scenario.replay.yaml name what ran by content, not by path).
 */
#ifndef CSIM_SHA256_H
#define CSIM_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;          /* bytes hashed so far */
    uint8_t  buf[64];
    size_t   buf_len;
} sha256_t;

void sha256_init(sha256_t *s);
void sha256_update(sha256_t *s, const void *data, size_t len);
void sha256_final(sha256_t *s, uint8_t out[32]);

/* Hash a file into 64 lowercase hex digits + NUL.  Returns 0 on success,
 * -1 if the file cannot be read (hex is then the empty string). */
int sha256_file_hex(const char *path, char hex[65]);

#endif /* CSIM_SHA256_H */
