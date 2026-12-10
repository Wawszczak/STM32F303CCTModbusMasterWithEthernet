/* Host stub of CMSIS-RTOS2: single-threaded, primitives always succeed. */
#pragma once
#include <stdint.h>
typedef void *osSemaphoreId_t;
typedef void *osMutexId_t;
typedef struct { const char *name; } osSemaphoreAttr_t;
typedef struct { const char *name; } osMutexAttr_t;
typedef enum { osOK = 0, osErrorTimeout = -2 } osStatus_t;
#define osWaitForever 0xFFFFFFFFu
osSemaphoreId_t osSemaphoreNew(uint32_t max, uint32_t init, const osSemaphoreAttr_t *a);
osStatus_t osSemaphoreAcquire(osSemaphoreId_t s, uint32_t timeout);
osStatus_t osSemaphoreRelease(osSemaphoreId_t s);
osMutexId_t osMutexNew(const osMutexAttr_t *a);
osStatus_t osMutexAcquire(osMutexId_t m, uint32_t timeout);
osStatus_t osMutexRelease(osMutexId_t m);
uint32_t osKernelGetTickCount(void);
