/* The FreeRTOS subset of the freertos headers, on POSIX threads. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* ---- time ---------------------------------------------------------------- */

static void deadline(struct timespec *ts, TickType_t ticks)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ticks / 1000;
    ts->tv_nsec += (long)(ticks % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L)
    {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static void cond_init(pthread_cond_t *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}

/* Waits on c until pred holds; false on time-out. The mutex is held. */
#define WAIT_UNTIL(c, m, ticks, pred)                                   \
    ({                                                                  \
        bool _ok = true;                                                \
        if (!(pred))                                                    \
        {                                                               \
            if ((ticks) == 0)                                           \
            {                                                           \
                _ok = false;                                            \
            }                                                           \
            else if ((ticks) == portMAX_DELAY)                          \
            {                                                           \
                while (!(pred))                                         \
                    pthread_cond_wait(c, m);                            \
            }                                                           \
            else                                                        \
            {                                                           \
                struct timespec _ts;                                    \
                deadline(&_ts, ticks);                                  \
                while (!(pred))                                         \
                {                                                       \
                    if (pthread_cond_timedwait(c, m, &_ts) == ETIMEDOUT) \
                    {                                                   \
                        _ok = (pred);                                   \
                        break;                                          \
                    }                                                   \
                }                                                       \
            }                                                           \
        }                                                               \
        _ok;                                                            \
    })

TickType_t xTaskGetTickCount(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (TickType_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static pthread_mutex_t s_critical = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

void tt_critical_enter(void)
{
    pthread_mutex_lock(&s_critical);
}

void tt_critical_exit(void)
{
    pthread_mutex_unlock(&s_critical);
}

/* ---- tasks ---------------------------------------------------------------- */

struct tt_task
{
    pthread_t thread;
    TaskFunction_t fn;
    void *arg;
    char name[16];
    pthread_mutex_t m;
    pthread_cond_t c;
    uint32_t notify;
    bool suspended;
    bool doomed;
};

static __thread struct tt_task *s_self;

static void *task_trampoline(void *p)
{
    struct tt_task *t = (struct tt_task *)p;
    s_self = t;
    pthread_setname_np(pthread_self(), t->name);
    t->fn(t->arg);
    /* A FreeRTOS task must not return; one that does simply ends here. */
    return NULL;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                   UBaseType_t prio, TaskHandle_t *out, BaseType_t core)
{
    (void)prio;
    (void)core;
    struct tt_task *t = calloc(1, sizeof *t);
    if (!t)
    {
        return pdFAIL;
    }
    t->fn = fn;
    t->arg = arg;
    strncpy(t->name, name ? name : "task", sizeof t->name - 1);
    pthread_mutex_init(&t->m, NULL);
    cond_init(&t->c);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    /* The ESP32 stacks were sized tight; give every thread a comfortable one. */
    size_t sz = stack < 64 * 1024 ? 256 * 1024 : (size_t)stack * 4;
    pthread_attr_setstacksize(&a, sz);
    if (out)
    {
        *out = t; /* before the thread runs: some tasks read their own handle */
    }
    int e = pthread_create(&t->thread, &a, task_trampoline, t);
    pthread_attr_destroy(&a);
    if (e != 0)
    {
        if (out)
        {
            *out = NULL;
        }
        free(t);
        return pdFAIL;
    }
    return pdPASS;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return s_self;
}

const char *pcTaskGetName(TaskHandle_t t)
{
    t = t ? t : s_self;
    return t ? t->name : "main";
}

void vTaskDelay(TickType_t ticks)
{
    struct timespec ts = {.tv_sec = ticks / 1000, .tv_nsec = (long)(ticks % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
    {
    }
}

void vTaskSuspend(TaskHandle_t t)
{
    if (t && t != s_self)
    {
        return; /* suspending another task is not used by Tiger Touch */
    }
    struct tt_task *me = s_self;
    if (!me)
    {
        for (;;)
        {
            pause();
        }
    }
    pthread_mutex_lock(&me->m);
    me->suspended = true;
    pthread_cond_broadcast(&me->c);
    while (!me->doomed)
    {
        pthread_cond_wait(&me->c, &me->m);
    }
    pthread_mutex_unlock(&me->m);
    /* Deleted while suspended: the deleter has left; the memory is ours. */
    pthread_mutex_destroy(&me->m);
    pthread_cond_destroy(&me->c);
    free(me);
    s_self = NULL;
    pthread_exit(NULL);
}

void vTaskDelete(TaskHandle_t t)
{
    if (!t || t == s_self)
    {
        struct tt_task *me = s_self;
        s_self = NULL;
        if (me)
        {
            /* Nobody can be waiting on a task that deletes itself. */
            pthread_mutex_destroy(&me->m);
            pthread_cond_destroy(&me->c);
            free(me);
        }
        pthread_exit(NULL);
    }
    pthread_mutex_lock(&t->m);
    t->doomed = true;
    pthread_cond_broadcast(&t->c);
    /* The task frees itself when it wakes in vTaskSuspend. A task deleted while
     * still running keeps running to its own end; Tiger Touch never does that. */
    pthread_mutex_unlock(&t->m);
}

BaseType_t xTaskNotifyGive(TaskHandle_t t)
{
    if (!t)
    {
        return pdFAIL;
    }
    pthread_mutex_lock(&t->m);
    t->notify++;
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return pdPASS;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    struct tt_task *me = s_self;
    if (!me)
    {
        vTaskDelay(ticks == portMAX_DELAY ? 1000 : ticks);
        return 0;
    }
    pthread_mutex_lock(&me->m);
    WAIT_UNTIL(&me->c, &me->m, ticks, me->notify > 0);
    uint32_t v = me->notify;
    if (v)
    {
        me->notify = clear ? 0 : v - 1;
    }
    pthread_mutex_unlock(&me->m);
    return v;
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t t)
{
    (void)t;
    return 4096;
}

/* ---- semaphores and mutexes ----------------------------------------------- */

enum sem_kind
{
    SEM_MUTEX,
    SEM_RECURSIVE,
    SEM_COUNTING,
};

struct tt_sem
{
    enum sem_kind kind;
    pthread_mutex_t m;
    pthread_cond_t c;
    UBaseType_t count, max;
    pthread_t owner;
    unsigned depth;
};

static SemaphoreHandle_t sem_new(enum sem_kind kind, UBaseType_t max, UBaseType_t initial)
{
    struct tt_sem *s = calloc(1, sizeof *s);
    if (!s)
    {
        return NULL;
    }
    s->kind = kind;
    s->max = max;
    s->count = initial;
    pthread_mutex_init(&s->m, NULL);
    cond_init(&s->c);
    return s;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return sem_new(SEM_MUTEX, 1, 1);
}

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void)
{
    return sem_new(SEM_RECURSIVE, 1, 1);
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return sem_new(SEM_COUNTING, 1, 0);
}

SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t initial)
{
    return sem_new(SEM_COUNTING, max, initial);
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    if (!s)
    {
        return;
    }
    pthread_mutex_destroy(&s->m);
    pthread_cond_destroy(&s->c);
    free(s);
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (!s)
    {
        return pdFALSE;
    }
    pthread_mutex_lock(&s->m);
    if (s->kind == SEM_RECURSIVE && s->depth > 0 && pthread_equal(s->owner, pthread_self()))
    {
        s->depth++;
        pthread_mutex_unlock(&s->m);
        return pdTRUE;
    }
    bool ok = WAIT_UNTIL(&s->c, &s->m, ticks, s->count > 0);
    if (ok)
    {
        s->count--;
        if (s->kind != SEM_COUNTING)
        {
            s->owner = pthread_self();
            s->depth = 1;
        }
    }
    pthread_mutex_unlock(&s->m);
    return ok ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (!s)
    {
        return pdFALSE;
    }
    pthread_mutex_lock(&s->m);
    if (s->kind == SEM_RECURSIVE && s->depth > 1)
    {
        s->depth--;
        pthread_mutex_unlock(&s->m);
        return pdTRUE;
    }
    if (s->count >= s->max)
    {
        pthread_mutex_unlock(&s->m);
        return pdFALSE;
    }
    s->count++;
    s->depth = 0;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

/* ---- queues --------------------------------------------------------------- */

struct tt_queue
{
    pthread_mutex_t m;
    pthread_cond_t c;
    UBaseType_t len, size, head, count;
    uint8_t *buf;
};

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_size)
{
    struct tt_queue *q = calloc(1, sizeof *q);
    if (!q)
    {
        return NULL;
    }
    q->buf = calloc(len ? len : 1, item_size ? item_size : 1);
    if (!q->buf)
    {
        free(q);
        return NULL;
    }
    q->len = len;
    q->size = item_size;
    pthread_mutex_init(&q->m, NULL);
    cond_init(&q->c);
    return q;
}

void vQueueDelete(QueueHandle_t q)
{
    if (!q)
    {
        return;
    }
    pthread_mutex_destroy(&q->m);
    pthread_cond_destroy(&q->c);
    free(q->buf);
    free(q);
}

static BaseType_t queue_put(QueueHandle_t q, const void *item, TickType_t ticks, bool front)
{
    if (!q)
    {
        return pdFALSE;
    }
    pthread_mutex_lock(&q->m);
    bool ok = WAIT_UNTIL(&q->c, &q->m, ticks, q->count < q->len);
    if (ok)
    {
        UBaseType_t slot;
        if (front)
        {
            q->head = (q->head + q->len - 1) % q->len;
            slot = q->head;
        }
        else
        {
            slot = (q->head + q->count) % q->len;
        }
        memcpy(q->buf + (size_t)slot * q->size, item, q->size);
        q->count++;
        pthread_cond_broadcast(&q->c);
    }
    pthread_mutex_unlock(&q->m);
    return ok ? pdTRUE : pdFALSE;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    return queue_put(q, item, ticks, false);
}

BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t ticks)
{
    return queue_put(q, item, ticks, true);
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks)
{
    if (!q)
    {
        return pdFALSE;
    }
    pthread_mutex_lock(&q->m);
    bool ok = WAIT_UNTIL(&q->c, &q->m, ticks, q->count > 0);
    if (ok)
    {
        memcpy(item, q->buf + (size_t)q->head * q->size, q->size);
        q->head = (q->head + 1) % q->len;
        q->count--;
        pthread_cond_broadcast(&q->c);
    }
    pthread_mutex_unlock(&q->m);
    return ok ? pdTRUE : pdFALSE;
}

BaseType_t xQueueReset(QueueHandle_t q)
{
    pthread_mutex_lock(&q->m);
    q->count = 0;
    q->head = 0;
    pthread_cond_broadcast(&q->c);
    pthread_mutex_unlock(&q->m);
    return pdPASS;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    pthread_mutex_lock(&q->m);
    UBaseType_t n = q->count;
    pthread_mutex_unlock(&q->m);
    return n;
}

/* ---- event groups --------------------------------------------------------- */

struct tt_evgroup
{
    pthread_mutex_t m;
    pthread_cond_t c;
    EventBits_t bits;
};

EventGroupHandle_t xEventGroupCreate(void)
{
    struct tt_evgroup *g = calloc(1, sizeof *g);
    if (g)
    {
        pthread_mutex_init(&g->m, NULL);
        cond_init(&g->c);
    }
    return g;
}

void vEventGroupDelete(EventGroupHandle_t g)
{
    if (g)
    {
        pthread_mutex_destroy(&g->m);
        pthread_cond_destroy(&g->c);
        free(g);
    }
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    pthread_mutex_lock(&g->m);
    g->bits |= bits;
    EventBits_t v = g->bits;
    pthread_cond_broadcast(&g->c);
    pthread_mutex_unlock(&g->m);
    return v;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{
    pthread_mutex_lock(&g->m);
    EventBits_t v = g->bits;
    g->bits &= ~bits;
    pthread_mutex_unlock(&g->m);
    return v;
}

EventBits_t xEventGroupGetBits(EventGroupHandle_t g)
{
    pthread_mutex_lock(&g->m);
    EventBits_t v = g->bits;
    pthread_mutex_unlock(&g->m);
    return v;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits, BaseType_t clear, BaseType_t all,
                                TickType_t ticks)
{
    pthread_mutex_lock(&g->m);
#define EG_MET (all ? (g->bits & bits) == bits : (g->bits & bits) != 0)
    bool ok = WAIT_UNTIL(&g->c, &g->m, ticks, EG_MET);
#undef EG_MET
    EventBits_t v = g->bits;
    if (ok && clear)
    {
        g->bits &= ~bits;
    }
    pthread_mutex_unlock(&g->m);
    return v;
}
