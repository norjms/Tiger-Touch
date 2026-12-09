/* Updates on the Pi. The screen reads the releases of the repository it was
 * built from (TT_UPDATE_REPO) and offers the newest Raspberry Pi build: a
 * release tagged pi-vX.Y.Z-pi.N with a tiger-touch_<version>_<arch>.deb asset.
 * (Not vX.Y.Z...: a v tag starts the repository's ESP32 release workflow.)
 *
 * Installing is not done by this program, which runs without privileges: it
 * writes the wanted version into a request file, and a root service the
 * package installs (tiger-touch-update.path, docs in pi/packaging) fetches that
 * release itself from the same repository, checks the file against the
 * SHA-256 GitHub publishes for it, refuses anything older than what is
 * installed, and installs it. Its progress comes back through a status file.
 * So the screen can ask for an official version, never hand root a file. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ota.h"

#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "ota";

#ifndef TT_UPDATE_REPO
#define TT_UPDATE_REPO "norjms/Tiger-Touch"
#endif
#ifndef TT_DEB_ARCH
#define TT_DEB_ARCH "arm64"
#endif

static ota_offer_t s_offer;
static bool s_have_offer;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

void ota_boot(void)
{
}

void ota_mark_healthy(void)
{
}

bool ota_on_probation(void)
{
    return false; /* the package manager keeps the previous version's files until it is done */
}

/* "2.4.0-pi.3" -> {2,4,0,3}; plain "2.4.0" -> {2,4,0,0}. */
static bool parse_ver(const char *s, int v[4])
{
    v[3] = 0;
    int n = 0;
    if (sscanf(s, "%d.%d.%d%n", &v[0], &v[1], &v[2], &n) != 3)
    {
        return false;
    }
    if (s[n] == '\0')
    {
        return true;
    }
    return sscanf(s + n, "-pi.%d", &v[3]) == 1;
}

static int ver_cmp(const char *a, const char *b)
{
    int x[4], y[4];
    if (!parse_ver(a, x) || !parse_ver(b, y))
    {
        return 0;
    }
    for (int i = 0; i < 4; i++)
    {
        if (x[i] != y[i])
        {
            return x[i] < y[i] ? -1 : 1;
        }
    }
    return 0;
}

typedef struct
{
    char *buf;
    size_t len, cap;
} rx_t;

static esp_err_t on_data(esp_http_client_event_t *e)
{
    rx_t *r = e->user_data;
    if (e->event_id == HTTP_EVENT_HEADERS_SENT)
    {
        r->len = 0;
    }
    if (e->event_id != HTTP_EVENT_ON_DATA)
    {
        return ESP_OK;
    }
    if (r->len + (size_t)e->data_len + 1 > r->cap)
    {
        size_t nc = r->cap ? r->cap * 2 : 65536;
        while (nc < r->len + (size_t)e->data_len + 1)
        {
            nc *= 2;
        }
        if (nc > 4 * 1024 * 1024)
        {
            return ESP_FAIL;
        }
        char *nb = realloc(r->buf, nc);
        if (!nb)
        {
            return ESP_FAIL;
        }
        r->buf = nb;
        r->cap = nc;
    }
    memcpy(r->buf + r->len, e->data, (size_t)e->data_len);
    r->len += (size_t)e->data_len;
    r->buf[r->len] = 0;
    return ESP_OK;
}

