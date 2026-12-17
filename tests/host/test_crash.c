/*
 * Host tests for Core/Src/crash.c: the crash report line (crash.h).
 */
#include "test.h"
#include "crash.h"
#include <string.h>

static void faults_show_pc_lr_cfsr(void)
{
    char out[96];
    int n = crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_HARDFAULT,
                         0x0800A1C4u, 0x08009F31u, 0x00008200u);
    CHECK_STR(out, "[BOOT] Crash E1 pc 0x0800A1C4 lr 0x08009F31 cfsr 0x00008200");
    CHECK_EQ(n, (int)strlen(out));
    crash_format(out, sizeof out, "[CRASH]", CRASH_MAGIC | CRASH_NMI, 0, 0xFFFFFFFFu, 1u);
    CHECK_STR(out, "[CRASH] E5 pc 0x00000000 lr 0xFFFFFFFF cfsr 0x00000001");
}

static void asserts_show_pc_only(void)
{
    char out[96];
    crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_RTOS_ASSERT, 0x08004000u, 7u, 9u);
    CHECK_STR(out, "[BOOT] Crash E6 pc 0x08004000");
    crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_ERROR_HANDLER, 0x08004002u, 0, 0);
    CHECK_STR(out, "[BOOT] Crash E8 pc 0x08004002");
}

static void stack_overflow_shows_the_task(void)
{
    char out[96];
    /* "modbus": first 4 letters, little-endian */
    uint32_t name = 'm' | ('o' << 8) | ('d' << 16) | ((uint32_t)'b' << 24);
    crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_STACK_OVERFLOW, 0, name, 0);
    CHECK_STR(out, "[BOOT] Crash E7 task modb");
    /* a short name ends at its NUL; a non-printable byte shows as '?' */
    crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_STACK_OVERFLOW, 0, 'n' | ('e' << 8) | (1u << 16), 0);
    CHECK_STR(out, "[BOOT] Crash E7 task ne?");
    crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_STACK_OVERFLOW, 0, 'I' | ('D' << 8), 0);
    CHECK_STR(out, "[BOOT] Crash E7 task ID");
}

static void no_record_no_line(void)
{
    char out[96] = "x";
    CHECK_EQ(crash_format(out, sizeof out, "[BOOT] Crash", 0, 1, 2, 3), 0);
    CHECK_STR(out, "");
    /* power-on garbage, a foreign magic, codes out of range */
    CHECK_EQ(crash_format(out, sizeof out, "p", 0xB0070001u, 1, 2, 3), 0);
    CHECK_EQ(crash_format(out, sizeof out, "p", CRASH_MAGIC, 1, 2, 3), 0);
    CHECK_EQ(crash_format(out, sizeof out, "p", CRASH_MAGIC | 9u, 1, 2, 3), 0);
    CHECK_EQ(crash_format(out, 0, "p", CRASH_MAGIC | 1u, 1, 2, 3), 0);
}

static void small_buffer_is_cut_and_terminated(void)
{
    char out[20];
    int n = crash_format(out, sizeof out, "[BOOT] Crash", CRASH_MAGIC | CRASH_BUSFAULT, 1, 2, 3);
    CHECK_EQ(n, (int)strlen(out));
    CHECK(n < (int)sizeof out);
    CHECK(strncmp(out, "[BOOT] Crash E3 pc 0x00000001", (size_t)n) == 0);
}

int main(void)
{
    RUN(faults_show_pc_lr_cfsr);
    RUN(asserts_show_pc_only);
    RUN(stack_overflow_shows_the_task);
    RUN(no_record_no_line);
    RUN(small_buffer_is_cut_and_terminated);
    TEST_MAIN_END();
}
