#include "wsm_b64.h"
#include <stdlib.h>

static const char k_alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t wsm_b64_encoded_len(size_t n) { return 4 * ((n + 2) / 3); }

size_t wsm_b64_encode(const void *in, size_t n, char *out) {
    const uint8_t *p = (const uint8_t *)in;
    size_t o = 0, i = 0;
    for (; i + 2 < n; i += 3) {
        uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i + 1] << 8) | p[i + 2];
        out[o++] = k_alpha[(v >> 18) & 63]; out[o++] = k_alpha[(v >> 12) & 63];
        out[o++] = k_alpha[(v >> 6) & 63];  out[o++] = k_alpha[v & 63];
    }
    if (i < n) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < n) v |= (uint32_t)p[i + 1] << 8;
        out[o++] = k_alpha[(v >> 18) & 63];
        out[o++] = k_alpha[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? k_alpha[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

char *wsm_b64_encode_alloc(const void *in, size_t n) {
    if (n > ((size_t)-1) / 2) return NULL;
    char *out = (char *)malloc(wsm_b64_encoded_len(n) + 1);
    if (out) wsm_b64_encode(in, n, out);
    return out;
}

static int val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int wsm_b64_decode(const char *in, size_t n, uint8_t **out, size_t *outlen) {
    *out = NULL; *outlen = 0;
    if (n % 4 != 0) return -1;
    uint8_t *buf = (uint8_t *)malloc(n / 4 * 3 + 1);
    if (!buf) return -1;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        int a = val(in[i]), b = val(in[i + 1]);
        int pad2 = in[i + 2] == '=', pad3 = in[i + 3] == '=';
        int c = pad2 ? 0 : val(in[i + 2]), d = pad3 ? 0 : val(in[i + 3]);
        int last = i + 4 == n;
        if (a < 0 || b < 0 || c < 0 || d < 0 || ((pad2 || pad3) && !last) || (pad2 && !pad3)) {
            free(buf);
            return -1;
        }
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        buf[o++] = (uint8_t)(v >> 16);
        if (!pad2) buf[o++] = (uint8_t)(v >> 8);
        if (!pad3) buf[o++] = (uint8_t)v;
    }
    buf[o] = 0;
    *out = buf; *outlen = o;
    return 0;
}
