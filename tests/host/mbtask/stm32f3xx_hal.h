/* Host stand-ins for test_mbtask.c: just what ModbusTask.c uses of the HAL.
 * The other end of the UART (the Modbus modules) is in test_mbtask.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef enum { HAL_OK = 0, HAL_ERROR } HAL_StatusTypeDef;
typedef struct { uint32_t ISR; } USART_TypeDef;
typedef struct { uint32_t BaudRate, WordLength, Parity, StopBits; } UART_InitTypeDef;
typedef struct {
    USART_TypeDef *Instance;
    UART_InitTypeDef Init;
    uint32_t ErrorCode, RxState;
    uint16_t RxXferSize, RxXferCount;
} UART_HandleTypeDef;
typedef struct { uint32_t Pin, Mode, Pull, Speed, Alternate; } GPIO_InitTypeDef;
typedef struct { uint32_t CYCCNT, CTRL; } DWT_Type;
typedef struct { uint32_t DEMCR; } CoreDebug_Type;

enum { UART_WORDLENGTH_8B, UART_WORDLENGTH_9B, UART_PARITY_NONE, UART_PARITY_EVEN, UART_PARITY_ODD,
       UART_STOPBITS_1, UART_STOPBITS_2, UART_DE_POLARITY_HIGH, GPIO_MODE_AF_PP, GPIO_PULLDOWN,
       GPIO_SPEED_FREQ_HIGH, GPIO_AF7_USART1, HAL_UART_STATE_BUSY_RX, UART_RXDATA_FLUSH_REQUEST };
#define UART_CLEAR_OREF  1u
#define UART_CLEAR_NEF   2u
#define UART_CLEAR_FEF   4u
#define UART_CLEAR_IDLEF 8u
#define HAL_UART_ERROR_NE 2u
#define GPIOA            NULL
#define GPIO_PIN_12      0x1000u
#define CoreDebug_DEMCR_TRCENA_Msk 1u
#define DWT_CTRL_CYCCNTENA_Msk     1u
#define __HAL_UART_SEND_REQ(h, r)   ((void)(h))
#define __HAL_UART_CLEAR_FLAG(h, f) ((void)(h))
#define SystemCoreClock 72000000u

DWT_Type *sim_dwt(void);            /* reading the cycle counter lets time pass */
extern CoreDebug_Type sim_core_debug;
#define DWT       (sim_dwt())
#define CoreDebug (&sim_core_debug)

static inline void HAL_GPIO_Init(void *port, GPIO_InitTypeDef *g) { (void)port; (void)g; }
static inline HAL_StatusTypeDef HAL_UART_Abort(UART_HandleTypeDef *h) { (void)h; return HAL_OK; }
static inline HAL_StatusTypeDef HAL_RS485Ex_Init(UART_HandleTypeDef *h, uint32_t pol, uint32_t a, uint32_t d)
{ (void)h; (void)pol; (void)a; (void)d; return HAL_OK; }
HAL_StatusTypeDef HAL_UART_Transmit_IT(UART_HandleTypeDef *h, uint8_t *tx, uint16_t n);
HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_IT(UART_HandleTypeDef *h, uint8_t *rx, uint16_t n);
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *h);
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *h, uint16_t size);
void HAL_UART_ErrorCallback(UART_HandleTypeDef *h);
