#include "json.h"
#include <stdlib.h>
#include <string.h>

typedef struct { const char *p; int depth; } ps;

static void skip(ps *x) { while (*x->p == ' ' || *x->p == '\t' || *x->p == '\r' || *x->p == '\n') x->p++; }
static jv *newv(jtype t) { jv *v = calloc(1, sizeof *v); if (v) v->t = t; return v; }
static jv *parse_val(ps *x);

void json_free(jv *v) {
    if (!v) return;
    for (size_t i = 0; i < v->n; i++) { json_free(v->items ? v->items[i] : NULL); if (v->keys) free(v->keys[i]); }
    free(v->items); free(v->keys); free(v->s); free(v);
}

static int hex4(const char *p) {
    int r = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i]; r <<= 4;
        if (c >= '0' && c <= '9') r |= c - '0';
        else if (c >= 'a' && c <= 'f') r |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') r |= c - 'A' + 10;
        else return -1;
    }
    return r;
}

static char *parse_str(ps *x) {
    if (*x->p != '"') return NULL;
    x->p++;
    size_t cap = 32, n = 0; char *o = malloc(cap);
    if (!o) return NULL;
    while (*x->p && *x->p != '"') {
        unsigned c = (unsigned char)*x->p++;
        unsigned cp = c;
        if (c == '\\') {
            char e = *x->p++;
            switch (e) {
            case 'n': cp = '\n'; break; case 't': cp = '\t'; break; case 'r': cp = '\r'; break;
            case 'b': cp = '\b'; break; case 'f': cp = '\f'; break;
            case '"': case '\\': case '/': cp = (unsigned char)e; break;
            case 'u': {
                int h = hex4(x->p); if (h < 0) { free(o); return NULL; }
                x->p += 4; cp = (unsigned)h;
                if (cp >= 0xD800 && cp < 0xDC00 && x->p[0] == '\\' && x->p[1] == 'u') {
                    int l = hex4(x->p + 2);
                    if (l >= 0xDC00 && l < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + ((unsigned)l - 0xDC00); x->p += 6; }
                }
                break; }
            default: free(o); return NULL;
            }
        }
        if (n + 5 >= cap) { cap *= 2; char *t = realloc(o, cap); if (!t) { free(o); return NULL; } o = t; }
        if (cp < 0x80) o[n++] = (char)cp;
        else if (cp < 0x800) { o[n++] = (char)(0xC0 | cp >> 6); o[n++] = (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { o[n++] = (char)(0xE0 | cp >> 12); o[n++] = (char)(0x80 | ((cp >> 6) & 63)); o[n++] = (char)(0x80 | (cp & 63)); }
        else { o[n++] = (char)(0xF0 | cp >> 18); o[n++] = (char)(0x80 | ((cp >> 12) & 63)); o[n++] = (char)(0x80 | ((cp >> 6) & 63)); o[n++] = (char)(0x80 | (cp & 63)); }
    }
    if (*x->p != '"') { free(o); return NULL; }
    x->p++; o[n] = 0; return o;
}

static bool push(jv *c, jv *item, char *key) {
    jv **ni = realloc(c->items, (c->n + 1) * sizeof *ni);
    if (!ni) return false;
    c->items = ni;
    if (c->t == J_OBJ) {
        char **nk = realloc(c->keys, (c->n + 1) * sizeof *nk);
        if (!nk) return false;
        c->keys = nk; nk[c->n] = key;
    }
    c->items[c->n++] = item;
    return true;
}

static jv *parse_val(ps *x) {
    skip(x);
    if (x->depth > 32) return NULL;
    char c = *x->p;
    if (c == '{' || c == '[') {
        bool obj = c == '{'; x->p++; x->depth++;
        jv *v = newv(obj ? J_OBJ : J_ARR); if (!v) return NULL;
        skip(x);
        if (*x->p == (obj ? '}' : ']')) { x->p++; x->depth--; return v; }
        for (;;) {
            char *key = NULL; skip(x);
            if (obj) { key = parse_str(x); if (!key) goto fail; skip(x); if (*x->p++ != ':') { free(key); goto fail; } }
            jv *item = parse_val(x);
            if (!item) { free(key); goto fail; }
            if (!push(v, item, key)) { json_free(item); free(key); goto fail; }
            skip(x);
            if (*x->p == ',') { x->p++; continue; }
            if (*x->p == (obj ? '}' : ']')) { x->p++; x->depth--; return v; }
            goto fail;
        }
    fail:
        json_free(v); return NULL;
    }
    if (c == '"') { char *s = parse_str(x); if (!s) return NULL; jv *v = newv(J_STR); if (!v) { free(s); return NULL; } v->s = s; return v; }
    if (!strncmp(x->p, "true", 4))  { x->p += 4; jv *v = newv(J_BOOL); if (v) v->b = true; return v; }
    if (!strncmp(x->p, "false", 5)) { x->p += 5; return newv(J_BOOL); }
    if (!strncmp(x->p, "null", 4))  { x->p += 4; return newv(J_NULL); }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *end; double d = strtod(x->p, &end);
        if (end == x->p) return NULL;
        x->p = end; jv *v = newv(J_NUM); if (v) v->num = d; return v;
    }
    return NULL;
}

jv *json_parse(const char *text) {
    ps x = { text, 0 };
    jv *v = parse_val(&x);
    return v;
}
const jv *json_get(const jv *o, const char *key) {
    if (!o || o->t != J_OBJ) return NULL;
    for (size_t i = 0; i < o->n; i++) if (!strcmp(o->keys[i], key)) return o->items[i];
    return NULL;
}
const jv *json_at(const jv *a, size_t i) { return (a && a->t == J_ARR && i < a->n) ? a->items[i] : NULL; }
const char *json_str(const jv *v) { return (v && v->t == J_STR) ? v->s : NULL; }
