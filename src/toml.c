#include "toml.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "str.h"

// ---- tables ---------------------------------------------------------------

static void table_init(s1_toml_table *t) {
    t->name = NULL;
    t->keys = NULL;
    t->values = NULL;
    t->count = 0;
    t->cap = 0;
}

static void table_free(s1_toml_table *t) {
    for (size_t i = 0; i < t->count; ++i) free(t->values[i].text);
    for (size_t i = 0; i < t->count; ++i) free(t->keys[i]);
    free(t->name);
    free(t->keys);
    free(t->values);
    table_init(t);
}

void s1_toml_doc_free(s1_toml_doc *doc) {
    table_free(&doc->root);
    for (size_t i = 0; i < doc->count; ++i) table_free(&doc->tables[i]);
    free(doc->tables);
    table_init(&doc->root);
    doc->tables = NULL;
    doc->count = 0;
    doc->cap = 0;
}

const s1_toml_table *s1_toml_find(const s1_toml_doc *doc, const char *name) {
    for (size_t i = 0; i < doc->count; ++i) {
        if (doc->tables[i].name != NULL && strcmp(doc->tables[i].name, name) == 0) {
            return &doc->tables[i];
        }
    }
    return NULL;
}

const s1_toml_value *s1_toml_get(const s1_toml_table *table, const char *key) {
    for (size_t i = 0; i < table->count; ++i) {
        if (strcmp(table->keys[i], key) == 0) return &table->values[i];
    }
    return NULL;
}

static int table_reserve(s1_toml_table *t, size_t need) {
    if (need <= t->cap) return 0;
    size_t cap = t->cap ? t->cap : 4;
    while (cap < need) cap *= 2;
    char **keys = realloc(t->keys, cap * sizeof(*keys));
    if (keys == NULL) return -1;
    t->keys = keys;
    s1_toml_value *values = realloc(t->values, cap * sizeof(*values));
    if (values == NULL) return -1;
    t->values = values;
    t->cap = cap;
    return 0;
}

// ---- scanner --------------------------------------------------------------

typedef struct {
    const char *p;
    const char *end;
    char *error;
} scanner;

static void fail(scanner *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void fail(scanner *s, const char *fmt, ...) {
    if (s->error != NULL) return;  // the first error wins
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) return;
    s->error = malloc((size_t)n + 1);
    if (s->error == NULL) return;
    va_start(args, fmt);
    vsnprintf(s->error, (size_t)n + 1, fmt, args);
    va_end(args);
}

static void skip_ws(scanner *s) {
    while (s->p < s->end && (*s->p == ' ' || *s->p == '\t')) ++s->p;
}

// True when only whitespace and/or a comment is left on the line.
static bool rest_of_line(scanner *s) {
    skip_ws(s);
    return s->p >= s->end || *s->p == '#' || *s->p == '\n' || *s->p == '\r';
}

// ---- values ---------------------------------------------------------------

