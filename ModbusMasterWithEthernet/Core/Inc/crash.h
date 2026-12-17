/*
 * crash.h — what stopped the firmware, kept across the reset.
 *
 * A fault, a FreeRTOS assert, a stack overflow or Error_Handler() writes a
 * short record into RTC backup registers 1-4 (they keep their contents across
 * a reset; the bootloader uses only register 0), prints one line on the UART
 * and resets. At the next start main() reports it, which also goes to syslog:
 *
 *   [BOOT] Crash E1 pc 0x0800A1C4 lr 0x08009F31 cfsr 0x00008200
 *
 * The numbers instead of texts save flash. What they mean:
 *
 *   E1 HardFault    E2 MemManage    E3 BusFault    E4 UsageFault    E5 NMI
 *       pc: the instruction that faulted; lr: its caller (roughly);
 *       cfsr: SCB->CFSR (ARMv7-M: bit 15 BFARVALID, 9 PRECISERR, 16 UNDEFINSTR,
 *       17 INVSTATE, 25 DIVBYZERO ...)
 *   E6 FreeRTOS configASSERT    pc: the failing configASSERT
 *   E7 Stack overflow           task: first 4 letters of the task's name
 *   E8 Error_Handler()          pc: the call of Error_Handler
 *
 * An lwIP assert does not stop the firmware (lwIP goes on as before); it
 * prints "[LWIP] Assert at 0x..." (cc.h) right away.
 *
 * Which line of source an address is: tools/where.py <elf> <address>, with
 * the ELF of that firmware version (docs/build-and-test-automation.md).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define CRASH_MAGIC  0xC2A50000u        /* register 1 = CRASH_MAGIC | code */

typedef enum {
    CRASH_HARDFAULT = 1,
    CRASH_MEMMANAGE,
    CRASH_BUSFAULT,
    CRASH_USAGEFAULT,
    CRASH_NMI,
    CRASH_RTOS_ASSERT,
    CRASH_STACK_OVERFLOW,
    CRASH_ERROR_HANDLER,
} CrashCode;

/* The report line for a record (tag = register 1), without "\r\n", NUL
 * terminated. 0 if tag is not a record. No printf: usable in a fault. */
int crash_format(char *out, size_t size, const char *prefix,
                 uint32_t tag, uint32_t pc, uint32_t lr, uint32_t cfsr);

/* Target only. */
/* Record, print "[CRASH] ..." on the UART, reset. */
void crash_stop(CrashCode code, uint32_t pc, uint32_t lr) __attribute__((noreturn));
/* From a fault handler: finds the exception frame (MSP or PSP) for pc/lr. */
void crash_fault(CrashCode code, uint32_t exc_return, const uint32_t *sp) __attribute__((noreturn));
/* At start: report and clear a record. Writes the line into out (for the UART
 * and the log), returns its length, 0 if there was none. */
int crash_take(char *out, size_t size);

/* In a fault handler, before anything else: LR still holds EXC_RETURN. */
#define CRASH_FAULT(code) do {                                              \
        uint32_t exc_, msp_, psp_;                                          \
        __asm volatile ("mov %0, lr\n\tmrs %1, msp\n\tmrs %2, psp"          \
                        : "=r"(exc_), "=r"(msp_), "=r"(psp_));              \
        crash_fault((code), exc_, (const uint32_t *)((exc_ & 4u) ? psp_ : msp_)); \
    } while (0)
