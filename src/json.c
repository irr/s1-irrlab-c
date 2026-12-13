#include "json.h"

#include <cjson/cJSON_Utils.h>
#include <stdlib.h>
#include <string.h>

#include "str.h"

// ---- construction ---------------------------------------------------------

cJSON *s1_json_obj(void) { return cJSON_CreateObject(); }

cJSON *s1_json_arr(void) { return cJSON_CreateArray(); }

cJSON *s1_json_null(void) { return cJSON_CreateNull(); }

cJSON *s1_json_bool(bool value) { return cJSON_CreateBool(value); }

cJSON *s1_json_num(double value) { return cJSON_CreateNumber(value); }

cJSON *s1_json_text(const char *value) { return cJSON_CreateString(value); }

cJSON *s1_json_copy(const cJSON *value) {
    if (value == NULL) return NULL;
    return cJSON_Duplicate(value, 1);
}

// Overwrite `dst`'s payload with `src`'s, keeping dst->string (the key).
static void json_copy_payload(cJSON *dst, const cJSON *src) {
    const int kValueBits = cJSON_False | cJSON_True | cJSON_NULL | cJSON_Number | cJSON_String |
                           cJSON_Array | cJSON_Object | cJSON_Raw;
    int type = src->type & kValueBits;

    if (dst->type & cJSON_String) {
        free(dst->valuestring);
        dst->valuestring = NULL;
    }
    if (dst->type & (cJSON_Array | cJSON_Object)) {
        cJSON_Delete(dst->child);
        dst->child = NULL;
    }

    dst->type = type;
    dst->valueint = src->valueint;
    dst->valuedouble = src->valuedouble;
    if (type & cJSON_String) dst->valuestring = s1_dup(src->valuestring);
    if (type & (cJSON_Array | cJSON_Object)) dst->child = cJSON_Duplicate(src, 1);
}

cJSON *s1_json_set(cJSON *obj, const char *key, cJSON *value) {
    if (obj == NULL || key == NULL || value == NULL) {
        cJSON_Delete(value);
        return obj;
    }
    for (cJSON *child = obj->child; child != NULL; child = child->next) {
        if (child->string != NULL && strcmp(child->string, key) == 0) {
            json_copy_payload(child, value);
            cJSON_Delete(value);
            return obj;
        }
    }
    cJSON_AddItemToObject(obj, key, value);
    return obj;
}

cJSON *s1_json_add(cJSON *arr, cJSON *value) {
    if (arr == NULL || value == NULL) {
        cJSON_Delete(value);
        return arr;
    }
    cJSON_AddItemToArray(arr, value);
    return arr;
}

// ---- parse / dump ---------------------------------------------------------

cJSON *s1_json_parse(const char *text) {
    if (text == NULL) return NULL;
    return cJSON_Parse(text);
}

char *s1_json_dump(const cJSON *value) {
    if (value == NULL) return NULL;
    return cJSON_PrintUnformatted(value);
}

// ---- inspection -----------------------------------------------------------

bool s1_json_has(const cJSON *value, const char *key) {
    return value != NULL && cJSON_IsObject(value) &&
           cJSON_GetObjectItemCaseSensitive(value, key) != NULL;
}

size_t s1_json_size(const cJSON *value) {
    if (value == NULL) return 0;
    if (cJSON_IsArray(value)) return (size_t)cJSON_GetArraySize(value);
    if (cJSON_IsObject(value)) {
        size_t n = 0;
        for (cJSON *child = value->child; child != NULL; child = child->next) ++n;
        return n;
    }
    return 0;
}

const cJSON *s1_json_ptr(const cJSON *value, const char *pointer) {
    if (value == NULL || pointer == NULL) return NULL;
    // cJSONUtils_GetPointer is not const-correct; the pointer only reads.
    cJSON *found = cJSONUtils_GetPointer((cJSON *)value, pointer);
    if (found == NULL) found = cJSONUtils_GetPointerCaseSensitive((cJSON *)value, pointer);
    return found;
}

bool s1_json_eq(const cJSON *a, const cJSON *b) {
    if (a == NULL || b == NULL) return a == b;
    return cJSON_Compare(a, b, true);
}

// ---- typed access ---------------------------------------------------------

bool s1_json_str(const cJSON *value, const char **out) {
    if (value == NULL || !cJSON_IsString(value) || value->valuestring == NULL) return false;
    if (out != NULL) *out = value->valuestring;
    return true;
}

bool s1_json_get_str(const cJSON *value, const char *key, const char **out) {
    if (!s1_json_has(value, key)) return false;
    return s1_json_str(cJSON_GetObjectItemCaseSensitive(value, key), out);
}

bool s1_json_get_str_at(const cJSON *value, const char *pointer, const char **out) {
    const cJSON *found = s1_json_ptr(value, pointer);
    if (found == NULL) return false;
    return s1_json_str(found, out);
}

bool s1_json_u64(const cJSON *value, uint64_t *out) {
    if (value == NULL || !cJSON_IsNumber(value)) return false;
    double d = value->valuedouble;
    // Beyond 2^64 the cast below would be undefined.
    if (!(d >= 0.0) || d >= 18446744073709551616.0) return false;
    if (d != (double)(uint64_t)d) return false;
    if (out != NULL) *out = (uint64_t)d;
    return true;
}

bool s1_json_get_u64(const cJSON *value, const char *key, uint64_t *out) {
    if (!s1_json_has(value, key)) return false;
    return s1_json_u64(cJSON_GetObjectItemCaseSensitive(value, key), out);
}

bool s1_json_get_bool(const cJSON *value, const char *key, bool *out) {
    if (!s1_json_has(value, key)) return false;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(value, key);
    if (!cJSON_IsBool(item)) return false;
    if (out != NULL) *out = cJSON_IsTrue(item);
    return true;
}

bool s1_json_f64(const cJSON *value, double *out) {
    if (value == NULL || !cJSON_IsNumber(value)) return false;
    if (out != NULL) *out = value->valuedouble;
    return true;
}

bool s1_json_get_f64_at(const cJSON *value, const char *pointer, double *out) {
    const cJSON *found = s1_json_ptr(value, pointer);
    if (found == NULL) return false;
    return s1_json_f64(found, out);
}
