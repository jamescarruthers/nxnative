// A small JSON reader for the shader reflection (vkr_json.c)
#pragma once
#include <stddef.h>
enum { VKR_J_NULL, VKR_J_BOOL, VKR_J_NUM, VKR_J_STR, VKR_J_ARR, VKR_J_OBJ };
typedef struct vkr_json { int type, n; double num; char *s, *key; struct vkr_json *child, *next; } vkr_json;
vkr_json *vkr_json_parse(const char *text, size_t len);   // NULL = not JSON
void vkr_json_free(vkr_json *j);
const vkr_json *vkr_json_get(const vkr_json *o, const char *key);
double vkr_json_num(const vkr_json *o, const char *key, double dflt);
const char *vkr_json_str(const vkr_json *o, const char *key);
