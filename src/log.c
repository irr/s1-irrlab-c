#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static atomic_int g_level = S1_LOG_INFO;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;

static const char *const kLevelNames[] = {"DEBUG", " INFO", " WARN", "ERROR"};

void s1_log_init_from_env(void) {
    const char *env = getenv("S1_LOG_LEVEL");
    if (env == NULL || env[0] == '\0') return;

    char *value = s1_dup(env);
    if (value == NULL) return;
    for (char *p = value; *p != '\0'; ++p) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (strcmp(value, "debug") == 0 || strcmp(value, "trace") == 0) {
        atomic_store(&g_level, S1_LOG_DEBUG);
    } else if (strcmp(value, "info") == 0) {
        atomic_store(&g_level, S1_LOG_INFO);
    } else if (strcmp(value, "warn") == 0 || strcmp(value, "warning") == 0) {
        atomic_store(&g_level, S1_LOG_WARN);
    } else if (strcmp(value, "error") == 0) {
        atomic_store(&g_level, S1_LOG_ERROR);
    }
    free(value);
}

bool s1_log_enabled(s1_log_level level) { return (int)level >= atomic_load(&g_level); }

const char *s1_log_level_name(s1_log_level level) { return kLevelNames[(int)level]; }

void s1_log_write(s1_log_level level, const char *message) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    gmtime_r(&tv.tv_sec, &tm);

    char stamp[64];
    snprintf(stamp, sizeof(stamp), "%04d-%02d-%02dT%02d:%02d:%02d.%06dZ", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)tv.tv_usec);

    pthread_mutex_lock(&g_mutex);
    fprintf(stdout, "%s %s s1: %s\n", stamp, s1_log_level_name(level), message);
    fflush(stdout);
    pthread_mutex_unlock(&g_mutex);
}

void s1_log_printf(s1_log_level level, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) return;

    char *message = malloc((size_t)n + 1);
    if (message == NULL) return;
    va_start(args, fmt);
    vsnprintf(message, (size_t)n + 1, fmt, args);
    va_end(args);

    s1_log_write(level, message);
    free(message);
}
