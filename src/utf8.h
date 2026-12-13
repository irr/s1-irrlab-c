// utf8.h — UTF-8 helpers. The original counts and clips code points, not
// bytes, so the same semantics are needed wherever lengths matter: the decider
// state clipping, error message caps and the token estimate.
#ifndef S1_UTF8_H
#define S1_UTF8_H

#include <stdbool.h>
#include <stddef.h>

#include "str.h"

// Number of code points; a stray continuation byte counts as one each.
size_t s1_utf8_length(s1_sv text);
// The first `n` code points as a heap string; NULL on OOM.
char *s1_utf8_take(s1_sv text, size_t n);
// All but the first `n` code points as a heap string; NULL on OOM.
char *s1_utf8_skip(s1_sv text, size_t n);

// ASCII whitespace stripped from both ends (a view into `text`).
s1_sv s1_utf8_trim(s1_sv text);
bool s1_utf8_trimmed_empty(s1_sv text);
// `trim` as a heap copy; NULL on OOM.
char *s1_utf8_trim_copy(s1_sv text);

bool s1_utf8_is_space(unsigned char c);
// Length in bytes of the code point starting with `lead`.
size_t s1_utf8_cp_len(unsigned char lead);

#endif  // S1_UTF8_H
