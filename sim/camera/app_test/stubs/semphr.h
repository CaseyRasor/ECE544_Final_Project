/* FreeRTOS semaphore stand-in (app unit test only, final_application). */
#ifndef SEMPHR_H
#define SEMPHR_H

#include "queue.h"

typedef QueueHandle_t SemaphoreHandle_t;
SemaphoreHandle_t sim_sem_create(int kind);
BaseType_t sim_sem_take(SemaphoreHandle_t s, TickType_t wait, int recursive);
BaseType_t sim_sem_give(SemaphoreHandle_t s, int recursive);
BaseType_t sim_sem_give_isr(SemaphoreHandle_t s, BaseType_t *woken);
#define xSemaphoreCreateBinary()          sim_sem_create(0)
#define xSemaphoreCreateMutex()           sim_sem_create(1)
#define xSemaphoreCreateRecursiveMutex()  sim_sem_create(2)
#define xSemaphoreTake(s, w)              sim_sem_take((s), (w), 0)
#define xSemaphoreTakeRecursive(s, w)     sim_sem_take((s), (w), 1)
#define xSemaphoreGive(s)                 sim_sem_give((s), 0)
#define xSemaphoreGiveRecursive(s)        sim_sem_give((s), 1)
#define xSemaphoreGiveFromISR(s, w)       sim_sem_give_isr((s), (w))

#endif
