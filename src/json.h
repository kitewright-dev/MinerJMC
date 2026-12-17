#ifndef JSON_H
#define JSON_H
#include <stddef.h>
#include <stdbool.h>
typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;
typedef struct jv {
    jtype t; bool b; double num; char *s;
    struct jv **items; char **keys; size_t n;
} jv;
jv *json_parse(const char *text);
void json_free(jv *v);
const jv *json_get(const jv *obj, const char *key);
const jv *json_at(const jv *arr, size_t i);
const char *json_str(const jv *v);   /* NULL unless string */
#endif
