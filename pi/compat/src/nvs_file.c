/* NVS on Linux: each namespace is a small binary file, "<dir>/<ns>.nvs", made of
 * records <key len u8><key><type u8><value len u32 le><value>. A namespace is
 * read once, kept in memory, and written to "<file>.tmp" then renamed over the
 * old file on nvs_commit, so a power cut leaves either the old or the new one. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdbool.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "nvs";

enum
{
    T_STR = 1,
    T_BLOB = 2,
    T_I32 = 3,
    T_U8 = 4,
};

typedef struct entry
{
    char key[16];
    uint8_t type;
    uint32_t len;
    uint8_t *val;
    struct entry *next;
} entry_t;

typedef struct ns
{
    char name[16];
    entry_t *entries;
    bool dirty;
    struct ns *next;
} ns_t;

#define MAX_HANDLES 32
static pthread_mutex_t s_m = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static ns_t *s_spaces;
static ns_t *s_handles[MAX_HANDLES + 1];
static bool s_open[MAX_HANDLES + 1];
static nvs_open_mode_t s_mode[MAX_HANDLES + 1];
static bool s_init;

static int mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
    {
        if (*p == '/')
        {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

const char *tt_state_dir(void)
{
    static char dir[512];
    if (dir[0])
    {
        return dir;
    }
    const char *env = getenv("TT_STATE_DIR");
    if (env && *env)
    {
        snprintf(dir, sizeof dir, "%s", env);
    }
    else if (access("/var/lib/tiger-touch", W_OK) == 0 || mkdir("/var/lib/tiger-touch", 0755) == 0)
    {
        snprintf(dir, sizeof dir, "/var/lib/tiger-touch");
    }
    else
    {
        const char *home = getenv("HOME");
        snprintf(dir, sizeof dir, "%s/.local/state/tiger-touch", home ? home : "/tmp");
    }
    mkdirs(dir);
    return dir;
}

static void ns_path(const ns_t *n, char *out, size_t cap, const char *suffix)
{
    snprintf(out, cap, "%s/%s.nvs%s", tt_state_dir(), n->name, suffix);
}

static void free_entries(entry_t *e)
{
    while (e)
    {
        entry_t *next = e->next;
        free(e->val);
        free(e);
        e = next;
    }
}

static void load(ns_t *n)
{
    char path[600];
    ns_path(n, path, sizeof path, "");
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        return;
    }
    for (;;)
    {
        uint8_t kl;
        if (fread(&kl, 1, 1, f) != 1 || kl == 0 || kl > 15)
        {
            break;
        }
        entry_t *e = calloc(1, sizeof *e);
        uint8_t lenb[4];
        if (!e || fread(e->key, 1, kl, f) != kl || fread(&e->type, 1, 1, f) != 1 || fread(lenb, 1, 4, f) != 4)
        {
            free(e);
            break;
        }
        e->len = (uint32_t)lenb[0] | (uint32_t)lenb[1] << 8 | (uint32_t)lenb[2] << 16 | (uint32_t)lenb[3] << 24;
        if (e->len > 16 * 1024 * 1024)
        {
            free(e);
            break;
        }
        e->val = malloc(e->len ? e->len : 1);
        if (!e->val || fread(e->val, 1, e->len, f) != e->len)
        {
            free(e->val);
            free(e);
            break;
        }
        e->next = n->entries;
        n->entries = e;
    }
    fclose(f);
}

static esp_err_t save(ns_t *n)
{
    char path[600], tmp[620];
    ns_path(n, path, sizeof path, "");
    ns_path(n, tmp, sizeof tmp, ".tmp");
    FILE *f = fopen(tmp, "wb");
    if (!f)
    {
        ESP_LOGE(TAG, "cannot write %s: %s", tmp, strerror(errno));
        return ESP_FAIL;
    }
    for (entry_t *e = n->entries; e; e = e->next)
    {
        const uint8_t kl = (uint8_t)strlen(e->key);
        const uint8_t lenb[4] = {(uint8_t)e->len, (uint8_t)(e->len >> 8), (uint8_t)(e->len >> 16),
                                 (uint8_t)(e->len >> 24)};
        fwrite(&kl, 1, 1, f);
        fwrite(e->key, 1, kl, f);
        fwrite(&e->type, 1, 1, f);
        fwrite(lenb, 1, 4, f);
        fwrite(e->val, 1, e->len, f);
    }
    fflush(f);
    fsync(fileno(f));
    const bool ok = ferror(f) == 0;
    fclose(f);
    if (!ok || rename(tmp, path) != 0)
    {
        unlink(tmp);
        return ESP_FAIL;
    }
    n->dirty = false;
    return ESP_OK;
}

static ns_t *find_ns(const char *name, bool create)
{
    for (ns_t *n = s_spaces; n; n = n->next)
    {
        if (strcmp(n->name, name) == 0)
        {
            return n;
        }
    }
    if (!create)
    {
        return NULL;
    }
    ns_t *n = calloc(1, sizeof *n);
    if (!n)
    {
        return NULL;
    }
    snprintf(n->name, sizeof n->name, "%s", name);
    load(n);
    n->next = s_spaces;
    s_spaces = n;
    return n;
}

static entry_t *find(ns_t *n, const char *key)
{
    for (entry_t *e = n->entries; e; e = e->next)
    {
        if (strcmp(e->key, key) == 0)
        {
            return e;
        }
    }
    return NULL;
}

esp_err_t nvs_flash_init(void)
{
    pthread_mutex_lock(&s_m);
    tt_state_dir();
    s_init = true;
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

esp_err_t nvs_flash_deinit(void)
{
    pthread_mutex_lock(&s_m);
    for (ns_t *n = s_spaces; n;)
    {
        ns_t *next = n->next;
        if (n->dirty)
        {
            save(n);
        }
        free_entries(n->entries);
        free(n);
        n = next;
    }
    s_spaces = NULL;
    memset(s_open, 0, sizeof s_open);
    s_init = false;
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    pthread_mutex_lock(&s_m);
    for (ns_t *n = s_spaces; n; n = n->next)
    {
        free_entries(n->entries);
        n->entries = NULL;
    }
    const char *path = tt_state_dir();
    {
        DIR *d = opendir(path);
        if (d)
        {
            struct dirent *de;
            while ((de = readdir(d)))
            {
                const size_t l = strlen(de->d_name);
                if (l > 4 && strcmp(de->d_name + l - 4, ".nvs") == 0)
                {
                    char f[1100];
                    snprintf(f, sizeof f, "%s/%s", path, de->d_name);
                    unlink(f);
                }
            }
            closedir(d);
        }
    }
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out)
{
    if (!name || !out || strlen(name) > 15)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_m);
    if (!s_init)
    {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_INVALID_STATE;
    }
    ns_t *n = find_ns(name, true);
    for (int i = 1; i <= MAX_HANDLES; i++)
    {
        if (!s_open[i])
        {
            s_open[i] = true;
            s_handles[i] = n;
            s_mode[i] = mode;
            *out = (nvs_handle_t)i;
            pthread_mutex_unlock(&s_m);
            return n ? ESP_OK : ESP_ERR_NO_MEM;
        }
    }
    pthread_mutex_unlock(&s_m);
    return ESP_ERR_NO_MEM;
}

void nvs_close(nvs_handle_t h)
{
    pthread_mutex_lock(&s_m);
    if (h >= 1 && h <= MAX_HANDLES)
    {
        s_open[h] = false;
        s_handles[h] = NULL;
    }
    pthread_mutex_unlock(&s_m);
}

static ns_t *ns_of(nvs_handle_t h, bool write)
{
    if (h < 1 || h > MAX_HANDLES || !s_open[h] || !s_handles[h])
    {
        return NULL;
    }
    if (write && s_mode[h] != NVS_READWRITE)
    {
        return NULL;
    }
    return s_handles[h];
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    pthread_mutex_lock(&s_m);
    ns_t *n = ns_of(h, false);
    const esp_err_t e = !n ? ESP_ERR_INVALID_ARG : n->dirty ? save(n) : ESP_OK;
    pthread_mutex_unlock(&s_m);
    return e;
}

static esp_err_t set(nvs_handle_t h, const char *key, uint8_t type, const void *v, size_t len)
{
    if (!key || strlen(key) > 15)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_m);
    ns_t *n = ns_of(h, true);
    if (!n)
    {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_INVALID_ARG;
    }
    entry_t *e = find(n, key);
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy)
    {
        pthread_mutex_unlock(&s_m);
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, v, len);
    if (!e)
    {
        e = calloc(1, sizeof *e);
        if (!e)
        {
            free(copy);
            pthread_mutex_unlock(&s_m);
            return ESP_ERR_NO_MEM;
        }
        snprintf(e->key, sizeof e->key, "%s", key);
        e->next = n->entries;
        n->entries = e;
    }
    free(e->val);
    e->val = copy;
    e->len = (uint32_t)len;
    e->type = type;
    n->dirty = true;
    pthread_mutex_unlock(&s_m);
    return ESP_OK;
}

static esp_err_t get(nvs_handle_t h, const char *key, uint8_t type, void *out, size_t *len, bool exact)
{
    pthread_mutex_lock(&s_m);
    ns_t *n = ns_of(h, false);
    entry_t *e = n && key ? find(n, key) : NULL;
    esp_err_t r = ESP_OK;
    if (!n)
    {
        r = ESP_ERR_INVALID_ARG;
    }
    else if (!e || e->type != type)
    {
        r = ESP_ERR_NVS_NOT_FOUND;
    }
    else if (exact)
    {
        memcpy(out, e->val, e->len);
    }
    else if (!out)
    {
        *len = e->len;
    }
    else if (*len < e->len)
    {
        *len = e->len;
        r = ESP_ERR_NVS_INVALID_LENGTH;
    }
    else
    {
        memcpy(out, e->val, e->len);
        *len = e->len;
    }
    pthread_mutex_unlock(&s_m);
    return r;
}

esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value)
{
    return set(h, key, T_STR, value, strlen(value) + 1);
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    return get(h, key, T_STR, out, len, false);
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len)
{
    return set(h, key, T_BLOB, value, len);
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    return get(h, key, T_BLOB, out, len, false);
}

esp_err_t nvs_set_i32(nvs_handle_t h, const char *key, int32_t v)
{
    return set(h, key, T_I32, &v, sizeof v);
}

esp_err_t nvs_get_i32(nvs_handle_t h, const char *key, int32_t *out)
{
    return get(h, key, T_I32, out, NULL, true);
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    return set(h, key, T_U8, &v, sizeof v);
}

esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    return get(h, key, T_U8, out, NULL, true);
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    pthread_mutex_lock(&s_m);
    ns_t *n = ns_of(h, true);
    esp_err_t r = ESP_ERR_NVS_NOT_FOUND;
    if (n)
    {
        for (entry_t **pp = &n->entries; *pp; pp = &(*pp)->next)
        {
            if (strcmp((*pp)->key, key) == 0)
            {
                entry_t *e = *pp;
                *pp = e->next;
                free(e->val);
                free(e);
                n->dirty = true;
                r = ESP_OK;
                break;
            }
        }
    }
    pthread_mutex_unlock(&s_m);
    return r;
}

esp_err_t nvs_erase_all(nvs_handle_t h)
{
    pthread_mutex_lock(&s_m);
    ns_t *n = ns_of(h, true);
    if (n)
    {
        free_entries(n->entries);
        n->entries = NULL;
        n->dirty = true;
    }
    pthread_mutex_unlock(&s_m);
    return n ? ESP_OK : ESP_ERR_INVALID_ARG;
}
