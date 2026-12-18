/* object.c - values stored in the keyspace. */
#include "object.h"

#include <string.h>

#include "mem.h"

obj_t *obj_new_string(const char *p, size_t n) {
    obj_t *o = xmalloc(sizeof(*o));
    o->type = OBJ_STRING;
    o->v.str.ptr = xmemdup(p, n);
    o->v.str.len = n;
    o->v.str.cap = n;
    return o;
}

obj_t *obj_new_list(void) {
    obj_t *o = xmalloc(sizeof(*o));
    o->type = OBJ_LIST;
    o->v.list = list_new();
    return o;
}

void obj_free(void *p) {
    obj_t *o = p;
    if (!o) return;
    if (o->type == OBJ_STRING)
        xfree(o->v.str.ptr);
    else
        list_free(o->v.list);
    xfree(o);
}

void obj_string_set(obj_t *o, const char *p, size_t n) {
    if (n > o->v.str.cap) {
        o->v.str.ptr = xrealloc(o->v.str.ptr, n + 1);
        o->v.str.cap = n;
    }
    memcpy(o->v.str.ptr, p, n);
    o->v.str.ptr[n] = '\0';
    o->v.str.len = n;
}

void obj_string_append(obj_t *o, const char *p, size_t n) {
    size_t need = o->v.str.len + n;
    if (need > o->v.str.cap) {
        /* Grow geometrically so repeated APPENDs are amortized O(1). */
        size_t ncap = o->v.str.cap * 2 > need ? o->v.str.cap * 2 : need;
        o->v.str.ptr = xrealloc(o->v.str.ptr, ncap + 1);
        o->v.str.cap = ncap;
    }
    memcpy(o->v.str.ptr + o->v.str.len, p, n);
    o->v.str.len = need;
    o->v.str.ptr[need] = '\0';
}

const char *obj_type_name(const obj_t *o) { return o->type == OBJ_STRING ? "string" : "list"; }
