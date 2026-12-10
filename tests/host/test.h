/*
 * test.h — minimal single-header unit test harness for host-side tests.
 * No dependencies beyond libc; every test binary prints PASS/FAIL per case
 * and exits non-zero if any check failed.
 */
#pragma once
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>

static int t_failed_checks = 0;
static int t_cases = 0;
static int t_failed_cases = 0;
static int t_case_failed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("    %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
        t_failed_checks++; t_case_failed = 1; \
    } } while (0)

#define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    if (_a != _b) { \
        printf("    %s:%d: %s == %s failed (%lld != %lld, 0x%llX != 0x%llX)\n", \
               __FILE__, __LINE__, #a, #b, _a, _b, \
               (unsigned long long)_a, (unsigned long long)_b); \
        t_failed_checks++; t_case_failed = 1; \
    } } while (0)

#define CHECK_STR(a, b) do { \
    const char *_a = (a), *_b = (b); \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        printf("    %s:%d: %s == \"%s\" failed (got \"%s\")\n", \
               __FILE__, __LINE__, #a, _b ? _b : "(null)", _a ? _a : "(null)"); \
        t_failed_checks++; t_case_failed = 1; \
    } } while (0)

#define CHECK_MEM(a, b, n) do { \
    if (memcmp((a), (b), (n)) != 0) { \
        printf("    %s:%d: memcmp(%s, %s, %s) failed\n", \
               __FILE__, __LINE__, #a, #b, #n); \
        t_failed_checks++; t_case_failed = 1; \
    } } while (0)

/* Every case runs in a forked child: driver static state starts clean, and a
 * crash (ASan/UBSan abort) or a hang (>T_TIMEOUT_S) fails only that case. */
#include <sys/wait.h>
#include <unistd.h>
#ifndef T_TIMEOUT_S
#define T_TIMEOUT_S 5
#endif
static void t_run(void (*fn)(void), const char *name)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(T_TIMEOUT_S);
        t_case_failed = 0;
        fn();
        fflush(stdout);
        _exit(t_case_failed ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    int failed = !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    t_cases++;
    if (failed) t_failed_cases++;
    const char *why = "";
    if (WIFSIGNALED(st)) why = WTERMSIG(st) == SIGALRM ? " (timeout: endless loop?)" : " (crashed)";
    else if (WIFEXITED(st) && WEXITSTATUS(st) > 1) why = " (sanitizer error)";
    printf("%s %s%s\n", failed ? "FAIL" : "PASS", name, why);
    fflush(stdout);
}
#define RUN(fn) t_run(fn, #fn)

#define TEST_MAIN_END() do { \
    printf("== %d/%d passed ==\n", t_cases - t_failed_cases, t_cases); \
    return t_failed_cases ? 1 : 0; \
} while (0)
