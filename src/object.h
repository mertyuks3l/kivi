/* object.h - values stored in the keyspace. */
#ifndef KIVI_OBJECT_H
#define KIVI_OBJECT_H

#include <stddef.h>

#include "list.h"

typedef enum { OBJ_STRING = 0, OBJ_LIST = 1 } obj_type_t;

typedef struct obj {
    obj_type_t type;
    union {
        struct {
            char *ptr;
            size_t len;
            size_t cap;
        } str;
        list_t *list;
    } v;
} obj_t;

obj_t *obj_new_string(const char *p, size_t n);
obj_t *obj_new_list(void);

/* Signature matches dict_t's val_free callback. */
void obj_free(void *o);

void obj_string_set(obj_t *o, const char *p, size_t n);
void obj_string_append(obj_t *o, const char *p, size_t n);

const char *obj_type_name(const obj_t *o);

#endif
