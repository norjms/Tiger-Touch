/* esp_timer on Linux: one dispatcher thread runs the callbacks in due order,
 * as ESP-IDF's timer task does. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_timer.h"

struct tt_timer
{
    esp_timer_cb_t cb;
    void *arg;
    int64_t due;    /* microseconds, 0 = not armed */
    int64_t period; /* microseconds, 0 = one shot */
    struct tt_timer *next;
    bool deleted;
};

static pthread_mutex_t s_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_c;
static struct tt_timer *s_list;
static bool s_started;
static int64_t s_t0;

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int64_t esp_timer_get_time(void)
{
    if (!s_t0)
    {
        s_t0 = now_us() - 1;
    }
    return now_us() - s_t0;
}

static void __attribute__((constructor)) timer_epoch(void)
{
    s_t0 = now_us() - 1;
}

static void *dispatcher(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_m);
    for (;;)
    {
        struct tt_timer *first = NULL;
        for (struct tt_timer *t = s_list; t; t = t->next)
        {
            if (t->due && !t->deleted && (!first || t->due < first->due))
            {
                first = t;
            }
        }
        if (!first)
        {
            pthread_cond_wait(&s_c, &s_m);
            continue;
        }
        const int64_t now = esp_timer_get_time();
        if (first->due > now)
        {
            const int64_t abs_us = s_t0 + first->due;
            struct timespec ts = {.tv_sec = abs_us / 1000000, .tv_nsec = (abs_us % 1000000) * 1000};
            pthread_cond_timedwait(&s_c, &s_m, &ts);
            continue;
        }
        first->due = first->period ? first->due + first->period : 0;
        esp_timer_cb_t cb = first->cb;
        void *a = first->arg;
        pthread_mutex_unlock(&s_m);
        cb(a);
        pthread_mutex_lock(&s_m);
    }
    return NULL;
}

static void ensure_started(void)
{
    if (s_started)
    {
        return;
    }
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s_c, &ca);
    pthread_condattr_destroy(&ca);
    pthread_t th;
    pthread_create(&th, NULL, dispatcher, NULL);
    pthread_detach(th);
    s_started = true;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    if (!args || !args->callback || !out)
    {
        return ESP_ERR_INVALID_ARG;
    }
    struct tt_timer *t = calloc(1, sizeof *t);
    if (!t)
    {
        return ESP_ERR_NO_MEM;
    }
    t->cb = args->callback;
    t->arg = args->arg;
    pthread_mutex_lock(&s_m);
    ensure_started();
    t->next = s_list;
    s_list = t;
    pthread_mutex_unlock(&s_m);
    *out = t;
    return ESP_OK;
}

static esp_err_t arm(esp_timer_handle_t t, uint64_t us, bool periodic)
{
    if (!t)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_m);
    if (t->due)
    {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_INVALID_STATE; /* as ESP-IDF: already running */
    }
    t->due = esp_timer_get_time() + (int64_t)us;
    t->period = periodic ? (int64_t)us : 0;
    pthread_cond_signal(&s_c);
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t timeout_us)
{
    return arm(t, timeout_us, false);
}

esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us)
{
    return arm(t, period_us, true);
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (!t)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_m);
    const bool was = t->due != 0;
    t->due = 0;
    t->period = 0;
    pthread_mutex_unlock(&s_m);
    return was ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool esp_timer_is_active(esp_timer_handle_t t)
{
    pthread_mutex_lock(&s_m);
    const bool on = t && t->due != 0;
    pthread_mutex_unlock(&s_m);
    return on;
}

esp_err_t esp_timer_delete(esp_timer_handle_t t)
{
    if (!t)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_m);
    for (struct tt_timer **pp = &s_list; *pp; pp = &(*pp)->next)
    {
        if (*pp == t)
        {
            *pp = t->next;
            break;
        }
    }
    pthread_mutex_unlock(&s_m);
    free(t);
    return ESP_OK;
}
