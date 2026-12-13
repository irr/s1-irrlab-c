// toml.h — a small TOML reader for the configuration subset s1 uses.
//
// There is no C TOML library on the target systems, so this parses what
// s1.toml and s1.example.toml actually contain: [table] headers, scalar
// key/value pairs (basic and literal strings, integers, floats, booleans) and
// # comments. Arrays, inline tables, dotted keys, multi-line strings and dates
// are rejected with a clear message rather than silently mis-read.
#ifndef S1_TOML_H
#define S1_TOML_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { S1_TOML_STR, S1_TOML_INT, S1_TOML_FLOAT, S1_TOML_BOOL } s1_toml_kind;

typedef struct {
    s1_toml_kind kind;
    char *text;       // S1_TOML_STR
    int64_t integer;  // S1_TOML_INT
    double number;    // S1_TOML_FLOAT
    bool boolean;     // S1_TOML_BOOL
} s1_toml_value;

// Keys keep insertion order, the way toml++ did. `name` is set for the named
// tables in s1_toml_doc.tables and NULL for the root.
typedef struct {
    char *name;
    char **keys;
    s1_toml_value *values;
    size_t count;
    size_t cap;
} s1_toml_table;

typedef struct {
    // Scalar keys written before the first [table] header.
    s1_toml_table root;
    // The named tables, in file order.
    s1_toml_table *tables;
    size_t count;
    size_t cap;
} s1_toml_doc;

// Parse `text`. On failure *message is a heap error text and the return is
// false; on success *message is NULL.
bool s1_toml_parse(const char *text, s1_toml_doc *doc, char **message);
void s1_toml_doc_free(s1_toml_doc *doc);

// The named table, or NULL when the document has no such table.
const s1_toml_table *s1_toml_find(const s1_toml_doc *doc, const char *name);
// The value bound to `key`, or NULL when the table has no such key.
const s1_toml_value *s1_toml_get(const s1_toml_table *table, const char *key);

#endif  // S1_TOML_H
