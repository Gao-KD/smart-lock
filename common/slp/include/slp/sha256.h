/*
 * SHA-256 (FIPS 180-4), small and portable: the lock checks a received OTA
 * image against the OTA_HASH of OTA_BEGIN (docs/ble/lock-protocol.md 18.4).
 */
#ifndef SLP_SHA256_H
#define SLP_SHA256_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SLP_SHA256_LEN 32u

typedef struct {
    uint32_t h[8];
    uint64_t len;     /* bytes hashed so far */
    uint8_t  buf[64];
    uint8_t  fill;
} slp_sha256_t;

void slp_sha256_init(slp_sha256_t *s);
void slp_sha256_update(slp_sha256_t *s, const void *data, size_t n);
void slp_sha256_final(slp_sha256_t *s, uint8_t out[SLP_SHA256_LEN]);

#ifdef __cplusplus
}
#endif

#endif
