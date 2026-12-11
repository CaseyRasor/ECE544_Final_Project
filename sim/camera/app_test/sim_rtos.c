/**
 * @file    sim_rtos.c
 * @brief   Host test (final_application): FreeRTOS tasks, queues,
 *          semaphores, mutexes and task notifications on simulated time.
 *
 * @detail
 * Every task is a Windows fiber.  The scheduler runs the highest-priority
 * task that can run (round robin among equal priorities), as FreeRTOS does:
 *   - a task runs until it blocks (vTaskDelay, a queue / semaphore / mutex
 *     wait, ulTaskNotifyTake) or yields (taskYIELD);
 *   - the model calls sim_rtos_preempt() whenever simulated time moves (each
 *     register access): a higher-priority task that became ready (an ISR
 *     gave it something, or its delay ran out) takes over at once, and an
 *     equal-priority one after a 1 ms tick (time slicing) - but never inside
 *     a critical section or with interrupts off.
 * Interrupt handlers are called by the model (app_model.c) between register
 * accesses; the FromISR calls here only make tasks ready.
 * With no task ready, simulated time advances to the next wake-up.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"

/* From the model (app_model.c) */
double sim_now_us(void);
void   sim_idle(double us);             /* time passes with no task running */
int    sim_irqs_masked(void);           /* critical section, interrupts off, or in an ISR */
void   sim_fail(const char *why);
void   sim_queue_send_hook(size_t item_size, const void *item);

#define MAX_TASKS   16
#define TICK_US     1000.0

typedef struct SimTask {
    LPVOID            fiber;
    TaskFunction_t    fn;
    void             *arg;
    char              name[16];
    unsigned          prio;
    int               blocked;          /* waiting: see wake / wq / wnotify */
    int               suspended;
    double            wake;             /* time limit of the wait, -1 none */
    struct HostQueue *wq;               /* waiting on this queue (receive / take or send) */
    int               wsend;
    int               wnotify;          /* waiting for a notification */
    uint32_t          notify;
    unsigned          stack;
} SimTask;

static SimTask tasks[MAX_TASKS];
static int     ntasks;
static int     cur = -1;                /* running task, -1 = scheduler / main */
static LPVOID  sched_fiber;
static int     running;
static int     rr;                      /* round robin: last task run */
static double  slice_start, next_check;

enum { Q_QUEUE, Q_BINARY, Q_MUTEX, Q_RECURSIVE };
struct HostQueue {
    unsigned       len, item, count, head;
    unsigned char *buf;
    int            kind;
    int            holder;              /* mutexes: task index, -1 free */
    unsigned       nest;
};

/* ------------------------------------------------------------------ scheduling */

static int queue_ready(const SimTask *t)
{
    const struct HostQueue *q = t->wq;
    if (t->wsend) return q->count < q->len;
    if (q->kind == Q_RECURSIVE && q->holder == (int)(t - tasks)) return 1;
    return q->count > 0;
}

static int can_run(const SimTask *t)
{
    if (t->suspended) return 0;
    if (!t->blocked) return 1;
    if (t->wnotify && t->notify) return 1;
    if (t->wq && queue_ready(t)) return 1;
    return t->wake >= 0 && sim_now_us() >= t->wake;
}

/* The task to run: highest priority; equal ones in turn after `after`. */
static int pick(int after, int exclude)
{
    int best = -1;
    for (int k = 1; k <= ntasks; k++) {
        const int i = (after + k) % ntasks;
        if (i == exclude || !can_run(&tasks[i])) continue;
        if (best < 0 || tasks[i].prio > tasks[best].prio) best = i;
    }
    return best;
}

static void to_scheduler(void)
{
    SwitchToFiber(sched_fiber);
}

/* Block the running task until it can run again (condition or time limit). */
static void wait_here(TickType_t wait)
{
    SimTask *t = &tasks[cur];
    t->blocked = 1;
    t->wake = (wait == portMAX_DELAY) ? -1.0 : sim_now_us() + wait * TICK_US;
    to_scheduler();
}

static void clear_wait(SimTask *t)
{
    t->blocked = 0; t->wq = NULL; t->wsend = 0; t->wnotify = 0; t->wake = -1.0;
}

void sim_rtos_preempt(void)
{
    if (!running || cur < 0 || sim_irqs_masked()) return;
    const double now = sim_now_us();
    if (now < next_check) return;
    next_check = now + 2.0;             /* look every 2 us of simulated time */
    const int n = pick(cur, cur);
    if (n < 0) return;
    if (tasks[n].prio > tasks[cur].prio ||
        (tasks[n].prio == tasks[cur].prio && now - slice_start >= TICK_US)) {
        to_scheduler();                 /* still ready: runs again in its turn */
    }
}

