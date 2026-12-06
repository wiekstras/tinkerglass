// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include "tls_cert.h"

#include <bearssl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DAY 86400
#define CA_DAYS 3650
#define CA_RENEW_DAYS 400
#define CA_BACKDATE_DAYS 2
#define LEAF_DAYS 397
#define LEAF_BACKDATE_DAYS 2
/* 2026-12-01. A reproducible build (SOURCE_DATE_EPOCH, as in `nix develop`) stamps __DATE__ 1980, so the build date
 * alone does not keep certificates from a goggles clock that was never set out of the past. */
#define CLOCK_FLOOR ((time_t)1796083200)
#define KEY_FILE "ca.key"
#define CERT_FILE "ca.crt"
#define KEY_DER_BYTES 121
#define ID_BYTES 20
#define SERIAL_BYTES 16
#define ORG "tinkerglass"

static const uint8_t OID_ECDSA_SHA256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02 };
static const uint8_t OID_EC_PUBLIC_KEY[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
static const uint8_t OID_P256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
static const uint8_t OID_CN[] = { 0x55, 0x04, 0x03 };
static const uint8_t OID_ORG[] = { 0x55, 0x04, 0x0a };
static const uint8_t OID_SKI[] = { 0x55, 0x1d, 0x0e };
static const uint8_t OID_KU[] = { 0x55, 0x1d, 0x0f };
static const uint8_t OID_SAN[] = { 0x55, 0x1d, 0x11 };
static const uint8_t OID_BC[] = { 0x55, 0x1d, 0x13 };
static const uint8_t OID_NC[] = { 0x55, 0x1d, 0x1e };
static const uint8_t OID_AKI[] = { 0x55, 0x1d, 0x23 };
static const uint8_t OID_EKU[] = { 0x55, 0x1d, 0x25 };
static const uint8_t OID_SERVER_AUTH[] = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01 };

static const uint8_t PERMITTED[][8] = {
    { 127, 0, 0, 0, 255, 0, 0, 0 },
    { 10, 0, 0, 0, 255, 0, 0, 0 },
    { 172, 16, 0, 0, 255, 240, 0, 0 },
    { 192, 168, 0, 0, 255, 255, 0, 0 },
    { 169, 254, 0, 0, 255, 255, 0, 0 },
};

typedef struct {
    uint8_t *p;
    size_t n, cap;
    int err;
} der_t;

static void put(der_t *d, const void *s, size_t n) {
    if (d->err || n > d->cap - d->n) { d->err = 1; return; }
    memcpy(d->p + d->n, s, n);
    d->n += n;
}

static size_t open_(der_t *d, uint8_t tag) {
    size_t at = d->n;
    const uint8_t h[4] = { tag, 0x82, 0, 0 };
    put(d, h, sizeof h);
    return at;
}

static void close_(der_t *d, size_t at) {
    if (d->err) return;
    size_t len = d->n - at - 4;
    uint8_t h[4] = { d->p[at], 0, 0, 0 };
    size_t hn;
    if (len < 0x80) { h[1] = (uint8_t)len; hn = 2; }
    else if (len < 0x100) { h[1] = 0x81; h[2] = (uint8_t)len; hn = 3; }
    else { h[1] = 0x82; h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len; hn = 4; }
    memmove(d->p + at + hn, d->p + at + 4, len);
    memcpy(d->p + at, h, hn);
    d->n = at + hn + len;
}

static void tlv(der_t *d, uint8_t tag, const void *v, size_t n) {
    size_t at = open_(d, tag);
    put(d, v, n);
    close_(d, at);
}

static void oid(der_t *d, const uint8_t *o, size_t n) { tlv(d, 0x06, o, n); }

static void small_int(der_t *d, uint8_t v) { tlv(d, 0x02, &v, 1); }

static void big_int(der_t *d, const uint8_t *be, size_t n) {
    while (n > 1 && !*be) { be++; n--; }
    size_t at = open_(d, 0x02);
    if (*be & 0x80) { const uint8_t z = 0; put(d, &z, 1); }
    put(d, be, n);
    close_(d, at);
}

static void bit_string(der_t *d, const void *v, size_t n, uint8_t unused) {
    size_t at = open_(d, 0x03);
    put(d, &unused, 1);
    put(d, v, n);
    close_(d, at);
}

