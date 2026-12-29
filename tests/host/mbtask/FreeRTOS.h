/* Host stand-ins for test_mbtask.c: just what ModbusTask.c uses of FreeRTOS.
 * One task, simulated time (1 tick = 1 ms); the behaviour is in test_mbtask.c. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t TickType_t;
typedef int      BaseType_t;
typedef uint32_t StackType_t;
typedef struct { int unused; } StaticTask_t;
typedef StaticTask_t *TaskHandle_t;
typedef struct { uint8_t *buf; uint32_t size, len, item, head; } StaticQueue_t;
typedef StaticQueue_t *QueueHandle_t;

#define pdTRUE   1
#define pdFALSE  0
#define pdMS_TO_TICKS(x)     ((TickType_t)(x))
#define portTICK_PERIOD_MS   1u
#define configTICK_RATE_HZ   1000u
#define tskIDLE_PRIORITY     0u
#define portYIELD_FROM_ISR(x) ((void)(x))
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL()  ((void)0)

TickType_t xTaskGetTickCount(void);
#define xTaskGetTickCountFromISR xTaskGetTickCount
void     vTaskDelay(TickType_t t);
void     vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *woken);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait);
TaskHandle_t xTaskCreateStatic(void (*fn)(void *), const char *name, uint32_t depth, void *arg,
                               uint32_t prio, StackType_t *stack, StaticTask_t *tcb);
static inline uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t t) { (void)t; return 100; }
static inline size_t xPortGetFreeHeapSize(void) { return 1120; }
static inline size_t xPortGetMinimumEverFreeHeapSize(void) { return 912; }

QueueHandle_t xQueueCreateStatic(uint32_t len, uint32_t item, uint8_t *buf, StaticQueue_t *q);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
BaseType_t xQueuePeek(QueueHandle_t q, void *item, TickType_t wait);
