/* Host stand-in for FreeRTOS task.h (app unit test only). */
#ifndef TASK_H
#define TASK_H
#include "FreeRTOS.h"
TickType_t   xTaskGetTickCount(void);
void         vTaskDelay(TickType_t Ticks);
void         sim_yield(void);
#define      taskYIELD() sim_yield()
uint32_t     ulTaskNotifyTake(BaseType_t Clear, TickType_t Wait);
void         vTaskNotifyGiveFromISR(TaskHandle_t Task, BaseType_t *Woken);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void         vTaskSuspend(TaskHandle_t Task);
BaseType_t   xTaskCreate(TaskFunction_t Fn, const char *Name, uint32_t Stack, void *Arg,
                         UBaseType_t Prio, TaskHandle_t *Handle);
void         vTaskStartScheduler(void);
#endif
