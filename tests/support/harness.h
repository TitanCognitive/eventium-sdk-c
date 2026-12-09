/*
 * A minimal test harness.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * No framework, because adding one would make a dependency-free library build
 * depend on something to test itself, and every candidate wants a different
 * build system on Windows. This is 80 lines and runs identically everywhere.
 *
 * A check records a failure and keeps going, so one run reports every broken
 * expectation rather than only the first.
 */

#ifndef EVENTIUM_TEST_HARNESS_H
#define EVENTIUM_TEST_HARNESS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*ev_test_fn)(void);

typedef struct {
    const char *name;
    ev_test_fn fn;
} ev_test_case;

/* Defined by EV_TEST_MAIN. */
extern int ev_test_failures;
extern int ev_test_checks;
extern const char *ev_test_current;

#define EV_FAIL(...)                                                           \
    do {                                                                       \
        printf("  FAIL %s:%d in %s\n        ", __FILE__, __LINE__,             \
               ev_test_current);                                               \
        printf(__VA_ARGS__);                                                   \
        printf("\n");                                                          \
        /* Flushed, so a crash later in the test cannot swallow the failure   \
         * that explains it. */                                               \
        fflush(stdout);                                                        \
        ev_test_failures++;                                                    \
    } while (0)

#define EV_CHECK(condition)                                                    \
    do {                                                                       \
        ev_test_checks++;                                                       \
        if (!(condition)) {                                                     \
            EV_FAIL("expected: %s", #condition);                               \
        }                                                                       \
    } while (0)

#define EV_CHECK_MSG(condition, ...)                                           \
    do {                                                                       \
        ev_test_checks++;                                                       \
        if (!(condition)) {                                                     \
            EV_FAIL(__VA_ARGS__);                                              \
        }                                                                       \
    } while (0)

#define EV_CHECK_INT(actual, expected)                                         \
    do {                                                                       \
        ev_test_checks++;                                                       \
        long long ev_a = (long long)(actual);                                  \
        long long ev_e = (long long)(expected);                                \
        if (ev_a != ev_e) {                                                     \
            EV_FAIL("%s: expected %lld, got %lld", #actual, ev_e, ev_a);       \
        }                                                                       \
    } while (0)

#define EV_CHECK_STR(actual, expected)                                         \
    do {                                                                       \
        ev_test_checks++;                                                       \
        const char *ev_a = (actual);                                           \
        const char *ev_e = (expected);                                         \
        if (!ev_a || !ev_e || strcmp(ev_a, ev_e) != 0) {                        \
            EV_FAIL("%s: expected \"%s\", got \"%s\"", #actual,                \
                    ev_e ? ev_e : "(null)", ev_a ? ev_a : "(null)");           \
        }                                                                       \
    } while (0)

/** Substring match, for messages where only the salient part is pinned. */
#define EV_CHECK_CONTAINS(haystack, needle)                                    \
    do {                                                                       \
        ev_test_checks++;                                                       \
        const char *ev_h = (haystack);                                         \
        const char *ev_n = (needle);                                           \
        if (!ev_h || !ev_n || !strstr(ev_h, ev_n)) {                            \
            EV_FAIL("%s: expected to contain \"%s\", got \"%s\"", #haystack,   \
                    ev_n ? ev_n : "(null)", ev_h ? ev_h : "(null)");           \
        }                                                                       \
    } while (0)

#define EV_TEST_MAIN(cases)                                                    \
    int ev_test_failures = 0;                                                  \
    int ev_test_checks = 0;                                                    \
    const char *ev_test_current = "(none)";                                    \
    int main(void)                                                             \
    {                                                                          \
        /* Line buffered: a crash in a test must not swallow the output of    \
         * the tests that already ran, which is the difference between "one   \
         * test segfaults" and "the binary prints nothing". */                \
        setvbuf(stdout, NULL, _IOLBF, 0);                                      \
        size_t count = sizeof(cases) / sizeof((cases)[0]);                     \
        for (size_t i = 0; i < count; i++) {                                   \
            int before = ev_test_failures;                                     \
            ev_test_current = (cases)[i].name;                                 \
            (cases)[i].fn();                                                   \
            printf("%s %s\n", ev_test_failures == before ? "ok  " : "FAIL",    \
                   (cases)[i].name);                                           \
        }                                                                      \
        printf("\n%d checks, %d failures\n", ev_test_checks, ev_test_failures);\
        return ev_test_failures == 0 ? 0 : 1;                                  \
    }

#endif /* EVENTIUM_TEST_HARNESS_H */
