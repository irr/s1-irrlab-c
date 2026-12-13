#include "str.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- growable byte buffer -------------------------------------------------

void s1_str_init(s1_str *s) {
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

static int str_reserve(s1_str *s, size_t need) {
    if (need <= s->cap) return 0;
    size_t cap = s->cap ? s->cap : 32;
    while (cap < need) cap *= 2;
    char *data = realloc(s->data, cap);
    if (data == NULL) return -1;
    s->data = data;
    s->cap = cap;
    return 0;
}

int s1_str_append(s1_str *s, const char *data, size_t n) {
    if (n == 0) {
        // Append nothing, but keep the buffer a valid C string: allocate an
        // empty one when there is none yet. Never touch existing content.
        if (s->data == NULL && str_reserve(s, 1) != 0) return -1;
        return 0;
    }
    if (str_reserve(s, s->len + n + 1) != 0) return -1;
    memcpy(s->data + s->len, data, n);
    s->len += n;
    s->data[s->len] = '\0';
    return 0;
}

int s1_str_append_cstr(s1_str *s, const char *text) { return s1_str_append(s, text, strlen(text)); }

int s1_str_append_fmt(s1_str *s, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) return -1;

    if (str_reserve(s, s->len + (size_t)n + 1) != 0) return -1;
    va_start(args, fmt);
    int written = vsnprintf(s->data + s->len, s->cap - s->len, fmt, args);
    va_end(args);
    if (written < 0 || (size_t)written > s->cap - s->len - 1) return -1;
    s->len += (size_t)written;
    return 0;
}

char *s1_str_detach(s1_str *s) {
    char *data = s->data;
    if (data == NULL) {
        data = calloc(1, 1);
        if (data == NULL) return NULL;
    }
    s1_str_init(s);
    return data;
}

void s1_str_free(s1_str *s) {
    free(s->data);
    s1_str_init(s);
}

// ---- heap strings ---------------------------------------------------------

char *s1_fmt(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) return NULL;

    char *out = malloc((size_t)n + 1);
    if (out == NULL) return NULL;
    va_start(args, fmt);
    vsnprintf(out, (size_t)n + 1, fmt, args);
    va_end(args);
    return out;
}

char *s1_dup(const char *text) {
    if (text == NULL) return NULL;
    size_t n = strlen(text) + 1;
    char *out = malloc(n);
    if (out == NULL) return NULL;
    memcpy(out, text, n);
    return out;
}

// ---- string views ---------------------------------------------------------

s1_sv s1_sv_cstr(const char *text) {
    s1_sv view;
    view.data = text;
    view.len = text != NULL ? strlen(text) : 0;
    return view;
}

bool s1_sv_eq(s1_sv view, const char *text) {
    if (text == NULL) return false;
    size_t n = strlen(text);
    return view.len == n && memcmp(view.data, text, n) == 0;
}

// ---- growable list of heap strings ----------------------------------------

void s1_str_list_init(s1_str_list *l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static int str_list_reserve(s1_str_list *l, size_t need) {
    if (need <= l->cap) return 0;
    size_t cap = l->cap ? l->cap : 8;
    while (cap < need) cap *= 2;
    char **items = realloc(l->items, cap * sizeof(*items));
    if (items == NULL) return -1;
    l->items = items;
    l->cap = cap;
    return 0;
}

int s1_str_list_push(s1_str_list *l, const char *text) {
    return s1_str_list_push_owned(l, s1_dup(text));
}

int s1_str_list_push_owned(s1_str_list *l, char *text) {
    if (text == NULL) return -1;
    if (str_list_reserve(l, l->count + 1) != 0) {
        free(text);
        return -1;
    }
    l->items[l->count++] = text;
    return 0;
}

void s1_str_list_free(s1_str_list *l) {
    for (size_t i = 0; i < l->count; ++i) free(l->items[i]);
    free(l->items);
    s1_str_list_init(l);
}

// ---- growable list of pointers --------------------------------------------

void s1_vec_init(s1_vec *v) {
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

int s1_vec_push(s1_vec *v, void *item) {
    if (v->count + 1 > v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        void **items = realloc(v->items, cap * sizeof(*items));
        if (items == NULL) return -1;
        v->items = items;
        v->cap = cap;
    }
    v->items[v->count++] = item;
    return 0;
}

void s1_vec_free(s1_vec *v) {
    free(v->items);
    s1_vec_init(v);
}

// ---- header lists ---------------------------------------------------------

void s1_header_list_init(s1_header_list *l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

int s1_header_list_push(s1_header_list *l, const char *name, const char *value) {
    if (l->count + 1 > l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 8;
        s1_header *items = realloc(l->items, cap * sizeof(*items));
        if (items == NULL) return -1;
        l->items = items;
        l->cap = cap;
    }
    char *n = s1_dup(name);
    char *v = s1_dup(value);
    if (n == NULL || v == NULL) {
        free(n);
        free(v);
        return -1;
    }
    l->items[l->count].name = n;
    l->items[l->count].value = v;
    l->count++;
    return 0;
}

void s1_header_list_free(s1_header_list *l) {
    for (size_t i = 0; i < l->count; ++i) {
        free(l->items[i].name);
        free(l->items[i].value);
    }
    free(l->items);
    s1_header_list_init(l);
}

static void ascii_lower(char *text) {
    for (char *p = text; *p != '\0'; ++p) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
}

const char *s1_header_get(const s1_header_list *l, const char *name) {
    char *want = s1_dup(name);
    if (want == NULL) return NULL;
    ascii_lower(want);
    const char *found = NULL;
    for (size_t i = 0; i < l->count; ++i) {
        char *lower = s1_dup(l->items[i].name);
        if (lower == NULL) continue;
        ascii_lower(lower);
        if (strcmp(lower, want) == 0) {
            found = l->items[i].value;
            free(lower);
            break;
        }
        free(lower);
    }
    free(want);
    return found;
}

bool s1_header_has(const s1_header_list *l, const char *name) {
    return s1_header_get(l, name) != NULL;
}
