/* Logging, errors, randomness, restart, MAC address, application description,
 * MD5 and the CA store: the small ESP-IDF services, on Linux. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdbool.h>
#include <ctype.h>
#include <dirent.h>
#include <net/if.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_rom_md5.h"
#include "esp_system.h"
#include "mbedtls/md5.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#ifndef TT_VERSION
#define TT_VERSION "0.0.0"
#endif

/* ---- log ------------------------------------------------------------------ */

static esp_log_level_t s_level = ESP_LOG_INFO;
static pthread_mutex_t s_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void __attribute__((constructor)) log_level_from_env(void)
{
    const char *v = getenv("TT_LOG");
    if (!v)
    {
        return;
    }
    static const char *const NAMES[] = {"none", "error", "warn", "info", "debug", "verbose"};
    for (int i = 0; i < 6; i++)
    {
        if (strcasecmp(v, NAMES[i]) == 0)
        {
            s_level = (esp_log_level_t)i;
        }
    }
}

void esp_log_level_set(const char *tag, esp_log_level_t level)
{
    if (!tag || strcmp(tag, "*") == 0)
    {
        s_level = level;
    }
}

void tt_log(esp_log_level_t level, const char *tag, const char *fmt, ...)
{
    if (level > s_level)
    {
        return;
    }
    static const char LETTER[] = "?EWIDV";
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&s_log_lock);
    fprintf(stderr, "%c (%ld.%03ld) %s: ", LETTER[level], (long)ts.tv_sec, ts.tv_nsec / 1000000, tag ? tag : "");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    pthread_mutex_unlock(&s_log_lock);
}

const char *esp_err_to_name(esp_err_t code)
{
    switch (code)
    {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_INVALID_VERSION: return "ESP_ERR_INVALID_VERSION";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    case ESP_ERR_HTTP_CONNECT: return "ESP_ERR_HTTP_CONNECT";
    case ESP_ERR_HTTP_FETCH_HEADER: return "ESP_ERR_HTTP_FETCH_HEADER";
    case ESP_ERR_HTTP_EAGAIN: return "ESP_ERR_HTTP_EAGAIN";
    case ESP_ERR_HTTP_CONNECTION_CLOSED: return "ESP_ERR_HTTP_CONNECTION_CLOSED";
    default: return "ESP_ERR_UNKNOWN";
    }
}

/* ---- random --------------------------------------------------------------- */

void esp_fill_random(void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len)
    {
        ssize_t n = getrandom(p, len, 0);
        if (n <= 0)
        {
            continue;
        }
        p += n;
        len -= (size_t)n;
    }
}

uint32_t esp_random(void)
{
    uint32_t v;
    esp_fill_random(&v, sizeof v);
    return v;
}

/* ---- restart ---------------------------------------------------------------- */

char *const *tt_self_argv; /* set by main(): how to start this program again */

void esp_restart(void)
{
    ESP_LOGI("system", "restart requested: starting the program again");
    fflush(NULL);
    if (tt_self_argv)
    {
        /* Close everything but stdin/out/err (the LAN view's listening socket,
         * MQTT, the display) so that the new run can open them again. */
        closefrom(3);
        execv("/proc/self/exe", tt_self_argv);
    }
    /* Exit status 3 tells the systemd unit to start it again. */
    _exit(3);
}

/* ---- MAC ---------------------------------------------------------------------- */

static bool read_mac_file(const char *iface, uint8_t mac[6])
{
    char path[128];
    snprintf(path, sizeof path, "/sys/class/net/%s/address", iface);
    FILE *f = fopen(path, "r");
    if (!f)
    {
        return false;
    }
    unsigned v[6];
    const int n = fscanf(f, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    fclose(f);
    if (n != 6)
    {
        return false;
    }
    unsigned sum = 0;
    for (int i = 0; i < 6; i++)
    {
        mac[i] = (uint8_t)v[i];
        sum |= v[i];
    }
    return sum != 0;
}

esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    (void)type;
    const char *forced = getenv("TT_MAC_IFACE");
    if (forced && read_mac_file(forced, mac))
    {
        return ESP_OK;
    }
    if (read_mac_file("wlan0", mac) || read_mac_file("eth0", mac))
    {
        return ESP_OK;
    }
    DIR *d = opendir("/sys/class/net");
    if (d)
    {
        struct dirent *e;
        while ((e = readdir(d)))
        {
            if (e->d_name[0] != '.' && strcmp(e->d_name, "lo") != 0 && read_mac_file(e->d_name, mac))
            {
                closedir(d);
                return ESP_OK;
            }
        }
        closedir(d);
    }
    /* No interface (a container): a fixed, locally administered address. */
    static const uint8_t FALLBACK[6] = {0x02, 0x54, 0x54, 0x00, 0x00, 0x01};
    memcpy(mac, FALLBACK, 6);
    return ESP_OK;
}

/* ---- application description --------------------------------------------------- */

const esp_app_desc_t *esp_app_get_description(void)
{
    static esp_app_desc_t d = {
        .magic_word = ESP_APP_DESC_MAGIC_WORD,
        .version = TT_VERSION,
        .project_name = "tiger_touch",
        .idf_ver = "linux",
    };
    return &d;
}

/* ---- MD5 ---------------------------------------------------------------------- */

_Static_assert(sizeof(md5_context_t) >= sizeof(mbedtls_md5_context), "md5_context_t too small");

void esp_rom_md5_init(md5_context_t *ctx)
{
    mbedtls_md5_init((mbedtls_md5_context *)ctx);
    mbedtls_md5_starts((mbedtls_md5_context *)ctx);
}

void esp_rom_md5_update(md5_context_t *ctx, const void *data, uint32_t len)
{
    mbedtls_md5_update((mbedtls_md5_context *)ctx, data, len);
}

void esp_rom_md5_final(uint8_t *digest, md5_context_t *ctx)
{
    mbedtls_md5_finish((mbedtls_md5_context *)ctx, digest);
    mbedtls_md5_free((mbedtls_md5_context *)ctx);
}

/* ---- CA store ------------------------------------------------------------------ */

static mbedtls_x509_crt s_ca;
static bool s_ca_loaded;
static pthread_once_t s_ca_once = PTHREAD_ONCE_INIT;

static void load_ca(void)
{
    static const char *const PATHS[] = {
        "/etc/ssl/certs/ca-certificates.crt", /* Debian, Raspberry Pi OS */
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
    };
    mbedtls_x509_crt_init(&s_ca);
    for (size_t i = 0; i < sizeof PATHS / sizeof PATHS[0]; i++)
    {
        if (mbedtls_x509_crt_parse_file(&s_ca, PATHS[i]) >= 0)
        {
            s_ca_loaded = true;
            return;
        }
    }
    ESP_LOGE("crt_bundle", "no system CA store found");
}

const char *tt_ca_file(void)
{
    static const char *const PATHS[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
    };
    for (size_t i = 0; i < sizeof PATHS / sizeof PATHS[0]; i++)
    {
        if (access(PATHS[i], R_OK) == 0)
        {
            return PATHS[i];
        }
    }
    return NULL;
}

esp_err_t esp_crt_bundle_attach(void *conf)
{
    if (!conf)
    {
        return ESP_OK; /* used as a flag: "verify against the CA store" */
    }
    pthread_once(&s_ca_once, load_ca);
    if (!s_ca_loaded)
    {
        return ESP_FAIL;
    }
    mbedtls_ssl_conf_ca_chain((mbedtls_ssl_config *)conf, &s_ca, NULL);
    mbedtls_ssl_conf_authmode((mbedtls_ssl_config *)conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    return ESP_OK;
}
