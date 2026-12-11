/* Host stand-in for FreeRTOS task.h (app unit test only). */
#ifndef TASK_H
#define TASK_H
#include "FreeRTOS.h"
TickType_t   xTaskGetTickCount(void);
void         vTaskDelay(TickType_t Ticks);
void         vTaskDelayUntil(TickType_t *Previous, TickType_t Increment);
void         sim_yield(void);
#define      taskYIELD() sim_yield()
void         sim_critical(int enter);             /* interrupts off while inside */
#define      taskENTER_CRITICAL() sim_critical(1)
#define      taskEXIT_CRITICAL()  sim_critical(0)
uint32_t     ulTaskNotifyTake(BaseType_t Clear, TickType_t Wait);
void         vTaskNotifyGiveFromISR(TaskHandle_t Task, BaseType_t *Woken);
BaseType_t   xTaskNotifyGive(TaskHandle_t Task);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
typedef enum { eRunning, eReady, eBlocked, eSuspended, eDeleted, eInvalid } eTaskState;
typedef struct {
    TaskHandle_t xHandle;
    const char  *pcTaskName;
    UBaseType_t  xTaskNumber;
    eTaskState   eCurrentState;
    UBaseType_t  uxCurrentPriority;
    UBaseType_t  uxBasePriority;
    uint32_t     ulRunTimeCounter;
    void        *pxStackBase;
    uint16_t     usStackHighWaterMark;
} TaskStatus_t;
UBaseType_t  uxTaskGetSystemState(TaskStatus_t *Tasks, UBaseType_t Max, void *Runtime);
#define taskSCHEDULER_SUSPENDED   0
#define taskSCHEDULER_NOT_STARTED 1
#define taskSCHEDULER_RUNNING     2
BaseType_t   xTaskGetSchedulerState(void);
void         vTaskSuspend(TaskHandle_t Task);
BaseType_t   xTaskCreate(TaskFunction_t Fn, const char *Name, uint32_t Stack, void *Arg,
                         UBaseType_t Prio, TaskHandle_t *Handle);
void         vTaskStartScheduler(void);
#endif