static VOID CALLBACK fiber_entry(LPVOID p)
{
    SimTask *t = p;
    t->fn(t->arg);
    sim_fail("a task returned");
}

void vTaskStartScheduler(void)
{
    sched_fiber = ConvertThreadToFiber(NULL);
    for (int i = 0; i < ntasks; i++) {
        tasks[i].fiber = CreateFiber(256 * 1024, fiber_entry, &tasks[i]);
        if (!tasks[i].fiber) sim_fail("CreateFiber");
    }
    running = 1;
    rr = ntasks - 1;
    for (;;) {
        const int n = pick(rr, -1);
        if (n < 0) {
            /* nothing can run: time passes up to the next wake-up (or 20 us,
             * when an interrupt from the model may make something ready) */
            double dt = 20.0;
            for (int i = 0; i < ntasks; i++)
                if (tasks[i].blocked && !tasks[i].suspended && tasks[i].wake >= 0) {
                    const double d = tasks[i].wake - sim_now_us();
                    if (d < dt) dt = d < 0.1 ? 0.1 : d;
                }
            sim_idle(dt);
            continue;
        }
        rr = cur = n;
        clear_wait(&tasks[n]);
        slice_start = sim_now_us();
        next_check = 0;
        SwitchToFiber(tasks[n].fiber);
        cur = -1;
    }
}

BaseType_t xTaskCreate(TaskFunction_t f, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *handle)
{
    if (ntasks >= MAX_TASKS) return pdFAIL;
    SimTask *t = &tasks[ntasks++];
    memset(t, 0, sizeof(*t));
    t->fn = f; t->arg = arg; t->prio = (unsigned)prio; t->wake = -1.0; t->stack = stack;
    strncpy(t->name, name, sizeof(t->name) - 1);
    if (handle) *handle = t;
    return pdPASS;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return cur >= 0 ? &tasks[cur] : NULL; }
BaseType_t xTaskGetSchedulerState(void) { return running ? taskSCHEDULER_RUNNING : taskSCHEDULER_NOT_STARTED; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(sim_now_us() / TICK_US); }
size_t xPortGetFreeHeapSize(void) { return 65536U; }

UBaseType_t uxTaskGetSystemState(TaskStatus_t *out, UBaseType_t max, void *runtime)
{
    (void)runtime;
    UBaseType_t n = 0;
    for (int i = 0; i < ntasks && n < max; i++, n++) {
        memset(&out[n], 0, sizeof(out[n]));
        out[n].xHandle = &tasks[i];
        out[n].pcTaskName = tasks[i].name;
        out[n].eCurrentState = i == cur ? eRunning : tasks[i].suspended ? eSuspended :
                               tasks[i].blocked ? eBlocked : eReady;
        out[n].uxCurrentPriority = out[n].uxBasePriority = tasks[i].prio;
        out[n].usStackHighWaterMark = (uint16_t)(tasks[i].stack / 2U);
    }
    return n;
}

void vTaskSuspend(TaskHandle_t h)
{
    SimTask *t = h ? (SimTask *)h : &tasks[cur];
    t->suspended = 1;
    if (t == &tasks[cur]) to_scheduler();
}

void vTaskDelay(TickType_t ticks)
{
    if (!running || cur < 0) { sim_idle(ticks * TICK_US); return; }
    const double end = sim_now_us() + ticks * TICK_US;
    while (sim_now_us() < end) wait_here((TickType_t)((end - sim_now_us() + TICK_US - 1) / TICK_US));
}

void vTaskDelayUntil(TickType_t *prev, TickType_t inc)
{
    *prev += inc;
    const TickType_t now = xTaskGetTickCount();
    if ((int32_t)(*prev - now) > 0) vTaskDelay(*prev - now);
}

void sim_yield(void)
{
    sim_idle(1.0);                      /* the yield itself takes a little time */
    if (running && cur >= 0) to_scheduler();
}

/* ------------------------------------------------------------------ notifications */

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait)
{
    SimTask *t = &tasks[cur];
    const double end = wait == portMAX_DELAY ? -1.0 : sim_now_us() + wait * TICK_US;
    for (;;) {
        if (t->notify) {
            const uint32_t n = t->notify;
            t->notify = clear ? 0 : n - 1;
            return n;
        }
        if (wait == 0 || (end >= 0 && sim_now_us() >= end)) return 0;
        t->wnotify = 1;
        wait_here(end < 0 ? portMAX_DELAY : (TickType_t)((end - sim_now_us() + TICK_US - 1) / TICK_US));
    }
}

