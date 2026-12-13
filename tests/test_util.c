// test_util.c — the runner behind test_util.h.
#include "test_util.h"

#include <fnmatch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int s1_test_failures;

#define S1_TEST_MAX_CASES 256

typedef struct {
    const char *name;
    void (*fn)(void);
} s1_test_case;

static s1_test_case cases[S1_TEST_MAX_CASES];
static size_t case_count;

// Captured values and per-case failure count, reset before every case.
static char capture_buf[1024];
static size_t capture_len;
static int case_failures;

void s1_test_register(const char *name, void (*fn)(void)) {
    if (case_count >= S1_TEST_MAX_CASES) {
        fprintf(stderr, "too many test cases (limit %d)\n", S1_TEST_MAX_CASES);
        exit(1);
    }
    cases[case_count].name = name;
    cases[case_count].fn = fn;
    ++case_count;
}

bool s1_test_report(const char *file, int line, const char *expr, bool ok, bool stop_case) {
    if (ok) return true;
    ++s1_test_failures;
    ++case_failures;
    const char *base = strrchr(file, '/');
    printf("  %s:%d: FAILED: %s\n", base != NULL ? base + 1 : file, line, expr);
    // REQUIRE stops the case; CHECK only records.
    return !stop_case;
}

void s1_test_capture(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(capture_buf + capture_len, sizeof(capture_buf) - capture_len, fmt, args);
    va_end(args);
    if (n > 0 && (size_t)n < sizeof(capture_buf) - capture_len) capture_len += (size_t)n;
}

static void run_one(const s1_test_case *test) {
    capture_len = 0;
    capture_buf[0] = '\0';
    case_failures = 0;
    test->fn();
    if (case_failures > 0) {
        printf("FAILED: %s\n", test->name);
        if (capture_len > 0) printf("  captured: %s\n", capture_buf);
    }
}

int s1_test_main(int argc, char **argv) {
    const char *filter = NULL;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--list-test-cases") == 0) {
            list = true;
        } else if (strncmp(argv[i], "--test-case=", 12) == 0) {
            filter = argv[i] + 12;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            fprintf(stderr, "usage: %s [--test-case=<glob>] [--list-test-cases]\n", argv[0]);
            return 1;
        }
    }

    if (list) {
        for (size_t i = 0; i < case_count; ++i) printf("%s\n", cases[i].name);
        return 0;
    }

    size_t ran = 0;
    for (size_t i = 0; i < case_count; ++i) {
        if (filter != NULL && fnmatch(filter, cases[i].name, 0) != 0) continue;
        ++ran;
        printf("RUNNING: %s\n", cases[i].name);
        run_one(&cases[i]);
    }

    if (ran == 0) {
        printf("no test case matches");
        if (filter != NULL) printf(" `%s`", filter);
        printf("\n");
        return 1;
    }
    printf("%zu case(s) ran, %d failure(s)\n", ran, s1_test_failures);
    return s1_test_failures > 0 ? 1 : 0;
}
