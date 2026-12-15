// Minimal JSON for the guest helpers: a growable string buffer with a JSON-safe string writer,
// and a small, bounded recursive-descent parser (objects, arrays, strings with \u escapes and
// surrogate pairs, numbers, true/false/null). Pure C99, unit-tested on Linux.
#ifndef WSM_JSON_H
#define WSM_JSON_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *p;
    size_t len, cap;
    int oom;          // set once an allocation failed; further appends are ignored
} wsm_buf;

void wsm_buf_init(wsm_buf *b);
void wsm_buf_free(wsm_buf *b);
void wsm_buf_append(wsm_buf *b, const char *s, size_t n);
void wsm_buf_puts(wsm_buf *b, const char *s);
// Appends s as a quoted JSON string. Control characters are escaped; invalid UTF-8 bytes are
// replaced by U+FFFD so the output is always valid JSON and valid UTF-8.
void wsm_buf_json_string(wsm_buf *b, const char *s, size_t n);
// Appends "key":"value" (with a leading comma when `comma` is non-zero). NULL value -> "".
void wsm_buf_json_kv(wsm_buf *b, int comma, const char *key, const char *value);

typedef enum { WJ_NULL, WJ_BOOL, WJ_NUM, WJ_STR, WJ_ARR, WJ_OBJ } wj_type;

typedef struct wj {
    wj_type t;
    int b;                 // WJ_BOOL
    double n;              // WJ_NUM
    char *s; size_t len;   // WJ_STR (NUL-terminated, may contain NUL if \u0000 was used)
    struct wj **items;     // WJ_ARR / WJ_OBJ values
    char **keys;           // WJ_OBJ keys (NUL-terminated)
    size_t count;
} wj;

// Parses a whole document (trailing whitespace only). Returns NULL and an error text on failure.
wj *wj_parse(const char *s, size_t n, char *err, size_t errlen);
void wj_free(wj *v);
// Object member by key (first match), or NULL.
const wj *wj_get(const wj *obj, const char *key);
// The string of a WJ_STR, or NULL for any other type.
const char *wj_str(const wj *v);

#ifdef __cplusplus
}
#endif
#endif