ota_check_t ota_check(ota_offer_t *out)
{
    rx_t rx = {0};
    esp_http_client_config_t cfg = {
        .url = "https://api.github.com/repos/" TT_UPDATE_REPO "/releases?per_page=20",
        .event_handler = on_data,
        .user_data = &rx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .user_agent = "Tiger-Touch-Pi",
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h)
    {
        return OTA_CHECK_FAILED;
    }
    esp_http_client_set_header(h, "Accept", "application/vnd.github+json");
    const esp_err_t err = esp_http_client_perform(h);
    const int status = err == ESP_OK ? esp_http_client_get_status_code(h) : -1;
    esp_http_client_cleanup(h);
    if (status != 200 || !rx.buf)
    {
        ESP_LOGW(TAG, "releases not read (%s, HTTP %d)", esp_err_to_name(err), status);
        free(rx.buf);
        return OTA_CHECK_FAILED;
    }
    cJSON *root = cJSON_Parse(rx.buf);
    free(rx.buf);
    if (!cJSON_IsArray(root))
    {
        cJSON_Delete(root);
        return OTA_CHECK_FAILED;
    }
    ota_offer_t best = {0};
    const cJSON *rel;
    cJSON_ArrayForEach(rel, root)
    {
        const cJSON *tag = cJSON_GetObjectItem(rel, "tag_name");
        if (!cJSON_IsString(tag) || strncmp(tag->valuestring, "pi-v", 4) != 0 || !strstr(tag->valuestring, "-pi.") ||
            cJSON_IsTrue(cJSON_GetObjectItem(rel, "draft")))
        {
            continue;
        }
        const char *ver = tag->valuestring + 4;
        int tmp[4];
        if (!parse_ver(ver, tmp) || strlen(ver) >= sizeof best.version ||
            (best.version[0] && ver_cmp(ver, best.version) <= 0))
        {
            continue;
        }
        char want[96];
        snprintf(want, sizeof want, "tiger-touch_%s_%s.deb", ver, TT_DEB_ARCH);
        const cJSON *asset;
        cJSON_ArrayForEach(asset, cJSON_GetObjectItem(rel, "assets"))
        {
            const cJSON *name = cJSON_GetObjectItem(asset, "name");
            const cJSON *url = cJSON_GetObjectItem(asset, "browser_download_url");
            const cJSON *dig = cJSON_GetObjectItem(asset, "digest");
            if (cJSON_IsString(name) && strcmp(name->valuestring, want) == 0 && cJSON_IsString(url) &&
                cJSON_IsString(dig) && strncmp(dig->valuestring, "sha256:", 7) == 0 &&
                strlen(dig->valuestring + 7) == 64 && strlen(url->valuestring) < sizeof best.url)
            {
                snprintf(best.version, sizeof best.version, "%s", ver);
                snprintf(best.url, sizeof best.url, "%s", url->valuestring);
                snprintf(best.sha256, sizeof best.sha256, "%s", dig->valuestring + 7);
            }
        }
    }
    cJSON_Delete(root);
    const char *mine = esp_app_get_description()->version;
    pthread_mutex_lock(&s_lock);
    s_have_offer = best.version[0] && ver_cmp(best.version, mine) > 0;
    if (s_have_offer)
    {
        s_offer = best;
    }
    const bool newer = s_have_offer;
    pthread_mutex_unlock(&s_lock);
    if (newer)
    {
        ESP_LOGI(TAG, "version %s is available", best.version);
        if (out)
        {
            *out = best;
        }
        return OTA_NEWER;
    }
    ESP_LOGI(TAG, "up to date (%s)", mine);
    return OTA_UP_TO_DATE;
}

bool ota_cached_offer(ota_offer_t *out)
{
    pthread_mutex_lock(&s_lock);
    const bool have = s_have_offer;
    if (have && out)
    {
        *out = s_offer;
    }
    pthread_mutex_unlock(&s_lock);
    return have;
}

static void update_dir(char *out, size_t len)
{
    snprintf(out, len, "%s/update", tt_state_dir());
}

esp_err_t ota_install(const ota_offer_t *offer, ota_progress_cb cb, void *arg)
{
    char dir[512], req[600], tmp[620], st[600];
    update_dir(dir, sizeof dir);
    mkdir(dir, 0770);
    snprintf(req, sizeof req, "%s/request", dir);
    snprintf(tmp, sizeof tmp, "%s/request.tmp", dir);
    snprintf(st, sizeof st, "%s/status", dir);
    unlink(st);
    FILE *f = fopen(tmp, "w");
    if (!f)
    {
        ESP_LOGE(TAG, "cannot write the update request: %s", strerror(errno));
        return ESP_FAIL;
    }
    fprintf(f, "%s\n", offer->version);
    fclose(f);
    if (rename(tmp, req) != 0)
    {
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "asked the updater for %s", offer->version);
    if (cb)
    {
        cb(1, arg);
    }
    /* The updater answers within seconds when it is installed; then it has up
     * to ten minutes (a slow card, a slow network). */
    for (int waited = 0; waited < 600 * 1000; waited += 500)
    {
        vTaskDelay(pdMS_TO_TICKS(500));
        char line[64] = "";
        f = fopen(st, "r");
        if (f)
        {
            if (!fgets(line, sizeof line, f))
            {
                line[0] = 0;
            }
            fclose(f);
        }
        else if (waited >= 15000)
        {
            ESP_LOGE(TAG, "no updater answered (is the package's tiger-touch-update.path enabled?)");
            unlink(req);
            return ESP_FAIL;
        }
        int pct;
        if (sscanf(line, "progress %d", &pct) == 1 && cb)
        {
            cb(pct < 0 ? 0 : pct > 99 ? 99 : pct, arg);
        }
        else if (strncmp(line, "done", 4) == 0)
        {
            if (cb)
            {
                cb(100, arg);
            }
            return ESP_OK;
        }
        else if (strncmp(line, "failed", 6) == 0)
        {
            ESP_LOGE(TAG, "the updater failed: %s", line);
            return ESP_FAIL;
        }
    }
    return ESP_FAIL;
}