static void der_time(der_t *d, time_t t) {
    struct tm tm;
    char s[96];
    gmtime_r(&t, &tm);
    if (tm.tm_year >= 50 && tm.tm_year < 150) {
        snprintf(s, sizeof s, "%02d%02d%02d%02d%02d%02dZ", tm.tm_year % 100, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        tlv(d, 0x17, s, 13);
    } else {
        snprintf(s, sizeof s, "%04d%02d%02d%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        tlv(d, 0x18, s, 15);
    }
}

static void sig_alg(der_t *d) {
    size_t a = open_(d, 0x30);
    oid(d, OID_ECDSA_SHA256, sizeof OID_ECDSA_SHA256);
    close_(d, a);
}

static void spki(der_t *d, const uint8_t point[TLS_POINT_BYTES]) {
    size_t s = open_(d, 0x30);
    size_t a = open_(d, 0x30);
    oid(d, OID_EC_PUBLIC_KEY, sizeof OID_EC_PUBLIC_KEY);
    oid(d, OID_P256, sizeof OID_P256);
    close_(d, a);
    bit_string(d, point, TLS_POINT_BYTES, 0);
    close_(d, s);
}

static void rdn(der_t *d, const uint8_t *type, size_t tn, const char *value) {
    size_t set = open_(d, 0x31);
    size_t seq = open_(d, 0x30);
    oid(d, type, tn);
    tlv(d, 0x0c, value, strlen(value));
    close_(d, seq);
    close_(d, set);
}

static void name(der_t *d, const char *org, const char *cn) {
    size_t s = open_(d, 0x30);
    if (org) rdn(d, OID_ORG, sizeof OID_ORG, org);
    rdn(d, OID_CN, sizeof OID_CN, cn);
    close_(d, s);
}

static void extension(der_t *d, const uint8_t *o, size_t on, int critical, const der_t *value) {
    size_t at = open_(d, 0x30);
    oid(d, o, on);
    if (critical) { const uint8_t t = 0xff; tlv(d, 0x01, &t, 1); }
    tlv(d, 0x04, value->p, value->n);
    close_(d, at);
}

static void key_id(const uint8_t point[TLS_POINT_BYTES], uint8_t id[ID_BYTES]) {
    uint8_t h[32];
    br_sha256_context c;
    br_sha256_init(&c);
    br_sha256_update(&c, point, TLS_POINT_BYTES);
    br_sha256_out(&c, h);
    memcpy(id, h, ID_BYTES);
}

typedef struct {
    int ca;
    uint8_t serial[SERIAL_BYTES];
    const uint8_t *issuer_dn;
    size_t issuer_dn_n;
    const char *cn;
    time_t nb, na;
    const uint8_t *point;
    const uint8_t *issuer_point;
    const uint32_t *ips;
    size_t nips;
} cert_t;

static void extensions(der_t *d, const cert_t *c) {
    uint8_t buf[160], id[ID_BYTES], issuer_id[ID_BYTES];
    der_t v = { buf, 0, sizeof buf, 0 };
    size_t at = open_(d, 0xa3);
    size_t seq = open_(d, 0x30);
    key_id(c->point, id);
    key_id(c->issuer_point, issuer_id);

    v.n = 0;
    {
        size_t b = open_(&v, 0x30);
        if (c->ca) { const uint8_t t = 0xff; tlv(&v, 0x01, &t, 1); small_int(&v, 0); }
        close_(&v, b);
    }
    extension(d, OID_BC, sizeof OID_BC, c->ca, &v);

    v.n = 0;
    if (c->ca) { const uint8_t ku = 0x06; bit_string(&v, &ku, 1, 1); }
    else { const uint8_t ku = 0x80; bit_string(&v, &ku, 1, 7); }
    extension(d, OID_KU, sizeof OID_KU, 1, &v);

    if (!c->ca) {
        v.n = 0;
        size_t e = open_(&v, 0x30);
        oid(&v, OID_SERVER_AUTH, sizeof OID_SERVER_AUTH);
        close_(&v, e);
        extension(d, OID_EKU, sizeof OID_EKU, 0, &v);

        v.n = 0;
        size_t s = open_(&v, 0x30);
        for (size_t i = 0; i < c->nips; i++) {
            const uint8_t ip[4] = { (uint8_t)(c->ips[i] >> 24), (uint8_t)(c->ips[i] >> 16), (uint8_t)(c->ips[i] >> 8), (uint8_t)c->ips[i] };
            tlv(&v, 0x87, ip, sizeof ip);
        }
        close_(&v, s);
        extension(d, OID_SAN, sizeof OID_SAN, 0, &v);
    }

    v.n = 0;
    tlv(&v, 0x04, id, ID_BYTES);
    extension(d, OID_SKI, sizeof OID_SKI, 0, &v);

    if (!c->ca) {
        v.n = 0;
        size_t a = open_(&v, 0x30);
        tlv(&v, 0x80, issuer_id, ID_BYTES);
        close_(&v, a);
        extension(d, OID_AKI, sizeof OID_AKI, 0, &v);
    }

    if (c->ca) {
        v.n = 0;
        size_t n = open_(&v, 0x30);
        size_t permitted = open_(&v, 0xa0);
        for (size_t i = 0; i < sizeof PERMITTED / sizeof PERMITTED[0]; i++) {
            size_t sub = open_(&v, 0x30);
            tlv(&v, 0x87, PERMITTED[i], sizeof PERMITTED[i]);
            close_(&v, sub);
        }
        size_t dns = open_(&v, 0x30);
        tlv(&v, 0x82, "invalid", 7);
        close_(&v, dns);
        close_(&v, permitted);
        close_(&v, n);
        extension(d, OID_NC, sizeof OID_NC, 0, &v);
    }

    close_(d, seq);
    close_(d, at);
    d->err |= v.err;
}

static int make_cert(uint8_t *out, size_t cap, size_t *out_n, const cert_t *c, const uint8_t signer[TLS_KEY_BYTES]) {
    uint8_t tbs_buf[TLS_DER_MAX];
    der_t t = { tbs_buf, 0, sizeof tbs_buf, 0 };
    size_t tbs = open_(&t, 0x30);
    size_t ver = open_(&t, 0xa0);
    small_int(&t, 2);
    close_(&t, ver);
    big_int(&t, c->serial, SERIAL_BYTES);
    sig_alg(&t);
    if (c->issuer_dn) put(&t, c->issuer_dn, c->issuer_dn_n);
    else name(&t, ORG, c->cn);
    size_t validity = open_(&t, 0x30);
    der_time(&t, c->nb);
    der_time(&t, c->na);
    close_(&t, validity);
    name(&t, c->ca ? ORG : NULL, c->cn);
    spki(&t, c->point);
    extensions(&t, c);
    close_(&t, tbs);
    if (t.err) return -1;

    uint8_t hash[32], sig[80];
    br_sha256_context hc;
    br_sha256_init(&hc);
    br_sha256_update(&hc, t.p, t.n);
    br_sha256_out(&hc, hash);
    uint8_t key[TLS_KEY_BYTES];
    memcpy(key, signer, sizeof key);
    br_ec_private_key sk = { BR_EC_secp256r1, key, sizeof key };
    size_t sn = br_ecdsa_i31_sign_asn1(&br_ec_p256_m31, &br_sha256_vtable, hash, &sk, sig);
    if (!sn) return -1;

    der_t o = { out, 0, cap, 0 };
    size_t outer = open_(&o, 0x30);
    put(&o, t.p, t.n);
    sig_alg(&o);
    bit_string(&o, sig, sn, 0);
    close_(&o, outer);
    if (o.err) return -1;
    *out_n = o.n;
    return 0;
}

time_t tls_clock(time_t wall) {
    static time_t built;
    if (!built) {
        static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
        char mon[4] = "";
        int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
        sscanf(__DATE__, "%3s %d %d", mon, &day, &year);
        sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
        const char *m = strstr(months, mon);
        struct tm tm;
        memset(&tm, 0, sizeof tm);
        tm.tm_year = year - 1900;
        tm.tm_mon = m ? (int)(m - months) / 3 : 0;
        tm.tm_mday = day;
        tm.tm_hour = hh;
        tm.tm_min = mm;
        tm.tm_sec = ss;
        built = timegm(&tm);
    }
    time_t floor = built > CLOCK_FLOOR ? built : CLOCK_FLOOR;
    return wall < floor ? floor : wall;
}

int tls_random(void *buf, size_t n) {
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

int tls_ip_permitted(uint32_t ip) {
    for (size_t i = 0; i < sizeof PERMITTED / sizeof PERMITTED[0]; i++) {
        uint32_t base = (uint32_t)PERMITTED[i][0] << 24 | (uint32_t)PERMITTED[i][1] << 16 | (uint32_t)PERMITTED[i][2] << 8 | PERMITTED[i][3];
        uint32_t mask = (uint32_t)PERMITTED[i][4] << 24 | (uint32_t)PERMITTED[i][5] << 16 | (uint32_t)PERMITTED[i][6] << 8 | PERMITTED[i][7];
        if ((ip & mask) == base) return 1;
    }
    return 0;
}

static int take_any(const uint8_t **p, const uint8_t *end, uint8_t *tag, const uint8_t **v, size_t *n) {
    const uint8_t *q = *p;
    if (end - q < 2) return -1;
    size_t len = q[1], hl = 2;
    if (len & 0x80) {
        size_t k = len & 0x7f;
        if (k < 1 || k > 2 || (size_t)(end - q) < 2 + k) return -1;
        len = 0;
        for (size_t i = 0; i < k; i++) len = len << 8 | q[2 + i];
        hl = 2 + k;
    }
    if (len > (size_t)(end - q) - hl) return -1;
    *tag = q[0];
    *v = q + hl;
    *n = len;
    *p = q + hl + len;
    return 0;
}

static int take(const uint8_t **p, const uint8_t *end, uint8_t tag, const uint8_t **v, size_t *n) {
    const uint8_t *q = *p;
    uint8_t got;
    if (take_any(&q, end, &got, v, n) < 0 || got != tag) return -1;
    *p = q;
    return 0;
}

static int digits(const uint8_t *s, size_t n) {
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

static int parse_time(uint8_t tag, const uint8_t *s, size_t n, time_t *out) {
    int year, at;
    if (tag == 0x17 && n == 13) {
        int yy = digits(s, 2);
        if (yy < 0) return -1;
        year = yy >= 50 ? 1900 + yy : 2000 + yy;
        at = 2;
    } else if (tag == 0x18 && n == 15) {
        year = digits(s, 4);
        at = 4;
    } else {
        return -1;
    }
    int f[5];
    for (int i = 0; i < 5; i++) f[i] = digits(s + at + 2 * i, 2);
    if (year < 0 || f[0] < 1 || f[0] > 12 || f[1] < 1 || f[1] > 31 || f[2] < 0 || f[2] > 23 || f[3] < 0 || f[3] > 59 || f[4] < 0 || f[4] > 60 || s[n - 1] != 'Z') return -1;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = year - 1900;
    tm.tm_mon = f[0] - 1;
    tm.tm_mday = f[1];
    tm.tm_hour = f[2];
    tm.tm_min = f[3];
    tm.tm_sec = f[4];
    *out = timegm(&tm);
    return 0;
}

typedef struct {
    const uint8_t *tbs;
    size_t tbs_n;
    const uint8_t *subject;
    size_t subject_n;
    const uint8_t *point;
    const uint8_t *sig;
    size_t sig_n;
    time_t not_after;
} view_t;

static int view(const uint8_t *der, size_t n, view_t *v) {
    const uint8_t *p = der, *end = der + n, *c, *x, *q, *e, *t, *te, *tv, *vv, *sv;
    size_t cn, xn, tn, vn, sn;
    uint8_t tag;
    if (take(&p, end, 0x30, &c, &cn) < 0 || p != end) return -1;
    q = c;
    e = c + cn;
    if (take(&q, e, 0x30, &tv, &tn) < 0) return -1;
    v->tbs = c;
    v->tbs_n = (size_t)(q - c);
    if (take(&q, e, 0x30, &x, &xn) < 0) return -1;
    if (take(&q, e, 0x03, &x, &xn) < 0 || q != e || xn < 2 || x[0] != 0) return -1;
    v->sig = x + 1;
    v->sig_n = xn - 1;

    t = tv;
    te = tv + tn;
    if (take(&t, te, 0xa0, &x, &xn) < 0 || take(&t, te, 0x02, &x, &xn) < 0 || take(&t, te, 0x30, &x, &xn) < 0 || take(&t, te, 0x30, &x, &xn) < 0) return -1;
    if (take(&t, te, 0x30, &vv, &vn) < 0) return -1;
    const uint8_t *subject = t;
    if (take(&t, te, 0x30, &x, &xn) < 0) return -1;
    v->subject = subject;
    v->subject_n = (size_t)(t - subject);
    if (take(&t, te, 0x30, &sv, &sn) < 0) return -1;

    const uint8_t *vp = vv, *ve = vv + vn;
    if (take_any(&vp, ve, &tag, &x, &xn) < 0) return -1;
    if (take_any(&vp, ve, &tag, &x, &xn) < 0 || vp != ve || parse_time(tag, x, xn, &v->not_after) < 0) return -1;

    const uint8_t *s = sv, *se = sv + sn;
    if (take(&s, se, 0x30, &x, &xn) < 0) return -1;
    if (take(&s, se, 0x03, &x, &xn) < 0 || s != se || xn != 1 + TLS_POINT_BYTES || x[0] != 0) return -1;
    v->point = x + 1;
    return 0;
}

static void key_der(uint8_t out[KEY_DER_BYTES], const uint8_t key[TLS_KEY_BYTES], const uint8_t point[TLS_POINT_BYTES]) {
    static const uint8_t head[] = { 0x30, 0x77, 0x02, 0x01, 0x01, 0x04, 0x20 };
    static const uint8_t mid[] = { 0xa0, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0xa1, 0x44, 0x03, 0x42, 0x00 };
    memcpy(out, head, sizeof head);
    memcpy(out + sizeof head, key, TLS_KEY_BYTES);
    memcpy(out + sizeof head + TLS_KEY_BYTES, mid, sizeof mid);
    memcpy(out + sizeof head + TLS_KEY_BYTES + sizeof mid, point, TLS_POINT_BYTES);
}

static int key_load(const uint8_t *file, size_t n, tls_ca_t *ca) {
    if (n != KEY_DER_BYTES) return -1;
    memcpy(ca->key, file + 7, TLS_KEY_BYTES);
    br_ec_private_key sk = { BR_EC_secp256r1, ca->key, TLS_KEY_BYTES };
    if (br_ec_compute_pub(&br_ec_p256_m31, NULL, ca->point, &sk) != TLS_POINT_BYTES) return -1;
    uint8_t again[KEY_DER_BYTES];
    key_der(again, ca->key, ca->point);
    return memcmp(again, file, KEY_DER_BYTES) ? -1 : 0;
}

static int read_file(const char *dir, const char *file, uint8_t *buf, size_t cap, size_t *n) {
    char path[320];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t got = 0;
    int rc = 0;
    for (;;) {
        uint8_t extra;
        ssize_t r = read(fd, got < cap ? buf + got : &extra, got < cap ? cap - got : 1);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        if (got >= cap) { rc = -1; break; }
        got += (size_t)r;
    }
    close(fd);
    *n = got;
    return rc;
}

static int write_file(const char *dir, const char *file, const uint8_t *data, size_t n, mode_t mode) {
    char path[320], tmp[330];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) goto fail;
        off += (size_t)w;
    }
    if (fchmod(fd, mode) < 0 || fsync(fd) < 0) goto fail;
    if (close(fd) < 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) < 0) { unlink(tmp); return -1; }
    return 0;
fail:
    close(fd);
    unlink(tmp);
    return -1;
}

static void sha256(const uint8_t *data, size_t n, uint8_t out[32]) {
    br_sha256_context c;
    br_sha256_init(&c);
    br_sha256_update(&c, data, n);
    br_sha256_out(&c, out);
}

static int ca_check(const tls_ca_t *ca, time_t now) {
    view_t v;
    if (view(ca->cert, ca->cert_n, &v) < 0 || memcmp(v.point, ca->point, TLS_POINT_BYTES)) return -1;
    if (v.not_after < now + (time_t)CA_RENEW_DAYS * DAY) return -1;
    uint8_t hash[32];
    sha256(v.tbs, v.tbs_n, hash);
    br_ec_public_key pk = { BR_EC_secp256r1, (uint8_t *)v.point, TLS_POINT_BYTES };
    return br_ecdsa_i31_vrfy_asn1(&br_ec_p256_m31, hash, sizeof hash, &pk, v.sig, v.sig_n) == 1 ? 0 : -1;
}

static int ca_load(const char *dir, time_t now, tls_ca_t *ca) {
    uint8_t file[KEY_DER_BYTES];
    size_t n;
    if (read_file(dir, KEY_FILE, file, sizeof file, &n) < 0 || key_load(file, n, ca) < 0) return -1;
    if (read_file(dir, CERT_FILE, ca->cert, sizeof ca->cert, &ca->cert_n) < 0) return -1;
    return ca_check(ca, now);
}

static int new_key(uint8_t key[TLS_KEY_BYTES], uint8_t point[TLS_POINT_BYTES]) {
    uint8_t seed[48];
    br_hmac_drbg_context rng;
    if (tls_random(seed, sizeof seed) < 0) return -1;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof seed);
    br_ec_private_key sk;
    if (br_ec_keygen(&rng.vtable, &br_ec_p256_m31, &sk, key, BR_EC_secp256r1) != TLS_KEY_BYTES) return -1;
    return br_ec_compute_pub(&br_ec_p256_m31, NULL, point, &sk) == TLS_POINT_BYTES ? 0 : -1;
}

