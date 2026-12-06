#ifndef TGD_CRYPTO_H
#define TGD_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

void tgd_hmac_sha256(const uint8_t *key, size_t keylen, const uint8_t *msg, size_t msglen, uint8_t out[32]);

void tgd_chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter, const uint8_t *in, uint8_t *out, size_t len);
void tgd_poly1305(const uint8_t key[32], const uint8_t *msg, size_t len, uint8_t tag[16]);

void tgd_aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
                   const uint8_t *pt, size_t len, uint8_t *ct, uint8_t tag[16]);
int tgd_aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
                  const uint8_t *ct, size_t len, const uint8_t tag[16], uint8_t *pt);

int tgd_ct_equal(const void *a, const void *b, size_t n);
int tgd_random(void *buf, size_t n);

#endif
