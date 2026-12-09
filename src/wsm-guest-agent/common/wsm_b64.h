// Base64 (RFC 4648, standard alphabet, '=' padding). Pure C, no platform dependencies, so it is
// unit-tested on Linux (tests/guest/test_common.c) and shared by every guest helper.
#ifndef WSM_B64_H
#define WSM_B64_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Encoded length for n input bytes, without the terminating NUL.
size_t wsm_b64_encoded_len(size_t n);
// Encodes n bytes into out (needs wsm_b64_encoded_len(n) + 1 bytes); returns the length written.
size_t wsm_b64_encode(const void *in, size_t n, char *out);
// Same, into a malloc'ed NUL-terminated string (NULL on allocation failure).
char *wsm_b64_encode_alloc(const void *in, size_t n);
// Strict decode: only the standard alphabet, length a multiple of 4, padding only at the end.
// On success returns 0 and a malloc'ed buffer (NUL-terminated for convenience, not counted in
// *outlen). Returns -1 on malformed input or allocation failure.
int wsm_b64_decode(const char *in, size_t n, uint8_t **out, size_t *outlen);

#ifdef __cplusplus
}
#endif
#endif
