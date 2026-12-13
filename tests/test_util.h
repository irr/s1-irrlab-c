// test_util.h — the small stand-in for doctest the C++ tests used: register a
// case, count the failed expectations, and pick cases by name glob. Grouping
// works the way doctest's did: cases are named "<area>: <subject>" and
// --test-case=<glob> selects them.
//
// TEST_CASE expands to a function whose name is built from __LINE__, so the
// invocation must stay on one physical line.
#ifndef S1_TEST_UTIL_H
#define S1_TEST_UTIL_H

#include <stdbool.h>
#include <stddef.h>

// Register a case. Called from a constructor, before main.
void s1_test_register(const char *name, void (*fn)(void));

// Parse the arguments and run the matching cases. Returns the exit code.
int s1_test_main(int argc, char **argv);

// Expectations that failed so far in this run.
extern int s1_test_failures;

// Report one expectation. Returns false when the case must stop (REQUIRE).
bool s1_test_report(const char *file, int line, const char *expr, bool ok, bool stop_case);

// Recorded next to the failures of the case running now, and printed with them.
void s1_test_capture(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define CHECK(expr) s1_test_report(__FILE__, __LINE__, #expr, !!(expr), false)

#define REQUIRE(expr)                                                           \
    do {                                                                        \
        if (!s1_test_report(__FILE__, __LINE__, #expr, !!(expr), true)) return; \
    } while (0)

#define REQUIRE_FALSE(expr)                                                             \
    do {                                                                                \
        if (!s1_test_report(__FILE__, __LINE__, "!(" #expr ")", !(expr), true)) return; \
    } while (0)

#define CAPTURE(...) s1_test_capture(__VA_ARGS__)

// Paste two tokens, expanding __LINE__ first.
#define S1_TEST_PASTE(a, b) a##b
#define S1_TEST_JOIN(a, b) S1_TEST_PASTE(a, b)

#define TEST_CASE(name)                                                                  \
    static void S1_TEST_JOIN(s1_test_body_, __LINE__)(void);                             \
    static void S1_TEST_JOIN(s1_test_reg_, __LINE__)(void) __attribute__((constructor)); \
    static void S1_TEST_JOIN(s1_test_reg_, __LINE__)(void) {                             \
        s1_test_register(name, S1_TEST_JOIN(s1_test_body_, __LINE__));                   \
    }                                                                                    \
    static void S1_TEST_JOIN(s1_test_body_, __LINE__)(void)

#endif  // S1_TEST_UTIL_H
