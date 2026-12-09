/* Host stand-in for FreeRTOS task.h (app unit test only). */
#ifndef TASK_H
#define TASK_H
#include "FreeRTOS.h"
TickType_t   xTaskGetTickCount(void);
void         vTaskDelay(TickType_t Ticks);
void         sim_yield(void);
#define      taskYIELD() sim_yield()
#define      taskENTER_CRITICAL() ((void)0)   /* the model is single-threaded */
#define      taskEXIT_CRITICAL()  ((void)0)
uint32_t     ulTaskNotifyTake(BaseType_t Clear, TickType_t Wait);
void         vTaskNotifyGiveFromISR(TaskHandle_t Task, BaseType_t *Woken);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
/* final_application's cache switch lists the other tasks: the host model has none */
typedef struct { TaskHandle_t xHandle; } TaskStatus_t;
static inline UBaseType_t uxTaskGetSystemState(TaskStatus_t *Tasks, UBaseType_t Max, void *Runtime)
{ (void)Tasks; (void)Max; (void)Runtime; return 0; }
void         vTaskSuspend(TaskHandle_t Task);
BaseType_t   xTaskCreate(TaskFunction_t Fn, const char *Name, uint32_t Stack, void *Arg,
                         UBaseType_t Prio, TaskHandle_t *Handle);
void         vTaskStartScheduler(void);
#endif