static int new_serial(uint8_t serial[SERIAL_BYTES]) {
    if (tls_random(serial, SERIAL_BYTES) < 0) return -1;
    serial[0] = (uint8_t)((serial[0] & 0x7f) | 0x40);
    return 0;
}

static int ca_create(tls_ca_t *ca, time_t now, char *err, size_t en) {
    cert_t c;
    memset(&c, 0, sizeof c);
    if (new_key(ca->key, ca->point) < 0 || new_serial(c.serial) < 0) {
        snprintf(err, en, "cannot make the CA key: %s", strerror(errno));
        return -1;
    }
    uint8_t id[ID_BYTES];
    char cn[48];
    key_id(ca->point, id);
    snprintf(cn, sizeof cn, "tinkerglass goggles CA %02x%02x%02x%02x", id[0], id[1], id[2], id[3]);
    c.ca = 1;
    c.cn = cn;
    c.nb = now - (time_t)CA_BACKDATE_DAYS * DAY;
    c.na = c.nb + (time_t)CA_DAYS * DAY;
    c.point = ca->point;
    c.issuer_point = ca->point;
    if (make_cert(ca->cert, sizeof ca->cert, &ca->cert_n, &c, ca->key) < 0) {
        snprintf(err, en, "cannot build the CA certificate");
        return -1;
    }
    return 0;
}