BaseType_t xTaskNotifyGive(TaskHandle_t h) { ((SimTask *)h)->notify++; return pdPASS; }
void vTaskNotifyGiveFromISR(TaskHandle_t h, BaseType_t *woken) { ((SimTask *)h)->notify++; if (woken) *woken = 1; }

/* ------------------------------------------------------------------ queues */

static void (*send_hook)(size_t, const void *);

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t size)
{
    struct HostQueue *q = calloc(1, sizeof *q);
    q->len = (unsigned)len; q->item = (unsigned)size; q->kind = Q_QUEUE; q->holder = -1;
    q->buf = calloc(len ? len : 1, size ? size : 1);
    return q;
}

static int try_send(struct HostQueue *q, const void *item)
{
    if (q->count >= q->len) return 0;
    if (q->item) memcpy(q->buf + ((q->head + q->count) % q->len) * q->item, item, q->item);
    q->count++;
    return 1;
}

static int try_receive(struct HostQueue *q, void *item)
{
    if (q->count == 0) return 0;
    if (q->item) memcpy(item, q->buf + q->head * q->item, q->item);
    q->head = (q->head + 1) % q->len;
    q->count--;
    return 1;
}

/* Wait (up to `wait` ticks) until `op` succeeds. */
static BaseType_t queue_op(struct HostQueue *q, void *item, const void *citem, TickType_t wait, int send)
{
    const double end = wait == portMAX_DELAY ? -1.0 : sim_now_us() + wait * TICK_US;
    for (;;) {
        if (send ? try_send(q, citem) : try_receive(q, item)) return pdPASS;
        if (wait == 0 || !running || cur < 0 || (end >= 0 && sim_now_us() >= end)) return pdFAIL;
        tasks[cur].wq = q;
        tasks[cur].wsend = send;
        wait_here(end < 0 ? portMAX_DELAY : (TickType_t)((end - sim_now_us() + TICK_US - 1) / TICK_US));
    }
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    if (send_hook) send_hook(q->item, item);
    return queue_op(q, NULL, item, wait, 1);
}

BaseType_t xQueueSendFromISR(QueueHandle_t q, const void *item, BaseType_t *woken)
{
    if (woken) *woken = 1;
    return try_send(q, item) ? pdPASS : pdFAIL;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) { return queue_op(q, item, NULL, wait, 0); }
BaseType_t xQueueReset(QueueHandle_t q) { q->count = 0; q->head = 0; return pdPASS; }
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return q->count; }

void sim_rtos_set_send_hook(void (*hook)(size_t, const void *)) { send_hook = hook; }

/* ------------------------------------------------------------------ semaphores and mutexes */

SemaphoreHandle_t sim_sem_create(int kind)
{
    struct HostQueue *q = xQueueCreate(1, 0);
    q->kind = kind == 0 ? Q_BINARY : kind == 1 ? Q_MUTEX : Q_RECURSIVE;
    q->count = kind == 0 ? 0 : 1;       /* a mutex starts free */
    return q;
}

BaseType_t sim_sem_take(SemaphoreHandle_t q, TickType_t wait, int recursive)
{
    if (q->kind == Q_RECURSIVE && !recursive) sim_fail("recursive mutex taken with xSemaphoreTake");
    if (q->kind == Q_RECURSIVE && cur >= 0 && q->holder == cur) { q->nest++; return pdPASS; }
    if (queue_op(q, NULL, NULL, wait, 0) != pdPASS) return pdFAIL;
    if (q->kind != Q_BINARY) { q->holder = cur; q->nest = 0; }
    return pdPASS;
}

BaseType_t sim_sem_give(SemaphoreHandle_t q, int recursive)
{
    (void)recursive;
    if (q->kind == Q_MUTEX || q->kind == Q_RECURSIVE) {
        if (q->holder != cur) { sim_fail("mutex given by a task that does not hold it"); return pdFAIL; }
        if (q->nest) { q->nest--; return pdPASS; }
        q->holder = -1;
    }
    return try_send(q, NULL) ? pdPASS : pdFAIL;
}

BaseType_t sim_sem_give_isr(SemaphoreHandle_t q, BaseType_t *woken)
{
    if (woken) *woken = 1;
    return try_send(q, NULL) ? pdPASS : pdFAIL;
}
