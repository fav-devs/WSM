// Binary property list ("bplist00") reader in portable C, so the notification decoder can be
// unit-tested on Linux against fixtures (tests/fixtures/notifications). Read-only, bounded:
// every offset is range-checked, nesting is limited and the total node count is capped, so a
// corrupt or hostile record cannot crash the tap or make it loop.
//
// Supported object types: null/bool, int (1-8 bytes, 16-byte ints keep their low 64 bits), real,
// date, data, ASCII and UTF-16BE strings (converted to UTF-8), UID (NSKeyedArchiver references),
// array, set (read as array) and dict. Everything is owned by the bp_doc and freed with it.
#ifndef WSM_BPLIST_H
#define WSM_BPLIST_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { BP_NULL, BP_BOOL, BP_INT, BP_REAL, BP_DATE, BP_DATA, BP_STRING, BP_UID, BP_ARRAY, BP_DICT } bp_type;

typedef struct bp_node {
    bp_type type;
    int64_t i;               // BP_INT, BP_BOOL (0/1), BP_UID
    double r;                // BP_REAL, BP_DATE (seconds since 2001-01-01 UTC)
    const char *s;           // BP_STRING: UTF-8, NUL-terminated
    const uint8_t *data;     // BP_DATA
    size_t len;              // BP_STRING / BP_DATA byte length, BP_ARRAY / BP_DICT element count
    struct bp_node **items;  // BP_ARRAY elements / BP_DICT values
    struct bp_node **keys;   // BP_DICT keys
} bp_node;

typedef struct bp_doc bp_doc;

// Parses buf (not copied; must outlive the doc). Returns NULL for anything that is not a valid
// binary plist within the limits.
bp_doc *bp_parse(const uint8_t *buf, size_t len);
void bp_free(bp_doc *d);
const bp_node *bp_root(const bp_doc *d);
// Dict lookup by string key (NULL if absent or not a dict).
const bp_node *bp_dict_get(const bp_node *dict, const char *key);

#ifdef __cplusplus
}
#endif
#endif