static void utf8_encode(unsigned long cp, s1_str *out) {
    char buf[4];
    size_t n = 0;
    if (cp < 0x80) {
        buf[n++] = (char)cp;
    } else if (cp < 0x800) {
        buf[n++] = (char)(0xC0 | (cp >> 6));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        buf[n++] = (char)(0xE0 | (cp >> 12));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        buf[n++] = (char)(0xF0 | (cp >> 18));
        buf[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    }
    s1_str_append(out, buf, n);
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// A basic string; the cursor sits on the opening quote.
static bool parse_basic_string(scanner *s, s1_str *out) {
    ++s->p;
    while (s->p < s->end && *s->p != '"') {
        if (*s->p == '\n' || *s->p == '\r') {
            fail(s, "unterminated string");
            return false;
        }
        if (*s->p != '\\') {
            s1_str_append(out, s->p, 1);
            ++s->p;
            continue;
        }
        ++s->p;
        if (s->p >= s->end) {
            fail(s, "unterminated escape sequence");
            return false;
        }
        char c = *s->p++;
        switch (c) {
            case 'b':
                s1_str_append(out, "\b", 1);
                break;
            case 't':
                s1_str_append(out, "\t", 1);
                break;
            case 'n':
                s1_str_append(out, "\n", 1);
                break;
            case 'f':
                s1_str_append(out, "\f", 1);
                break;
            case 'r':
                s1_str_append(out, "\r", 1);
                break;
            case '"':
                s1_str_append(out, "\"", 1);
                break;
            case '\\':
                s1_str_append(out, "\\", 1);
                break;
            case 'u':
            case 'U': {
                int digits = c == 'u' ? 4 : 8;
                unsigned long cp = 0;
                for (int i = 0; i < digits; ++i) {
                    if (s->p >= s->end) {
                        fail(s, "truncated unicode escape");
                        return false;
                    }
                    int d = hex_digit(*s->p);
                    if (d < 0) {
                        fail(s, "invalid unicode escape");
                        return false;
                    }
                    cp = cp * 16u + (unsigned long)d;
                    ++s->p;
                }
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    fail(s, "unicode escape is not a code point");
                    return false;
                }
                utf8_encode(cp, out);
                break;
            }
            default:
                fail(s, "invalid escape sequence \\%c", c);
                return false;
        }
    }
    if (s->p >= s->end) {
        fail(s, "unterminated string");
        return false;
    }
    ++s->p;
    return true;
}

// A literal string; the cursor sits on the opening single quote.
static bool parse_literal_string(scanner *s, s1_str *out) {
    ++s->p;
    const char *start = s->p;
    while (s->p < s->end && *s->p != '\'') {
        if (*s->p == '\n' || *s->p == '\r') {
            fail(s, "unterminated string");
            return false;
        }
        ++s->p;
    }
    if (s->p >= s->end) {
        fail(s, "unterminated string");
        return false;
    }
    s1_str_append(out, start, (size_t)(s->p - start));
    ++s->p;
    return true;
}

// A number: optional sign, digits with _ separators, optional fraction and
// exponent. Date/time forms are rejected — this reader does not cover them.
static bool parse_number(scanner *s, s1_toml_value *out) {
    const char *start = s->p;
    if (s->p < s->end && (*s->p == '+' || *s->p == '-')) ++s->p;
    bool digits = false;
    while (s->p < s->end && (*s->p == '_' || (*s->p >= '0' && *s->p <= '9'))) {
        if (*s->p != '_') digits = true;
        ++s->p;
    }
    if (!digits) {
        s->p = start;
        return false;
    }
    bool floating = false;
    if (s->p < s->end && *s->p == '.') {
        floating = true;
        ++s->p;
        bool frac = false;
        while (s->p < s->end && (*s->p == '_' || (*s->p >= '0' && *s->p <= '9'))) {
            if (*s->p != '_') frac = true;
            ++s->p;
        }
        if (!frac) {
            fail(s, "invalid number: missing digits after the decimal point");
            return false;
        }
    }
    if (s->p < s->end && (*s->p == 'e' || *s->p == 'E')) {
        floating = true;
        ++s->p;
        if (s->p < s->end && (*s->p == '+' || *s->p == '-')) ++s->p;
        bool exp = false;
        while (s->p < s->end && (*s->p == '_' || (*s->p >= '0' && *s->p <= '9'))) {
            if (*s->p != '_') exp = true;
            ++s->p;
        }
        if (!exp) {
            fail(s, "invalid number: missing digits in the exponent");
            return false;
        }
    }
    if (s->p < s->end &&
        (*s->p == ':' || (*s->p >= 'A' && *s->p <= 'Z') || (*s->p >= 'a' && *s->p <= 'z'))) {
        s->p = start;  // a date/time, or a bare word this reader does not cover
        return false;
    }

    size_t len = (size_t)(s->p - start);
    char *clean = malloc(len + 1);
    if (clean == NULL) return false;
    size_t w = 0;
    for (size_t i = 0; i < len; ++i) {
        if (start[i] != '_') clean[w++] = start[i];
    }
    clean[w] = '\0';

    errno = 0;
    if (floating) {
        out->number = strtod(clean, NULL);
        out->kind = S1_TOML_FLOAT;
    } else {
        char *end = NULL;
        long long value = strtoll(clean, &end, 10);
        if (errno != 0 || end == clean || *end != '\0') {
            free(clean);
            fail(s, "invalid integer");
            return false;
        }
        out->integer = (int64_t)value;
        out->kind = S1_TOML_INT;
    }
    free(clean);
    return true;
}

static bool parse_value(scanner *s, s1_toml_value *out) {
    skip_ws(s);
    if (s->p >= s->end) {
        fail(s, "missing value");
        return false;
    }
    memset(out, 0, sizeof(*out));
    char c = *s->p;

    if (c == '"' || c == '\'') {
        s1_str text;
        s1_str_init(&text);
        bool ok = c == '"' ? parse_basic_string(s, &text) : parse_literal_string(s, &text);
        if (!ok) {
            s1_str_free(&text);
            return false;
        }
        out->kind = S1_TOML_STR;
        out->text = s1_str_detach(&text);
        return out->text != NULL;
    }
    if (c == '[' || c == '{') {
        fail(s, "unsupported TOML value: arrays and inline tables are not read by s1");
        return false;
    }

    // A bare word: true/false, or a number.
    const char *start = s->p;
    while (s->p < s->end && !(*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r' ||
                              *s->p == ',' || *s->p == ']' || *s->p == '}')) {
        ++s->p;
    }
    size_t len = (size_t)(s->p - start);
    if (len == 4 && memcmp(start, "true", 4) == 0) {
        out->kind = S1_TOML_BOOL;
        out->boolean = true;
        return true;
    }
    if (len == 5 && memcmp(start, "false", 5) == 0) {
        out->kind = S1_TOML_BOOL;
        out->boolean = false;
        return true;
    }
    s->p = start;
    if (parse_number(s, out)) return true;
    s->p = start;
    fail(s, "unsupported TOML value: only strings, integers, floats and booleans are read");
    return false;
}

// ---- keys -----------------------------------------------------------------

static bool parse_key(scanner *s, char **out) {
    *out = NULL;
    skip_ws(s);
    if (s->p < s->end && (*s->p == '"' || *s->p == '\'')) {
        s1_str text;
        s1_str_init(&text);
        bool ok = *s->p == '"' ? parse_basic_string(s, &text) : parse_literal_string(s, &text);
        if (!ok) {
            s1_str_free(&text);
            return false;
        }
        *out = s1_str_detach(&text);
        return *out != NULL;
    }
    const char *start = s->p;
    while (s->p < s->end) {
        char c = *s->p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-') {
            ++s->p;
            continue;
        }
        break;
    }
    if (s->p == start) {
        fail(s, "expected a key");
        return false;
    }
    *out = s1_fmt("%.*s", (int)(s->p - start), start);
    return *out != NULL;
}

