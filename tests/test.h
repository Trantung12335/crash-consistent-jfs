/* Minimal test harness: each tests/test_*.c is its own binary. */
#ifndef TEST_H
#define TEST_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int t_fail, t_checks;

#define CHECK(c) do { t_checks++; if (!(c)) { t_fail++; \
    fprintf(stderr, "  %s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); t_checks++; \
    if (_a != _b) { t_fail++; fprintf(stderr, "  %s:%d: %s == %lld, expected %s == %lld\n", \
    __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

#define RUN(fn) do { int _f = t_fail; fn(); printf("%s %s\n", t_fail == _f ? "PASS" : "FAIL", #fn); } while (0)

#define TEST_EXIT() do { printf("%d checks, %d failed\n", t_checks, t_fail); return t_fail ? 1 : 0; } while (0)

/* Scratch file path under build/tmp (created by make). */
static inline const char *tpath(const char *name) {
    static char buf[8][256]; static int i;
    i = (i + 1) % 8;
    snprintf(buf[i], sizeof buf[i], "build/tmp/%d_%s", (int)getpid(), name);
    return buf[i];
}
#endif
