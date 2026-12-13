// json.h — cJSON helpers: the C counterpart of the C++ build's json.hpp.
//
// Object keys keep insertion order (cJSON chains children in the order they
// were added), which the passthrough paths rely on when they re-serialize
// client bodies. Accessors return bool and fill an out-param: that is the C
// stand-in for the std::optional the C++ build used.
#ifndef S1_JSON_H
#define S1_JSON_H

#include <cjson/cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---- construction ---------------------------------------------------------
cJSON *s1_json_obj(void);
cJSON *s1_json_arr(void);
cJSON *s1_json_null(void);
cJSON *s1_json_bool(bool value);
cJSON *s1_json_num(double value);
cJSON *s1_json_text(const char *value);
// Deep copy; ownership moves to the caller.
cJSON *s1_json_copy(const cJSON *value);

// obj[key] = value. An existing key is replaced in place, so the key order of
// the object is preserved. Ownership of `value` moves into `obj`.
cJSON *s1_json_set(cJSON *obj, const char *key, cJSON *value);
// arr += value. Ownership of `value` moves into `arr`.
cJSON *s1_json_add(cJSON *arr, cJSON *value);

// ---- parse / dump ---------------------------------------------------------
// The parsed value, or NULL for invalid JSON (the C++ build's is_discarded()).
cJSON *s1_json_parse(const char *text);
// Compact serialization as a heap string; NULL on OOM. Caller frees.
char *s1_json_dump(const cJSON *value);

// ---- inspection -----------------------------------------------------------
bool s1_json_has(const cJSON *value, const char *key);
// Element count of an array, or member count of an object.
size_t s1_json_size(const cJSON *value);
// The value at a JSON pointer ("/answers/tier/probabilities/top"), NULL when
// the path does not exist. The pointer may be empty for the value itself.
const cJSON *s1_json_ptr(const cJSON *value, const char *pointer);
// Deep equality, the way the tests compared nlohmann values.
bool s1_json_eq(const cJSON *a, const cJSON *b);

// ---- typed access ---------------------------------------------------------
// Each returns false and leaves *out untouched when the value is absent or of
// another type, mirroring serde's as_str / as_u64 / as_f64.
bool s1_json_str(const cJSON *value, const char **out);
bool s1_json_get_str(const cJSON *value, const char *key, const char **out);
bool s1_json_get_str_at(const cJSON *value, const char *pointer, const char **out);
bool s1_json_u64(const cJSON *value, uint64_t *out);
bool s1_json_get_u64(const cJSON *value, const char *key, uint64_t *out);
bool s1_json_get_bool(const cJSON *value, const char *key, bool *out);
bool s1_json_f64(const cJSON *value, double *out);
bool s1_json_get_f64_at(const cJSON *value, const char *pointer, double *out);

#endif  // S1_JSON_H
