// A small JSON reader for the shader reflection (<key>_v.json, dm/gfx/tools/dmsh_spv.py): the whole document as a tree, objects and arrays as child lists. Enough for files the
// chain writes (UTF-8, no surrogate pairs needed in names); a malformed file is refused, never half read.
#include "vkr_json.h"
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p, *e; int bad; } rd;
static void ws(rd *r) { while (r->p < r->e && (*r->p == ' ' || *r->p == '\n' || *r->p == '\r' || *r->p == '\t')) r->p++; }
static vkr_json *node(int type) { vkr_json *n = calloc(1, sizeof *n); n->type = type; return n; }
static char *str(rd *r) {
    if (r->p >= r->e || *r->p != '"') { r->bad = 1; return NULL; }
    r->p++;
    size_t cap = 16, n = 0; char *s = malloc(cap);
    while (r->p < r->e && *r->p != '"') {
        char c = *r->p++;
        if (c == '\\') {
            if (r->p >= r->e) break;
            char k = *r->p++;
            switch (k) {
                case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = '\b'; break; case 'f': c = '\f'; break;
                case 'u': {   // \uXXXX below 0x80 kept, anything else as '?': names and keys in the reflection are ASCII
                    unsigned v = 0; for (int i = 0; i < 4 && r->p < r->e; i++) { char h = *r->p++; v = v * 16 + (unsigned)(h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0'); }
                    c = v < 0x80 ? (char)v : '?'; break;
                }
                default: c = k;
            }
        }
        if (n + 2 > cap) { cap *= 2; s = realloc(s, cap); }
        s[n++] = c;
    }
    if (r->p >= r->e) { r->bad = 1; free(s); return NULL; }
    r->p++; s[n] = 0; return s;
}
static vkr_json *value(rd *r, int depth);
static void add(vkr_json *parent, vkr_json *c) { vkr_json **t = &parent->child; while (*t) t = &(*t)->next; *t = c; parent->n++; }
static vkr_json *value(rd *r, int depth) {
    ws(r);
    if (r->p >= r->e || depth > 64) { r->bad = 1; return NULL; }
    char c = *r->p;
    if (c == '{' || c == '[') {
        vkr_json *n = node(c == '{' ? VKR_J_OBJ : VKR_J_ARR); char close = c == '{' ? '}' : ']';
        r->p++; ws(r);
        if (r->p < r->e && *r->p == close) { r->p++; return n; }
        for (;;) {
            char *key = NULL;
            if (n->type == VKR_J_OBJ) { ws(r); key = str(r); ws(r); if (r->bad || r->p >= r->e || *r->p != ':') { free(key); r->bad = 1; break; } r->p++; }
            vkr_json *v = value(r, depth + 1);
            if (!v) { free(key); r->bad = 1; break; }
            v->key = key; add(n, v); ws(r);
            if (r->p < r->e && *r->p == ',') { r->p++; continue; }
            if (r->p < r->e && *r->p == close) { r->p++; break; }
            r->bad = 1; break;
        }
        if (r->bad) { vkr_json_free(n); return NULL; }
        return n;
    }
    if (c == '"') { char *s = str(r); if (!s) return NULL; vkr_json *n = node(VKR_J_STR); n->s = s; return n; }
    if (!strncmp(r->p, "true", 4) && r->e - r->p >= 4) { r->p += 4; vkr_json *n = node(VKR_J_BOOL); n->num = 1; return n; }
    if (!strncmp(r->p, "false", 5) && r->e - r->p >= 5) { r->p += 5; return node(VKR_J_BOOL); }
    if (!strncmp(r->p, "null", 4) && r->e - r->p >= 4) { r->p += 4; return node(VKR_J_NULL); }
    char buf[64]; size_t k = 0;
    while (r->p < r->e && k < sizeof buf - 1 && strchr("+-0123456789.eE", *r->p)) buf[k++] = *r->p++;
    buf[k] = 0;
    if (!k) { r->bad = 1; return NULL; }
    char *end; double d = strtod(buf, &end);
    if (*end) { r->bad = 1; return NULL; }
    vkr_json *n = node(VKR_J_NUM); n->num = d; return n;
}
vkr_json *vkr_json_parse(const char *text, size_t len) {
    rd r = {text, text + len, 0};
    vkr_json *v = value(&r, 0);
    ws(&r);
    if (v && (r.bad || r.p != r.e)) { vkr_json_free(v); v = NULL; }
    return v;
}
void vkr_json_free(vkr_json *j) {
    while (j) { vkr_json *n = j->next; vkr_json_free(j->child); free(j->key); free(j->s); free(j); j = n; }
}
const vkr_json *vkr_json_get(const vkr_json *o, const char *key) {
    if (!o || o->type != VKR_J_OBJ) return NULL;
    for (const vkr_json *c = o->child; c; c = c->next) if (c->key && !strcmp(c->key, key)) return c;
    return NULL;
}
double vkr_json_num(const vkr_json *o, const char *key, double dflt) { const vkr_json *v = vkr_json_get(o, key); return v && (v->type == VKR_J_NUM || v->type == VKR_J_BOOL) ? v->num : dflt; }
const char *vkr_json_str(const vkr_json *o, const char *key) { const vkr_json *v = vkr_json_get(o, key); return v && v->type == VKR_J_STR ? v->s : NULL; }
