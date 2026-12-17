/*
 * crash.c — crash record across a reset (crash.h).
 */
#include "crash.h"

static size_t put_str(char *out, size_t size, size_t n, const char *s)
{
    while (*s && n + 1u < size) out[n++] = *s++;
    return n;
}

static size_t put_hex(char *out, size_t size, size_t n, uint32_t v)
{
    static const char digits[] = "0123456789ABCDEF";
    n = put_str(out, size, n, "0x");
    for (int shift = 28; shift >= 0; shift -= 4)
        if (n + 1u < size) out[n++] = digits[(v >> shift) & 0xFu];
    return n;
}

int crash_format(char *out, size_t size, const char *prefix,
                 uint32_t tag, uint32_t pc, uint32_t lr, uint32_t cfsr)
{
    if (size == 0u) return 0;
    out[0] = '\0';
    uint32_t code = tag & 0xFFFFu;
    if ((tag & 0xFFFF0000u) != CRASH_MAGIC || code < CRASH_HARDFAULT || code > CRASH_ERROR_HANDLER)
        return 0;
    size_t n = put_str(out, size, 0, prefix);
    n = put_str(out, size, n, " E");
    if (n + 1u < size) out[n++] = (char)('0' + code);
    if (code == CRASH_STACK_OVERFLOW) {
        n = put_str(out, size, n, " task ");
        for (int i = 0; i < 4; i++) {
            char c = (char)(lr >> (8 * i));
            if (c == '\0') break;
            if (n + 1u < size) out[n++] = (c >= 0x20 && c < 0x7F) ? c : '?';
        }
    } else {
        n = put_str(out, size, n, " pc ");
        n = put_hex(out, size, n, pc);
        if (code <= CRASH_NMI) {
            n = put_str(out, size, n, " lr ");
            n = put_hex(out, size, n, lr);
            n = put_str(out, size, n, " cfsr ");
            n = put_hex(out, size, n, cfsr);
        }
    }
    out[n] = '\0';
    return (int)n;
}

#ifndef CRASH_HOST_TEST
#include "stm32f3xx_hal.h"

extern UART_HandleTypeDef huart2;

void crash_stop(CrashCode code, uint32_t pc, uint32_t lr)
{
    __disable_irq();
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    (void)RCC->APB1ENR;
    PWR->CR |= PWR_CR_DBP;                      /* backup domain writable */
    const uint32_t cfsr = SCB->CFSR;
    RTC->BKP2R = pc;
    RTC->BKP3R = lr;
    RTC->BKP4R = cfsr;
    RTC->BKP1R = CRASH_MAGIC | (uint32_t)code;  /* last: the record is complete */
    char line[72];
    int n = crash_format(line, sizeof line - 2u, "\r\n[CRASH]", RTC->BKP1R, pc, lr, cfsr);
    line[n++] = '\r';
    line[n++] = '\n';
    HAL_UART_Transmit(&huart2, (uint8_t *)line, (uint16_t)n, 100);
    NVIC_SystemReset();
    for (;;) {}
}

static int in_flash(uint32_t a) { return a >= 0x08000000u && a < 0x08040000u; }

void crash_fault(CrashCode code, uint32_t exc_return, const uint32_t *sp)
{
    (void)exc_return;
    /* The frame is r0 r1 r2 r3 r12 lr pc xPSR. On the MSP the handler may have
     * pushed a few words before CRASH_FAULT ran: look for a frame whose pc is
     * in flash and whose xPSR has the Thumb bit. */
    for (unsigned i = 0; i < 8u; i++) {
        const uint32_t *f = sp + i;
        if ((f[7] & (1u << 24)) && in_flash(f[6])) crash_stop(code, f[6], f[5]);
    }
    crash_stop(code, 0u, 0u);
}

int crash_take(char *out, size_t size)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    uint32_t tag = RTC->BKP1R;
    int n = crash_format(out, size, "[BOOT] Crash", tag, RTC->BKP2R, RTC->BKP3R, RTC->BKP4R);
    if (tag != 0u) {
        HAL_PWR_EnableBkUpAccess();
        RTC->BKP1R = 0u;
        HAL_PWR_DisableBkUpAccess();
    }
    return n;
}
#endif