// ---- document -------------------------------------------------------------

static int doc_table_reserve(s1_toml_doc *doc, size_t need) {
    if (need <= doc->cap) return 0;
    size_t cap = doc->cap ? doc->cap : 4;
    while (cap < need) cap *= 2;
    s1_toml_table *tables = realloc(doc->tables, cap * sizeof(*tables));
    if (tables == NULL) return -1;
    doc->tables = tables;
    doc->cap = cap;
    return 0;
}

bool s1_toml_parse(const char *text, s1_toml_doc *doc, char **message) {
    table_init(&doc->root);
    doc->tables = NULL;
    doc->count = 0;
    doc->cap = 0;
    *message = NULL;

    scanner s = {text, text + strlen(text), NULL};
    s1_toml_table *current = &doc->root;

    while (s.p < s.end) {
        // Take one line.
        const char *line_start = s.p;
        while (s.p < s.end && *s.p != '\n') ++s.p;
        const char *line_end = s.p;
        if (s.p < s.end) ++s.p;
        while (line_end > line_start && line_end[-1] == '\r') --line_end;

        const char *scan = line_start;
        while (scan < line_end && (*scan == ' ' || *scan == '\t')) ++scan;
        if (scan == line_end || *scan == '#') continue;

        if (*scan == '[') {
            s.p = scan + 1;
            char *name = NULL;
            if (!parse_key(&s, &name)) goto error;
            skip_ws(&s);
            if (s.p >= line_end || *s.p != ']') {
                free(name);
                fail(&s, "expected ']' after the table name");
                goto error;
            }
            ++s.p;
            if (!rest_of_line(&s)) {
                free(name);
                fail(&s, "unexpected text after the table name");
                goto error;
            }
            for (size_t i = 0; i < doc->count; ++i) {
                if (doc->tables[i].name != NULL && strcmp(doc->tables[i].name, name) == 0) {
                    fail(&s, "duplicate table [%s]", name);
                    free(name);
                    goto error;
                }
            }
            if (doc_table_reserve(doc, doc->count + 1) != 0) {
                free(name);
                fail(&s, "out of memory");
                goto error;
            }
            s1_toml_table *table = &doc->tables[doc->count++];
            table_init(table);
            table->name = name;
            current = table;
            continue;
        }

        s.p = scan;
        char *key = NULL;
        if (!parse_key(&s, &key)) goto error;
        skip_ws(&s);
        if (s.p >= line_end || *s.p != '=') {
            fail(&s, "expected '=' after the key `%s`", key != NULL ? key : "");
            free(key);
            goto error;
        }
        ++s.p;

        s1_toml_value value;
        if (!parse_value(&s, &value)) {
            free(key);
            goto error;
        }
        if (!rest_of_line(&s)) {
            fail(&s, "unexpected text after the value of `%s`", key);
            free(value.text);
            free(key);
            goto error;
        }
        if (table_reserve(current, current->count + 1) != 0) {
            free(value.text);
            free(key);
            fail(&s, "out of memory");
            goto error;
        }
        current->keys[current->count] = key;
        current->values[current->count] = value;
        current->count++;
    }

    if (s.error != NULL) goto error;
    return true;

error:
    if (s.error == NULL) s.error = s1_dup("invalid TOML");
    s1_toml_doc_free(doc);
    *message = s.error;
    return false;
}
