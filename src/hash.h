#ifndef HASH_H
#define HASH_H
#include <stdint.h>
#include <string.h>
#include "hash_consts.h"

/* ---------- MD5 ---------- */
typedef struct {
    uint32_t a, b, c, d;
    uint64_t total;
    unsigned char buf[64];
    size_t buflen;
} md5_ctx;

static void md5_init(md5_ctx *c) {
    c->a = 0x67452301u; c->b = 0xefcdab89u; c->c = 0x98badcfeu; c->d = 0x10325476u;
    c->total = 0; c->buflen = 0;
}

static void md5_block(md5_ctx *ctx, const unsigned char *p) {
    static const uint32_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    uint32_t M[16];
    for (int i = 0; i < 16; i++) {
        M[i] = (uint32_t)p[4*i] | ((uint32_t)p[4*i+1] << 8) | ((uint32_t)p[4*i+2] << 16) | ((uint32_t)p[4*i+3] << 24);
    }
    uint32_t a = ctx->a, b = ctx->b, c = ctx->c, d = ctx->d;
    for (int i = 0; i < 64; i++) {
        uint32_t F, g;
        if (i < 16) { F = (b & c) | (~b & d); g = i; }
        else if (i < 32) { F = (d & b) | (~d & c); g = (5*i + 1) % 16; }
        else if (i < 48) { F = b ^ c ^ d; g = (3*i + 5) % 16; }
        else { F = c ^ (b | ~d); g = (7*i) % 16; }
        F = F + a + MD5_K[i] + M[g];
        a = d; d = c; c = b;
        b = b + ((F << s[i]) | (F >> (32 - s[i])));
    }
    ctx->a += a; ctx->b += b; ctx->c += c; ctx->d += d;
}

static void md5_update(md5_ctx *c, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    c->total += len;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len) take = len;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take; p += take; len -= take;
        if (c->buflen == 64) { md5_block(c, c->buf); c->buflen = 0; }
    }
}

static void md5_final(md5_ctx *c, unsigned char out[16]) {
    uint64_t bits = c->total * 8;
    unsigned char pad[72];
    size_t padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    unsigned char lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (8*i));
    md5_update(c, pad, padlen);
    c->total -= padlen; /* length not used anymore */
    md5_update(c, lenb, 8);
    uint32_t v[4] = { c->a, c->b, c->c, c->d };
    for (int i = 0; i < 4; i++) {
        out[4*i] = v[i] & 0xff; out[4*i+1] = (v[i] >> 8) & 0xff;
        out[4*i+2] = (v[i] >> 16) & 0xff; out[4*i+3] = (v[i] >> 24) & 0xff;
    }
}

static void md5_hex(const void *data, size_t len, char out[33]) {
    md5_ctx c; md5_init(&c); md5_update(&c, data, len);
    unsigned char d[16]; md5_final(&c, d);
    static const char *hx = "0123456789abcdef";
    for (int i = 0; i < 16; i++) { out[2*i] = hx[d[i] >> 4]; out[2*i+1] = hx[d[i] & 15]; }
    out[32] = 0;
}

/* ---------- SHA256 ---------- */
typedef struct {
    uint32_t h[8];
    uint64_t total;
    unsigned char buf[64];
    size_t buflen;
} sha256_ctx;

static void sha256_init(sha256_ctx *c) {
    memcpy(c->h, SHA256_H0, sizeof(c->h));
    c->total = 0; c->buflen = 0;
}

static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(sha256_ctx *ctx, const unsigned char *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4*i] << 24) | ((uint32_t)p[4*i+1] << 16) | ((uint32_t)p[4*i+2] << 8) | (uint32_t)p[4*i+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=ctx->h[0], b=ctx->h[1], c=ctx->h[2], d=ctx->h[3], e=ctx->h[4], f=ctx->h[5], g=ctx->h[6], h=ctx->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->h[0]+=a; ctx->h[1]+=b; ctx->h[2]+=c; ctx->h[3]+=d; ctx->h[4]+=e; ctx->h[5]+=f; ctx->h[6]+=g; ctx->h[7]+=h;
}

static void sha256_update(sha256_ctx *c, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    c->total += len;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len) take = len;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take; p += take; len -= take;
        if (c->buflen == 64) { sha256_block(c, c->buf); c->buflen = 0; }
    }
}

static void sha256_final(sha256_ctx *c, unsigned char out[32]) {
    uint64_t bits = c->total * 8;
    unsigned char pad[72];
    size_t padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    unsigned char lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (56 - 8*i));
    sha256_update(c, pad, padlen);
    c->total -= padlen;
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4*i] = (c->h[i] >> 24) & 0xff; out[4*i+1] = (c->h[i] >> 16) & 0xff;
        out[4*i+2] = (c->h[i] >> 8) & 0xff; out[4*i+3] = c->h[i] & 0xff;
    }
}

static void sha256_hex(const void *data, size_t len, char out[65]) {
    sha256_ctx c; sha256_init(&c); sha256_update(&c, data, len);
    unsigned char d[32]; sha256_final(&c, d);
    static const char *hx = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[2*i] = hx[d[i] >> 4]; out[2*i+1] = hx[d[i] & 15]; }
    out[64] = 0;
}

#endif
