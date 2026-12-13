// log.h — logging: one line per event on stdout, in the shape tracing-subscriber
// produces for the Rust original. The level comes from S1_LOG_LEVEL
// (debug | info | warn | error); the default is info.
#ifndef S1_LOG_H
#define S1_LOG_H

#include <stdbool.h>

#include "str.h"

typedef enum { S1_LOG_DEBUG = 0, S1_LOG_INFO = 1, S1_LOG_WARN = 2, S1_LOG_ERROR = 3 } s1_log_level;

// Reads S1_LOG_LEVEL once; safe to call repeatedly.
void s1_log_init_from_env(void);
bool s1_log_enabled(s1_log_level level);
void s1_log_write(s1_log_level level, const char *message);
const char *s1_log_level_name(s1_log_level level);
// Format and write; a NULL result from the formatter is dropped.
void s1_log_printf(s1_log_level level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define S1_LOG(level, ...)                     \
    do {                                       \
        if (s1_log_enabled(level)) {           \
            s1_log_printf(level, __VA_ARGS__); \
        }                                      \
    } while (0)

#endif  // S1_LOG_H
