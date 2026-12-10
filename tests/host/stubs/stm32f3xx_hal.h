/* Host stub of the STM32 HAL: only what ksz8851.c touches. The behaviour
 * behind these functions lives in ksz_mock.c (a register-level KSZ8851 model). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef enum { HAL_OK = 0, HAL_ERROR, HAL_BUSY, HAL_TIMEOUT } HAL_StatusTypeDef;
typedef enum { GPIO_PIN_RESET = 0, GPIO_PIN_SET } GPIO_PinState;
typedef struct { int id; } GPIO_TypeDef;
typedef struct { int id; } SPI_HandleTypeDef;
typedef struct { int id; } IWDG_HandleTypeDef;
typedef enum { EXTI0_IRQn = 6 } IRQn_Type;

extern GPIO_TypeDef stub_gpioa, stub_gpiob;
#define GPIOA (&stub_gpioa)
#define GPIOB (&stub_gpiob)
#define GPIO_PIN_0  0x0001u
#define GPIO_PIN_3  0x0008u
#define GPIO_PIN_7  0x0080u
#define GPIO_PIN_12 0x1000u
#define HAL_MAX_DELAY 0xFFFFFFFFu

void HAL_GPIO_WritePin(GPIO_TypeDef *port, uint16_t pin, GPIO_PinState s);
void HAL_Delay(uint32_t ms);
void HAL_NVIC_EnableIRQ(IRQn_Type irq);
void HAL_NVIC_DisableIRQ(IRQn_Type irq);
HAL_StatusTypeDef HAL_IWDG_Refresh(IWDG_HandleTypeDef *h);
HAL_StatusTypeDef HAL_SPI_Transmit(SPI_HandleTypeDef *h, uint8_t *tx, uint16_t n, uint32_t to);
HAL_StatusTypeDef HAL_SPI_TransmitReceive(SPI_HandleTypeDef *h, uint8_t *tx, uint8_t *rx, uint16_t n, uint32_t to);
HAL_StatusTypeDef HAL_SPI_TransmitReceive_DMA(SPI_HandleTypeDef *h, uint8_t *tx, uint8_t *rx, uint16_t n);
HAL_StatusTypeDef HAL_SPI_Transmit_DMA(SPI_HandleTypeDef *h, uint8_t *tx, uint16_t n);
HAL_StatusTypeDef HAL_SPI_DMAStop(SPI_HandleTypeDef *h);
void HAL_SPI_TxRxCpltCallback(SPI_HandleTypeDef *h);
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *h);
