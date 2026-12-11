/**
  * stm32_lock_user.h -- newlib lock strategy 1 (user defined) for this project.
  *
  * Why not ST's strategy 2: it takes every newlib lock with __disable_irq().
  * printf() holds the stdout lock for the whole call, and our __io_putchar
  * sends each character with a blocking HAL_UART_Transmit at 115200 Bd, so a
  * 100-character log line kept ALL interrupts off for ~9 ms. The Modbus USART
  * has to read each received byte within one character time (87 us), so any
  * log line printed by another task while a reply was arriving overran the
  * USART -- seen as "usart err 0x8" on the first poll after every boot, when
  * the network task logs the most.
  *
  * Here, in a running task, a lock suspends the scheduler instead
  * (vTaskSuspendAll): no other task can enter newlib meanwhile, but interrupts
  * keep running. In an interrupt or before the scheduler starts, it falls back
  * to strategy 2 (PRIMASK) -- there is nothing to suspend there.
  *
  * Included by stm32_lock.h with STM32_THREAD_SAFE_STRATEGY=1.
  */
#ifndef __STM32_LOCK_USER_H__
#define __STM32_LOCK_USER_H__

#ifndef STM32_LOCK_API
#error stm32_lock_user.h must only be included from stm32_lock.h
#endif

#include <FreeRTOS.h>
#include <task.h>

#define LOCKING_DATA_INIT { 0, 0 }

typedef struct
{
  uint8_t flag;    /**< PRIMASK.PM at nesting level 0 (interrupt/pre-scheduler path) */
  uint8_t counter; /**< nesting level of the PRIMASK path */
} LockingData_t;

/** true when the lock must not touch the scheduler: in an ISR, or before it runs */
static inline int stm32_lock_use_primask(void)
{
  return (__get_IPSR() != 0U) ||
         (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED);
}

static inline void stm32_lock_init(LockingData_t *lock)
{
  STM32_LOCK_BLOCK_IF_NULL_ARGUMENT(lock);
  lock->flag = 0;
  lock->counter = 0;
}

static inline void stm32_lock_acquire(LockingData_t *lock)
{
  STM32_LOCK_BLOCK_IF_NULL_ARGUMENT(lock);
  if (!stm32_lock_use_primask())
  {
    vTaskSuspendAll();   /* nests; interrupts stay enabled */
    return;
  }
  uint8_t flag = (uint8_t)(__get_PRIMASK() & 0x1);
  __disable_irq();
  __DSB();
  __ISB();
  if (lock->counter == 0)
  {
    lock->flag = flag;
  }
  else if (lock->counter == UINT8_MAX)
  {
    STM32_LOCK_BLOCK();
  }
  lock->counter++;
}

static inline void stm32_lock_release(LockingData_t *lock)
{
  STM32_LOCK_BLOCK_IF_NULL_ARGUMENT(lock);
  if (!stm32_lock_use_primask())
  {
    (void)xTaskResumeAll();
    return;
  }
  if (lock->counter == 0)
  {
    STM32_LOCK_BLOCK();
  }
  lock->counter--;
  if (lock->counter == 0 && lock->flag == 0)
  {
    __enable_irq();
  }
}

#endif /* __STM32_LOCK_USER_H__ */
