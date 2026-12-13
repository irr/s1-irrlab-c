#include "utf8.h"

#include <stdlib.h>
#include <string.h>

bool s1_utf8_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

size_t s1_utf8_cp_len(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;  // stray continuation byte
}

size_t s1_utf8_length(s1_sv text) {
    size_t count = 0;
    for (size_t i = 0; i < text.len;) {
        i += s1_utf8_cp_len((unsigned char)text.data[i]);
        ++count;
    }
    return count;
}

char *s1_utf8_take(s1_sv text, size_t n) {
    size_t i = 0;
    while (i < text.len && n > 0) {
        i += s1_utf8_cp_len((unsigned char)text.data[i]);
        --n;
    }
    if (i > text.len) i = text.len;  // truncated multi-byte sequence
    char *out = malloc(i + 1);
    if (out == NULL) return NULL;
    memcpy(out, text.data, i);
    out[i] = '\0';
    return out;
}

char *s1_utf8_skip(s1_sv text, size_t n) {
    size_t i = 0;
    while (i < text.len && n > 0) {
        i += s1_utf8_cp_len((unsigned char)text.data[i]);
        --n;
    }
    if (i > text.len) i = text.len;
    size_t rest = text.len - i;
    char *out = malloc(rest + 1);
    if (out == NULL) return NULL;
    memcpy(out, text.data + i, rest);
    out[rest] = '\0';
    return out;
}

s1_sv s1_utf8_trim(s1_sv text) {
    size_t begin = 0;
    size_t end = text.len;
    while (begin < end && s1_utf8_is_space((unsigned char)text.data[begin])) ++begin;
    while (end > begin && s1_utf8_is_space((unsigned char)text.data[end - 1])) --end;
    s1_sv trimmed;
    trimmed.data = text.data + begin;
    trimmed.len = end - begin;
    return trimmed;
}

bool s1_utf8_trimmed_empty(s1_sv text) { return s1_utf8_trim(text).len == 0; }

char *s1_utf8_trim_copy(s1_sv text) {
    s1_sv trimmed = s1_utf8_trim(text);
    char *out = malloc(trimmed.len + 1);
    if (out == NULL) return NULL;
    memcpy(out, trimmed.data, trimmed.len);
    out[trimmed.len] = '\0';
    return out;
}
