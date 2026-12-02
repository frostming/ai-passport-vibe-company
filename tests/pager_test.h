// tests/pager_test.h —— Alma 传呼机 host tests 的最小断言工具（无第三方依赖）。
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pager_failures;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
            g_pager_failures++;                                                        \
        }                                                                              \
    } while (0)

#define CHECK_STR(actual, expected)                                                    \
    do {                                                                               \
        const char *a_ = (actual);                                                     \
        const char *e_ = (expected);                                                   \
        if (a_ == NULL || strcmp(a_, e_) != 0) {                                       \
            fprintf(stderr, "%s:%d: expected \"%s\" got \"%s\"\n", __FILE__, __LINE__, \
                    e_, a_ ? a_ : "(null)");                                           \
            g_pager_failures++;                                                        \
        }                                                                              \
    } while (0)

#define CHECK_INT(actual, expected)                                                    \
    do {                                                                               \
        long long a_ = (long long)(actual);                                            \
        long long e_ = (long long)(expected);                                          \
        if (a_ != e_) {                                                                \
            fprintf(stderr, "%s:%d: expected %lld got %lld (%s)\n", __FILE__, __LINE__,\
                    e_, a_, #actual);                                                  \
            g_pager_failures++;                                                        \
        }                                                                              \
    } while (0)

#define PAGER_TEST_DONE(name)                                                          \
    do {                                                                               \
        if (g_pager_failures) {                                                        \
            fprintf(stderr, "%s: %d failure(s)\n", name, g_pager_failures);            \
            return 1;                                                                  \
        }                                                                              \
        printf("%s: PASS\n", name);                                                    \
        return 0;                                                                      \
    } while (0)
