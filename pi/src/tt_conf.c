#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tt_conf.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_KEYS 64

static struct
{
    char key[48];
    char val[208];
} s_kv[MAX_KEYS];
static int s_n;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
    {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
    {
        *--e = 0;
    }
    return s;
}

static void load(void)
{
    const char *path = getenv("TT_CONFIG");
    FILE *f = fopen(path ? path : "/etc/tiger-touch/tiger-touch.conf", "r");
    if (!f)
    {
        return;
    }
    char line[300];
    while (s_n < MAX_KEYS && fgets(line, sizeof line, f))
    {
        char *hash = strchr(line, '#');
        if (hash)
        {
            *hash = 0;
        }
        char *eq = strchr(line, '=');
        if (!eq)
        {
            continue;
        }
        *eq = 0;
        const char *k = trim(line), *v = trim(eq + 1);
        if (!*k)
        {
            continue;
        }
        snprintf(s_kv[s_n].key, sizeof s_kv[s_n].key, "%s", k);
        snprintf(s_kv[s_n].val, sizeof s_kv[s_n].val, "%s", v);
        s_n++;
    }
    fclose(f);
}

const char *tt_conf_get(const char *key, const char *dflt)
{
    pthread_once(&s_once, load);
    char env[64] = "TT_";
    size_t i = 3;
    for (const char *k = key; *k && i < sizeof env - 1; k++)
    {
        env[i++] = (char)toupper((unsigned char)*k);
    }
    env[i] = 0;
    const char *e = getenv(env);
    if (e && *e)
    {
        return e;
    }
    for (int j = 0; j < s_n; j++)
    {
        if (strcmp(s_kv[j].key, key) == 0)
        {
            return s_kv[j].val;
        }
    }
    return dflt;
}

int tt_conf_int(const char *key, int dflt)
{
    const char *v = tt_conf_get(key, NULL);
    return v && *v ? atoi(v) : dflt;
}

bool tt_conf_bool(const char *key, bool dflt)
{
    const char *v = tt_conf_get(key, NULL);
    if (!v || !*v)
    {
        return dflt;
    }
    return *v == '1' || *v == 'y' || *v == 'Y' || *v == 't' || *v == 'T' || strcasecmp(v, "on") == 0;
}