int tls_ca_open(const char *dir, time_t now, tls_ca_t *ca, int *created, char *err, size_t n) {
    memset(ca, 0, sizeof *ca);
    if (ca_load(dir, now, ca) == 0) {
        *created = 0;
        return 0;
    }
    memset(ca, 0, sizeof *ca);
    if (ca_create(ca, now, err, n) < 0) return -1;
    uint8_t key[KEY_DER_BYTES];
    key_der(key, ca->key, ca->point);
    if (write_file(dir, KEY_FILE, key, sizeof key, 0600) < 0 || write_file(dir, CERT_FILE, ca->cert, ca->cert_n, 0644) < 0) {
        snprintf(err, n, "cannot save the CA under %s: %s", dir, strerror(errno));
        return -1;
    }
    *created = 1;
    return 0;
}

int tls_leaf_issue(const tls_ca_t *ca, const uint32_t *ips, size_t nips, time_t now, tls_leaf_t *leaf) {
    if (!nips || nips > 4) return -1;
    for (size_t i = 0; i < nips; i++) if (!tls_ip_permitted(ips[i])) return -1;
    view_t v;
    if (view(ca->cert, ca->cert_n, &v) < 0) return -1;
    uint8_t point[TLS_POINT_BYTES];
    cert_t c;
    memset(&c, 0, sizeof c);
    if (new_key(leaf->key, point) < 0 || new_serial(c.serial) < 0) return -1;
    c.issuer_dn = v.subject;
    c.issuer_dn_n = v.subject_n;
    c.cn = "tinkerglass goggles";
    c.nb = now - (time_t)LEAF_BACKDATE_DAYS * DAY;
    c.na = c.nb + (time_t)LEAF_DAYS * DAY;
    c.point = point;
    c.issuer_point = ca->point;
    c.ips = ips;
    c.nips = nips;
    return make_cert(leaf->cert, sizeof leaf->cert, &leaf->cert_n, &c, ca->key);
}

