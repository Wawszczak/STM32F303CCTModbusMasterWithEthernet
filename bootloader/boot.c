/*
 * boot.c — bootloader at 0x08000000 (4 KB, see fw_image.h for the layout).
 *
 * On every start: if slot B holds a pending, checked update, copy it into
 * slot A (fw_image.c, fwi_apply), then start the application in slot A.
 * No network, no HAL, no interrupts, no RAM variables: registers only, at
 * the 8 MHz HSI the chip starts with. Messages go to USART2 (the rear port,
 * 115200 8N1) only when there is something to say.
 *
 * The SP706 supervisor resets the board unless PB5 changes at least every
 * 1.6 s: it is toggled between all slow steps (kick). A fault here ends in
 * that reset, and the next start tries again.
 *
 * Built by tools/build-boot.ps1; flashed once with ST-LINK (it does not
 * update itself).
 */
#include "stm32f303xc.h"
#include "fw_image.h"

extern uint32_t _estack;
void Reset_Handler(void);
static void Hang(void) { for (;;) { } }   /* the SP706 resets us */

__attribute__((section(".isr_vector"), used))
static const void *const vectors[16] = {
    &_estack, (void *)Reset_Handler, (void *)Hang, (void *)Hang, (void *)Hang,
    (void *)Hang, (void *)Hang, 0, 0, 0, 0, (void *)Hang, (void *)Hang, 0,
    (void *)Hang, (void *)Hang,
};

/* GCC may turn loops and struct copies into these calls. */
void *memcpy(void *d, const void *s, unsigned n)
{
    uint8_t *a = d; const uint8_t *b = s;
    while (n--) *a++ = *b++;
    return d;
}
void *memset(void *d, int c, unsigned n)
{
    uint8_t *a = d;
    while (n--) *a++ = (uint8_t)c;
    return d;
}

/* ------------------------------------------------------------ board I/O */

static void kick(void *ctx)
{
    (void)ctx;
    GPIOB->ODR ^= 1u << 5;          /* SP706 WDI */
    GPIOA->ODR ^= 1u << 7;          /* green LED: flickers while copying */
}

static void io_init(void)
{
    RCC->AHBENR  |= RCC_AHBENR_GPIOAEN | RCC_AHBENR_GPIOBEN;
    RCC->APB1ENR |= RCC_APB1ENR_USART2EN;
    GPIOB->MODER = (GPIOB->MODER & ~(3u << 10)) | (1u << 10);          /* PB5 out */
    GPIOA->MODER = (GPIOA->MODER & ~((3u << 14) | (3u << 4))) |
                   (1u << 14) | (2u << 4);                             /* PA7 out, PA2 AF */
    GPIOA->AFR[0] = (GPIOA->AFR[0] & ~(0xFu << 8)) | (7u << 8);        /* PA2 = USART2_TX */
    USART2->BRR = (8000000u + 57600u) / 115200u;
    USART2->CR1 = USART_CR1_TE | USART_CR1_UE;
}

static void say(const char *s)
{
    while (*s) {
        while (!(USART2->ISR & USART_ISR_TXE)) { }
        USART2->TDR = (uint8_t)*s++;
    }
    while (!(USART2->ISR & USART_ISR_TC)) { }
}

/* What happened, for the application's log (fw_image.h, FWI_BKP_MAGIC). */
static void tell_app(FwiApply r)
{
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;
    RTC->BKP0R = FWI_BKP_MAGIC | (uint32_t)r;
    PWR->CR &= ~PWR_CR_DBP;
}

static void io_off(void)
{
    USART2->CR1 = 0;
    RCC->APB1ENR &= ~RCC_APB1ENR_USART2EN;
}

/* ---------------------------------------------------------------- flash */

static int flash_wait(void)
{
    while (FLASH->SR & FLASH_SR_BSY) { }
    uint32_t sr = FLASH->SR;
    FLASH->SR = FLASH_SR_EOP | FLASH_SR_PGERR | FLASH_SR_WRPERR;
    return (sr & (FLASH_SR_PGERR | FLASH_SR_WRPERR)) ? -1 : 0;
}

static int erase_page(void *ctx, uint32_t addr)
{
    (void)ctx;
    if (addr < FWI_APP_ADDR || addr >= FWI_FLASH_BASE + FWI_FLASH_SIZE) return -1;  /* never itself */
    FLASH->CR |= FLASH_CR_PER;
    FLASH->AR = addr;
    FLASH->CR |= FLASH_CR_STRT;
    int r = flash_wait();
    FLASH->CR &= ~FLASH_CR_PER;
    return r;
}

static int program(void *ctx, uint32_t addr, const uint8_t *d, uint32_t n)
{
    (void)ctx;
    if (addr < FWI_APP_ADDR) return -1;
    int r = 0;
    FLASH->CR |= FLASH_CR_PG;
    for (uint32_t i = 0; i < n && r == 0; i += 2) {
        uint16_t v = (uint16_t)(d[i] | d[i + 1] << 8);
        *(volatile uint16_t *)(addr + i) = v;
        r = flash_wait();
        if (*(volatile uint16_t *)(addr + i) != v) r = -1;
    }
    FLASH->CR &= ~FLASH_CR_PG;
    return r;
}

static const uint8_t *read(void *ctx, uint32_t addr, uint32_t len)
{
    (void)ctx; (void)len;
    return (const uint8_t *)addr;
}

/* --------------------------------------------------------------- start */

static void start_app(void)
{
    uint32_t sp = *(const volatile uint32_t *)FWI_APP_ADDR;
    uint32_t pc = *(const volatile uint32_t *)(FWI_APP_ADDR + 4u);
    io_off();
    SCB->VTOR = FWI_APP_ADDR;
    __DSB(); __ISB();
    __set_MSP(sp);
    ((void (*)(void))pc)();
}

void Reset_Handler(void)
{
    io_init();
    kick(0);
    const FwiFlashOps ops = { erase_page, program, read, kick, 0 };

    const FwHeader *h = (const FwHeader *)FWI_DL_ADDR;
    if (fwi_check_header(h) == 0 && h->applied == FWI_PENDING) {
        say("\r\n[BOOT] Installing update ");
        say(h->version);
        say(" ...\r\n");
        FLASH->KEYR = FLASH_KEY1;
        FLASH->KEYR = FLASH_KEY2;
        FwiApply r = fwi_apply(&ops);
        FLASH->CR |= FLASH_CR_LOCK;
        tell_app(r);
        if (r == FWI_COPIED) {
            say("[BOOT] Update installed\r\n");
        } else if (r == FWI_BAD_DOWNLOAD) {
            say("[BOOT] Update in slot B fails its check: not installed, starting the old firmware\r\n");
        } else {
            /* slot A is half written: try again from the next start */
            say("[BOOT] Slot A does not verify after copying: retrying after a reset\r\n");
            SCB->AIRCR = (0x5FAu << SCB_AIRCR_VECTKEY_Pos) | SCB_AIRCR_SYSRESETREQ_Msk;
            Hang();
        }
    }

    if (fwi_app_present(&ops)) start_app();

    say("\r\n[BOOT] No application in slot A (0x08001000): flash one with ST-LINK\r\n");
    for (;;) {                       /* stay here, fed, so ST-LINK connects easily */
        for (volatile uint32_t i = 0; i < 400000u; i++) { }
        kick(0);
    }
}
