#include "wsm_bplist.h"
#include <stdlib.h>
#include <string.h>

#define BP_MAX_DEPTH 48
#define BP_MAX_NODES 200000

struct bp_doc {
    const uint8_t *buf;
    size_t len;
    unsigned offset_size, ref_size;
    uint64_t num_objects, top, table_off;
    size_t nodes;
    void **allocs; size_t nallocs, capallocs;     // everything malloc'ed for this doc
    bp_node *root;
};

static void *doc_alloc(bp_doc *d, size_t n) {
    if (d->nallocs == d->capallocs) {
        size_t cap = d->capallocs ? d->capallocs * 2 : 64;
        void **a = (void **)realloc(d->allocs, cap * sizeof *a);
        if (!a) return NULL;
        d->allocs = a; d->capallocs = cap;
    }
    void *p = calloc(1, n ? n : 1);
    if (p) d->allocs[d->nallocs++] = p;
    return p;
}

void bp_free(bp_doc *d) {
    if (!d) return;
    for (size_t i = 0; i < d->nallocs; i++) free(d->allocs[i]);
    free(d->allocs);
    free(d);
}

static uint64_t be(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

static int obj_offset(bp_doc *d, uint64_t ref, uint64_t *off) {
    if (ref >= d->num_objects) return 0;
    uint64_t at = d->table_off + ref * d->offset_size;
    if (at + d->offset_size > d->len) return 0;
    *off = be(d->buf + at, d->offset_size);
    return *off < d->table_off;          // objects live before the offset table
}

// Reads the count that follows a marker whose low nibble is 0xF ("count follows as an int").
static int read_count(bp_doc *d, uint64_t *pos, unsigned low, uint64_t *count) {
    if (low != 0xF) { *count = low; return 1; }
    if (*pos >= d->len) return 0;
    uint8_t m = d->buf[*pos];
    if ((m & 0xF0) != 0x10) return 0;
    unsigned nb = 1u << (m & 0x0F);
    if (nb > 8 || *pos + 1 + nb > d->len) return 0;
    *count = be(d->buf + *pos + 1, nb);
    *pos += 1 + nb;
    return 1;
}

static size_t utf8_put(char *o, uint32_t cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static bp_node *parse_obj(bp_doc *d, uint64_t ref, int depth);

static int parse_refs(bp_doc *d, uint64_t pos, uint64_t count, bp_node **out, int depth) {
    if (pos + count * d->ref_size > d->len) return 0;
    for (uint64_t k = 0; k < count; k++) {
        out[k] = parse_obj(d, be(d->buf + pos + k * d->ref_size, d->ref_size), depth + 1);
        if (!out[k]) return 0;
    }
    return 1;
}

static bp_node *parse_obj(bp_doc *d, uint64_t ref, int depth) {
    uint64_t pos;
    if (depth > BP_MAX_DEPTH || ++d->nodes > BP_MAX_NODES || !obj_offset(d, ref, &pos) || pos >= d->len) return NULL;
    uint8_t m = d->buf[pos++];
    unsigned hi = m >> 4, low = m & 0x0F;
    bp_node *n = (bp_node *)doc_alloc(d, sizeof *n);
    if (!n) return NULL;
    uint64_t count;
    switch (hi) {
    case 0x0:
        if (low == 0x8 || low == 0x9) { n->type = BP_BOOL; n->i = low == 0x9; }
        else n->type = BP_NULL;
        return n;
    case 0x1: {
        unsigned nb = 1u << low;
        if (nb > 16 || pos + nb > d->len) return NULL;
        n->type = BP_INT;
        // 8-byte ints are signed; 16-byte ints: keep the low 64 bits.
        n->i = (int64_t)be(d->buf + pos + (nb == 16 ? 8 : 0), nb == 16 ? 8 : nb);
        return n;
    }
    case 0x2:
    case 0x3: {
        unsigned nb = 1u << low;
        if ((nb != 4 && nb != 8) || pos + nb > d->len) return NULL;
        uint64_t raw = be(d->buf + pos, nb);
        if (nb == 4) { uint32_t r32 = (uint32_t)raw; float f; memcpy(&f, &r32, 4); n->r = f; }
        else { double f; memcpy(&f, &raw, 8); n->r = f; }
        n->type = hi == 0x3 ? BP_DATE : BP_REAL;
        return n;
    }
    case 0x4:
        if (!read_count(d, &pos, low, &count) || count > d->len || pos + count > d->len) return NULL;
        n->type = BP_DATA; n->data = d->buf + pos; n->len = (size_t)count;
        return n;
    case 0x5: {
        if (!read_count(d, &pos, low, &count) || count > d->len || pos + count > d->len) return NULL;
        char *s = (char *)doc_alloc(d, (size_t)count * 2 + 1);   // high bytes become 2-byte UTF-8
        if (!s) return NULL;
        size_t o = 0;
        for (uint64_t k = 0; k < count; k++) o += utf8_put(s + o, d->buf[pos + k]);
        s[o] = 0;
        n->type = BP_STRING; n->s = s; n->len = o;
        return n;
    }
    case 0x6: {
        if (!read_count(d, &pos, low, &count) || count > d->len / 2 || pos + count * 2 > d->len) return NULL;
        char *s = (char *)doc_alloc(d, (size_t)count * 3 + 1);
        if (!s) return NULL;
        size_t o = 0;
        for (uint64_t k = 0; k < count; k++) {
            uint32_t cu = (uint32_t)be(d->buf + pos + k * 2, 2);
            if (cu >= 0xD800 && cu <= 0xDBFF && k + 1 < count) {
                uint32_t lo = (uint32_t)be(d->buf + pos + (k + 1) * 2, 2);
                if (lo >= 0xDC00 && lo <= 0xDFFF) { cu = 0x10000 + ((cu - 0xD800) << 10) + (lo - 0xDC00); k++; }
                else cu = 0xFFFD;
            } else if (cu >= 0xD800 && cu <= 0xDFFF) cu = 0xFFFD;
            o += utf8_put(s + o, cu);
        }
        s[o] = 0;
        n->type = BP_STRING; n->s = s; n->len = o;
        return n;
    }
    case 0x8: {
        unsigned nb = low + 1;
        if (pos + nb > d->len) return NULL;
        n->type = BP_UID; n->i = (int64_t)be(d->buf + pos, nb > 8 ? 8 : nb);
        return n;
    }
    case 0xA:
    case 0xC:
        if (!read_count(d, &pos, low, &count) || count > d->num_objects) return NULL;
        n->type = BP_ARRAY; n->len = (size_t)count;
        n->items = (bp_node **)doc_alloc(d, (size_t)count * sizeof(bp_node *));
        if (!n->items || !parse_refs(d, pos, count, n->items, depth)) return NULL;
        return n;
    case 0xD:
        if (!read_count(d, &pos, low, &count) || count > d->num_objects) return NULL;
        n->type = BP_DICT; n->len = (size_t)count;
        n->keys = (bp_node **)doc_alloc(d, (size_t)count * sizeof(bp_node *));
        n->items = (bp_node **)doc_alloc(d, (size_t)count * sizeof(bp_node *));
        if (!n->keys || !n->items) return NULL;
        if (!parse_refs(d, pos, count, n->keys, depth) || !parse_refs(d, pos + count * d->ref_size, count, n->items, depth)) return NULL;
        return n;
    default:
        return NULL;
    }
}

bp_doc *bp_parse(const uint8_t *buf, size_t len) {
    if (!buf || len < 8 + 32 || memcmp(buf, "bplist00", 8) != 0) return NULL;
    bp_doc *d = (bp_doc *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->buf = buf; d->len = len;
    const uint8_t *t = buf + len - 32;      // trailer
    d->offset_size = t[6]; d->ref_size = t[7];
    d->num_objects = be(t + 8, 8); d->top = be(t + 16, 8); d->table_off = be(t + 24, 8);
    if (d->offset_size < 1 || d->offset_size > 8 || d->ref_size < 1 || d->ref_size > 8 ||
        d->num_objects == 0 || d->num_objects > len || d->top >= d->num_objects ||
        d->table_off < 8 || d->table_off >= len - 32 ||
        d->table_off + d->num_objects * d->offset_size > len - 32) { bp_free(d); return NULL; }
    d->root = parse_obj(d, d->top, 0);
    if (!d->root) { bp_free(d); return NULL; }
    return d;
}

const bp_node *bp_root(const bp_doc *d) { return d ? d->root : NULL; }

const bp_node *bp_dict_get(const bp_node *dict, const char *key) {
    if (!dict || dict->type != BP_DICT) return NULL;
    for (size_t i = 0; i < dict->len; i++)
        if (dict->keys[i]->type == BP_STRING && strcmp(dict->keys[i]->s, key) == 0) return dict->items[i];
    return NULL;
}