void tls_ca_fingerprint(const tls_ca_t *ca, char hex[TLS_FINGERPRINT_HEX]) {
    uint8_t h[32];
    sha256(ca->cert, ca->cert_n, h);
    for (size_t i = 0; i < sizeof h; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
}

static size_t base64(char *out, size_t cap, const uint8_t *in, size_t n) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = (n + 2) / 3 * 4 + 1;
    if (need > cap) return 0;
    char *o = out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *o++ = abc[v >> 18 & 63];
        *o++ = abc[v >> 12 & 63];
        *o++ = i + 1 < n ? abc[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? abc[v & 63] : '=';
    }
    *o = 0;
    return (size_t)(o - out);
}

static void uuid(char out[40], const tls_ca_t *ca, uint8_t salt) {
    uint8_t buf[TLS_DER_MAX + 1], h[32];
    memcpy(buf, ca->cert, ca->cert_n);
    buf[ca->cert_n] = salt;
    sha256(buf, ca->cert_n + 1, h);
    h[6] = (uint8_t)((h[6] & 0x0f) | 0x40);
    h[8] = (uint8_t)((h[8] & 0x3f) | 0x80);
    snprintf(out, 40, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
}

size_t tls_ca_profile(const tls_ca_t *ca, char *out, size_t cap) {
    static const char format[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>PayloadContent</key>\n"
        "\t<array>\n"
        "\t\t<dict>\n"
        "\t\t\t<key>PayloadCertificateFileName</key>\n"
        "\t\t\t<string>tinkerglass-ca.crt</string>\n"
        "\t\t\t<key>PayloadContent</key>\n"
        "\t\t\t<data>%s</data>\n"
        "\t\t\t<key>PayloadDescription</key>\n"
        "\t\t\t<string>Lets this device trust the HTTPS viewer of your tinkerglass goggles.</string>\n"
        "\t\t\t<key>PayloadDisplayName</key>\n"
        "\t\t\t<string>tinkerglass goggles %.8s</string>\n"
        "\t\t\t<key>PayloadIdentifier</key>\n"
        "\t\t\t<string>dev.tinkerglass.ca.%.8s.root</string>\n"
        "\t\t\t<key>PayloadType</key>\n"
        "\t\t\t<string>com.apple.security.root</string>\n"
        "\t\t\t<key>PayloadUUID</key>\n"
        "\t\t\t<string>%s</string>\n"
        "\t\t\t<key>PayloadVersion</key>\n"
        "\t\t\t<integer>1</integer>\n"
        "\t\t</dict>\n"
        "\t</array>\n"
        "\t<key>PayloadDescription</key>\n"
        "\t<string>Trusts the tinkerglass goggles for names on private networks only.</string>\n"
        "\t<key>PayloadDisplayName</key>\n"
        "\t<string>tinkerglass goggles %.8s</string>\n"
        "\t<key>PayloadIdentifier</key>\n"
        "\t<string>dev.tinkerglass.ca.%.8s</string>\n"
        "\t<key>PayloadOrganization</key>\n"
        "\t<string>tinkerglass</string>\n"
        "\t<key>PayloadType</key>\n"
        "\t<string>Configuration</string>\n"
        "\t<key>PayloadUUID</key>\n"
        "\t<string>%s</string>\n"
        "\t<key>PayloadVersion</key>\n"
        "\t<integer>1</integer>\n"
        "</dict>\n"
        "</plist>\n";
    char fp[TLS_FINGERPRINT_HEX], b64[1100], u1[40], u2[40];
    tls_ca_fingerprint(ca, fp);
    if (!base64(b64, sizeof b64, ca->cert, ca->cert_n)) return 0;
    uuid(u1, ca, 1);
    uuid(u2, ca, 2);
    int n = snprintf(out, cap, format, b64, fp, fp, u1, fp, fp, u2);
    return n < 0 || (size_t)n >= cap ? 0 : (size_t)n;
}
