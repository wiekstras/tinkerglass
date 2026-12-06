#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "crypto.h"
#include "tgc.h"

void tgd_hmac_sha256(const uint8_t *key, size_t keylen, const uint8_t *msg, size_t msglen, uint8_t out[32]) {
    uint8_t k[64] = {0}, pad[64], inner[32];
    if (keylen > 64) {
        tgc_sha256 h;
        tgc_sha256_init(&h);
        tgc_sha256_update(&h, key, keylen);
        tgc_sha256_final(&h, k);
    } else if (keylen) {
        memcpy(k, key, keylen);
    }
    tgc_sha256 c;
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    tgc_sha256_init(&c);
    tgc_sha256_update(&c, pad, 64);
    tgc_sha256_update(&c, msg, msglen);
    tgc_sha256_final(&c, inner);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    tgc_sha256_init(&c);
    tgc_sha256_update(&c, pad, 64);
    tgc_sha256_update(&c, inner, 32);
    tgc_sha256_final(&c, out);
    memset(k, 0, sizeof k);
    memset(pad, 0, sizeof pad);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define QR(a, b, c, d) \
    a += b; d ^= a; d = ROL(d, 16); \
    c += d; b ^= c; b = ROL(b, 12); \
    a += b; d ^= a; d = ROL(d, 8); \
    c += d; b ^= c; b = ROL(b, 7)

static void chacha_block(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter, uint8_t out[64]) {
    uint32_t s[16], x[16];
    s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) s[4 + i] = rd32(key + 4 * i);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = rd32(nonce + 4 * i);
    memcpy(x, s, sizeof x);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);
        QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);
        QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) wr32(out + 4 * i, x[i] + s[i]);
}

void tgd_chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter, const uint8_t *in, uint8_t *out, size_t len) {
    uint8_t block[64];
    while (len) {
        chacha_block(key, nonce, counter++, block);
        size_t n = len < 64 ? len : 64;
        for (size_t i = 0; i < n; i++) out[i] = in[i] ^ block[i];
        in += n;
        out += n;
        len -= n;
    }
    memset(block, 0, sizeof block);
}

static void p_add(unsigned int h[17], const unsigned int c[17]) {
    unsigned int u = 0;
    for (int j = 0; j < 17; j++) {
        u += h[j] + c[j];
        h[j] = u & 255;
        u >>= 8;
    }
}

static void p_squeeze(unsigned int h[17]) {
    unsigned int u = 0;
    for (int j = 0; j < 16; j++) {
        u += h[j];
        h[j] = u & 255;
        u >>= 8;
    }
    u += h[16];
    h[16] = u & 3;
    u = 5 * (u >> 2);
    for (int j = 0; j < 16; j++) {
        u += h[j];
        h[j] = u & 255;
        u >>= 8;
    }
    u += h[16];
    h[16] = u;
}

static void p_freeze(unsigned int h[17]) {
    static const unsigned int minusp[17] = {5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 252};
    unsigned int orig[17];
    memcpy(orig, h, sizeof orig);
    p_add(h, minusp);
    unsigned int negative = (unsigned int)-(int)(h[16] >> 7);
    for (int j = 0; j < 17; j++) h[j] ^= negative & (orig[j] ^ h[j]);
}

static void p_mulmod(unsigned int h[17], const unsigned int r[17]) {
    unsigned int hr[17];
    for (int i = 0; i < 17; i++) {
        unsigned int u = 0;
        for (int j = 0; j <= i; j++) u += h[j] * r[i - j];
        for (int j = i + 1; j < 17; j++) u += 320 * h[j] * r[i + 17 - j];
        hr[i] = u;
    }
    memcpy(h, hr, sizeof hr);
    p_squeeze(h);
}

typedef struct { unsigned int r[17], h[17]; } poly;

static void poly_init(poly *p, const uint8_t key[32]) {
    memset(p, 0, sizeof *p);
    for (int j = 0; j < 16; j++) p->r[j] = key[j];
    p->r[3] &= 15; p->r[4] &= 252; p->r[7] &= 15; p->r[8] &= 252; p->r[11] &= 15; p->r[12] &= 252; p->r[15] &= 15;
}

static void poly_block(poly *p, const uint8_t *m, size_t n) {
    unsigned int c[17] = {0};
    for (size_t j = 0; j < n; j++) c[j] = m[j];
    c[n] = 1;
    p_add(p->h, c);
    p_mulmod(p->h, p->r);
}

static void poly_data(poly *p, const uint8_t *m, size_t len, int pad) {
    while (len >= 16) {
        poly_block(p, m, 16);
        m += 16;
        len -= 16;
    }
    if (!len) return;
    if (pad) {
        uint8_t b[16] = {0};
        memcpy(b, m, len);
        poly_block(p, b, 16);
    } else {
        poly_block(p, m, len);
    }
}

static void poly_final(poly *p, const uint8_t key[32], uint8_t tag[16]) {
    unsigned int c[17];
    p_freeze(p->h);
    for (int j = 0; j < 16; j++) c[j] = key[16 + j];
    c[16] = 0;
    p_add(p->h, c);
    for (int j = 0; j < 16; j++) tag[j] = (uint8_t)p->h[j];
}

void tgd_poly1305(const uint8_t key[32], const uint8_t *msg, size_t len, uint8_t tag[16]) {
    poly p;
    poly_init(&p, key);
    poly_data(&p, msg, len, 0);
    poly_final(&p, key, tag);
}

static void aead_tag(const uint8_t otk[32], const uint8_t *aad, size_t aadlen, const uint8_t *ct, size_t len, uint8_t tag[16]) {
    poly p;
    uint8_t lens[16];
    poly_init(&p, otk);
    poly_data(&p, aad, aadlen, 1);
    poly_data(&p, ct, len, 1);
    for (int i = 0; i < 8; i++) lens[i] = (uint8_t)((uint64_t)aadlen >> (8 * i));
    for (int i = 0; i < 8; i++) lens[8 + i] = (uint8_t)((uint64_t)len >> (8 * i));
    poly_block(&p, lens, 16);
    poly_final(&p, otk, tag);
}

void tgd_aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
                   const uint8_t *pt, size_t len, uint8_t *ct, uint8_t tag[16]) {
    uint8_t block[64];
    chacha_block(key, nonce, 0, block);
    tgd_chacha20_xor(key, nonce, 1, pt, ct, len);
    aead_tag(block, aad, aadlen, ct, len, tag);
    memset(block, 0, sizeof block);
}

int tgd_aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
                  const uint8_t *ct, size_t len, const uint8_t tag[16], uint8_t *pt) {
    uint8_t block[64], want[16];
    chacha_block(key, nonce, 0, block);
    aead_tag(block, aad, aadlen, ct, len, want);
    memset(block, 0, sizeof block);
    if (!tgd_ct_equal(want, tag, 16)) return -1;
    tgd_chacha20_xor(key, nonce, 1, ct, pt, len);
    return 0;
}

int tgd_ct_equal(const void *a, const void *b, size_t n) {
    const volatile uint8_t *x = a, *y = b;
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}

int tgd_random(void *buf, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { close(fd); return -1; }
        p += r;
        n -= (size_t)r;
    }
    close(fd);
    return 0;
}
