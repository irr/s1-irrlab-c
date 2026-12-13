// str.h — growable buffers and lists: the C equivalent of the std::string and
// std::vector building blocks the C++ build gets for free.
#ifndef S1_STR_H
#define S1_STR_H

#include <stdbool.h>
#include <stddef.h>

// ---- growable byte buffer -------------------------------------------------
// `data` is NUL-terminated once allocated; `len` excludes the terminator.
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} s1_str;

void s1_str_init(s1_str *s);
int s1_str_append(s1_str *s, const char *data, size_t n);
int s1_str_append_cstr(s1_str *s, const char *text);
// Formatted append; 0 on success, -1 on OOM or a truncated format.
int s1_str_append_fmt(s1_str *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Hand the bytes out as a NUL-terminated heap copy and leave `s` empty.
char *s1_str_detach(s1_str *s);
void s1_str_free(s1_str *s);

// ---- heap strings ---------------------------------------------------------
// Formatted heap string; NULL on OOM.
char *s1_fmt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Copy of `text`; NULL stays NULL.
char *s1_dup(const char *text);

// ---- string views (the std::string_view stand-in) -------------------------
typedef struct {
    const char *data;
    size_t len;
} s1_sv;

// A view over a NUL-terminated string.
s1_sv s1_sv_cstr(const char *text);
// True when `view` equals the NUL-terminated `text`.
bool s1_sv_eq(s1_sv view, const char *text);

// ---- growable list of heap strings ----------------------------------------
typedef struct {
    char **items;
    size_t count;
    size_t cap;
} s1_str_list;

void s1_str_list_init(s1_str_list *l);
int s1_str_list_push(s1_str_list *l, const char *text);
// Take ownership of `text`.
int s1_str_list_push_owned(s1_str_list *l, char *text);
void s1_str_list_free(s1_str_list *l);

// ---- growable list of pointers --------------------------------------------
// The array belongs to the list; the items do not.
typedef struct {
    void **items;
    size_t count;
    size_t cap;
} s1_vec;

void s1_vec_init(s1_vec *v);
int s1_vec_push(s1_vec *v, void *item);
void s1_vec_free(s1_vec *v);

// ---- header lists ---------------------------------------------------------
typedef struct {
    char *name;
    char *value;
} s1_header;

typedef struct {
    s1_header *items;
    size_t count;
    size_t cap;
} s1_header_list;

void s1_header_list_init(s1_header_list *l);
int s1_header_list_push(s1_header_list *l, const char *name, const char *value);
void s1_header_list_free(s1_header_list *l);
// First value whose name matches case-insensitively; NULL when absent.
const char *s1_header_get(const s1_header_list *l, const char *name);
bool s1_header_has(const s1_header_list *l, const char *name);

#endif  // S1_STR_H
