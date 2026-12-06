#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../crypto.h"

static size_t unhex(const char *s, uint8_t *out, size_t max) {
    size_t n = strlen(s) / 2;
    if (n > max) n = max;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

static void hex(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
    putchar('\n');
}

int main(int argc, char **argv) {
    static uint8_t a[1 << 16], b[1 << 16], c[1 << 16], d[1 << 16];
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "hmac") && argc == 4) {
        size_t kl = unhex(argv[2], a, sizeof a), ml = unhex(argv[3], b, sizeof b);
        uint8_t out[32];
        tgd_hmac_sha256(a, kl, b, ml, out);
        hex(out, 32);
        return 0;
    }
    if (!strcmp(argv[1], "poly") && argc == 4) {
        unhex(argv[2], a, 32);
        size_t ml = unhex(argv[3], b, sizeof b);
        uint8_t tag[16];
        tgd_poly1305(a, b, ml, tag);
        hex(tag, 16);
        return 0;
    }
    if (!strcmp(argv[1], "seal") && argc == 6) {
        unhex(argv[2], a, 32);
        unhex(argv[3], b, 12);
        size_t al = unhex(argv[4], c, sizeof c), pl = unhex(argv[5], d, sizeof d);
        static uint8_t ct[1 << 16];
        uint8_t tag[16];
        tgd_aead_seal(a, b, c, al, d, pl, ct, tag);
        hex(ct, pl);
        hex(tag, 16);
        return 0;
    }
    if (!strcmp(argv[1], "open") && argc == 7) {
        unhex(argv[2], a, 32);
        unhex(argv[3], b, 12);
        size_t al = unhex(argv[4], c, sizeof c), cl = unhex(argv[5], d, sizeof d);
        uint8_t tag[16];
        unhex(argv[6], tag, 16);
        static uint8_t pt[1 << 16];
        if (tgd_aead_open(a, b, c, al, d, cl, tag, pt) < 0) { puts("FAIL"); return 1; }
        hex(pt, cl);
        return 0;
    }
    return 2;
}
