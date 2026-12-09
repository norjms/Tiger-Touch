/* esp_http_client over libcurl. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <curl/curl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "http_client";

const char *tt_ca_file(void);

struct tt_http_client
{
    CURL *curl;
    struct curl_slist *headers;
    esp_http_client_config_t cfg;
    char *url;
    char *post;
    long post_len;
    esp_http_client_method_t method;
    int status;
    int64_t content_length;
    /* streaming (open / fetch_headers / read): the whole answer is fetched by
     * perform into this buffer and handed out by read. */
    bool streaming;
    char *body;
    size_t body_len, body_cap, body_pos;
    bool complete;
};

static pthread_once_t s_once = PTHREAD_ONCE_INIT;

static void global_init(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

static void emit(esp_http_client_handle_t c, esp_http_client_event_id_t id, void *data, int len)
{
    if (!c->cfg.event_handler)
    {
        return;
    }
    esp_http_client_event_t e = {
        .event_id = id,
        .client = c,
        .data = data,
        .data_len = len,
        .user_data = c->cfg.user_data,
    };
    c->cfg.event_handler(&e);
}

static size_t on_body(char *ptr, size_t size, size_t n, void *ud)
{
    esp_http_client_handle_t c = ud;
    const size_t len = size * n;
    if (c->streaming)
    {
        if (c->body_len + len + 1 > c->body_cap)
        {
            size_t nc = c->body_cap ? c->body_cap * 2 : 16384;
            while (nc < c->body_len + len + 1)
            {
                nc *= 2;
            }
            char *nb = realloc(c->body, nc);
            if (!nb)
            {
                return 0;
            }
            c->body = nb;
            c->body_cap = nc;
        }
        memcpy(c->body + c->body_len, ptr, len);
        c->body_len += len;
        return len;
    }
    if (c->cfg.event_handler)
    {
        esp_http_client_event_t e = {
            .event_id = HTTP_EVENT_ON_DATA,
            .client = c,
            .data = ptr,
            .data_len = (int)len,
            .user_data = c->cfg.user_data,
        };
        if (c->cfg.event_handler(&e) != ESP_OK)
        {
            return 0; /* the handler gave up: abort the transfer */
        }
    }
    return len;
}

static size_t on_header(char *ptr, size_t size, size_t n, void *ud)
{
    esp_http_client_handle_t c = ud;
    const size_t len = size * n;
    if (len >= 5 && strncmp(ptr, "HTTP/", 5) == 0)
    {
        /* A new answer begins (a Digest exchange has two): ESP-IDF says
         * HEADERS_SENT before each, and the handlers reset on it. */
        emit(c, HTTP_EVENT_HEADERS_SENT, NULL, 0);
        return len;
    }
    const char *colon = memchr(ptr, ':', len);
    if (colon && c->cfg.event_handler)
    {
        char key[128], val[1024];
        size_t kl = (size_t)(colon - ptr);
        kl = kl < sizeof key - 1 ? kl : sizeof key - 1;
        memcpy(key, ptr, kl);
        key[kl] = 0;
        const char *v = colon + 1;
        while (v < ptr + len && (*v == ' ' || *v == '\t'))
        {
            v++;
        }
        size_t vl = (size_t)(ptr + len - v);
        while (vl && (v[vl - 1] == '\r' || v[vl - 1] == '\n'))
        {
            vl--;
        }
        vl = vl < sizeof val - 1 ? vl : sizeof val - 1;
        memcpy(val, v, vl);
        val[vl] = 0;
        esp_http_client_event_t e = {
            .event_id = HTTP_EVENT_ON_HEADER,
            .client = c,
            .user_data = c->cfg.user_data,
            .header_key = key,
            .header_value = val,
        };
        c->cfg.event_handler(&e);
    }
    return len;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config)
{
    pthread_once(&s_once, global_init);
    if (!config || !config->url)
    {
        return NULL;
    }
    esp_http_client_handle_t c = calloc(1, sizeof *c);
    if (!c)
    {
        return NULL;
    }
    c->cfg = *config;
    c->curl = curl_easy_init();
    c->url = strdup(config->url);
    c->method = config->method;
    if (!c->curl || !c->url)
    {
        esp_http_client_cleanup(c);
        return NULL;
    }
    return c;
}

esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *url)
{
    char *u = strdup(url);
    if (!u)
    {
        return ESP_ERR_NO_MEM;
    }
    free(c->url);
    c->url = u;
    return ESP_OK;
}

esp_err_t esp_http_client_set_method(esp_http_client_handle_t c, esp_http_client_method_t method)
{
    c->method = method;
    return ESP_OK;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value)
{
    esp_http_client_delete_header(c, key);
    size_t n = strlen(key) + strlen(value) + 3;
    char *line = malloc(n);
    if (!line)
    {
        return ESP_ERR_NO_MEM;
    }
    snprintf(line, n, "%s: %s", key, value);
    struct curl_slist *l = curl_slist_append(c->headers, line);
    free(line);
    if (!l)
    {
        return ESP_ERR_NO_MEM;
    }
    c->headers = l;
    return ESP_OK;
}

esp_err_t esp_http_client_delete_header(esp_http_client_handle_t c, const char *key)
{
    const size_t kl = strlen(key);
    struct curl_slist *keep = NULL;
    for (struct curl_slist *s = c->headers; s; s = s->next)
    {
        if (!(strncasecmp(s->data, key, kl) == 0 && s->data[kl] == ':'))
        {
            keep = curl_slist_append(keep, s->data);
        }
    }
    curl_slist_free_all(c->headers);
    c->headers = keep;
    return ESP_OK;
}

esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *data, int len)
{
    free(c->post);
    c->post = NULL;
    c->post_len = 0;
    if (data && len >= 0)
    {
        c->post = malloc((size_t)len + 1);
        if (!c->post)
        {
            return ESP_ERR_NO_MEM;
        }
        memcpy(c->post, data, (size_t)len);
        c->post[len] = 0;
        c->post_len = len;
    }
    return ESP_OK;
}

esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t c, int timeout_ms)
{
    c->cfg.timeout_ms = timeout_ms;
    return ESP_OK;
}

static void setup(esp_http_client_handle_t c)
{
    CURL *h = c->curl;
    curl_easy_reset(h);
    curl_easy_setopt(h, CURLOPT_URL, c->url);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, c);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, c);
    const long to = c->cfg.timeout_ms > 0 ? c->cfg.timeout_ms : 5000;
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, to);
    /* esp_http_client's timeout is per socket operation; a whole transfer
     * may take longer, so cap it generously and abort on a stall instead. */
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, (to + 999) / 1000);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, c->cfg.disable_auto_redirect ? 0L : 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, c->cfg.max_redirection_count > 0 ? (long)c->cfg.max_redirection_count : 10L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, c->cfg.user_agent ? c->cfg.user_agent : "ESP32 HTTP Client/1.0");
    if (!c->cfg.keep_alive_enable)
    {
        curl_easy_setopt(h, CURLOPT_FORBID_REUSE, 1L);
    }
    if (c->cfg.username)
    {
        curl_easy_setopt(h, CURLOPT_USERNAME, c->cfg.username);
        curl_easy_setopt(h, CURLOPT_PASSWORD, c->cfg.password ? c->cfg.password : "");
        curl_easy_setopt(h, CURLOPT_HTTPAUTH,
                         c->cfg.auth_type == HTTP_AUTH_TYPE_DIGEST ? (long)CURLAUTH_DIGEST : (long)CURLAUTH_BASIC);
    }
    /* TLS: the system store, a given PEM, or no verification when the caller
     * attached neither and asked to skip the name check (printers' own
     * self-signed certificates). */
    if (c->cfg.cert_pem)
    {
        struct curl_blob b = {.data = (void *)c->cfg.cert_pem,
                              .len = c->cfg.cert_len ? c->cfg.cert_len : strlen(c->cfg.cert_pem),
                              .flags = CURL_BLOB_COPY};
        curl_easy_setopt(h, CURLOPT_CAINFO_BLOB, &b);
    }
    else
    {
        const char *ca = tt_ca_file();
        if (ca)
        {
            curl_easy_setopt(h, CURLOPT_CAINFO, ca);
        }
    }
    if (c->cfg.skip_cert_common_name_check && !c->cfg.crt_bundle_attach && !c->cfg.cert_pem)
    {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    else if (c->cfg.skip_cert_common_name_check)
    {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    struct curl_slist *hdrs = c->headers;
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    switch (c->method)
    {
    case HTTP_METHOD_POST:
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, c->post ? c->post : "");
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, c->post ? c->post_len : 0L);
        break;
    case HTTP_METHOD_PUT:
    case HTTP_METHOD_PATCH:
    case HTTP_METHOD_DELETE:
    case HTTP_METHOD_OPTIONS:
    {
        static const char *const NAMES[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"};
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, NAMES[c->method]);
        if (c->post)
        {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, c->post);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, c->post_len);
        }
        break;
    }
    case HTTP_METHOD_HEAD:
        curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
        break;
    default:
        curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
        break;
    }
}

esp_err_t esp_http_client_perform(esp_http_client_handle_t c)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    setup(c);
    c->status = 0;
    c->complete = false;
    const CURLcode r = curl_easy_perform(c->curl);
    long code = 0;
    curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &code);
    c->status = (int)code;
    curl_off_t cl = -1;
    curl_easy_getinfo(c->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
    c->content_length = (int64_t)cl;
    if (r != CURLE_OK)
    {
        ESP_LOGD(TAG, "%s: %s", c->url, curl_easy_strerror(r));
        emit(c, HTTP_EVENT_ERROR, NULL, 0);
        switch (r)
        {
        case CURLE_OPERATION_TIMEDOUT:
            return ESP_ERR_HTTP_EAGAIN;
        case CURLE_COULDNT_CONNECT:
        case CURLE_COULDNT_RESOLVE_HOST:
            return ESP_ERR_HTTP_CONNECT;
        case CURLE_WRITE_ERROR:
            return ESP_FAIL;
        default:
            return ESP_ERR_HTTP_CONNECT;
        }
    }
    c->complete = true;
    emit(c, HTTP_EVENT_ON_FINISH, NULL, 0);
    emit(c, HTTP_EVENT_DISCONNECTED, NULL, 0);
    return ESP_OK;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c)
{
    return c ? c->status : -1;
}

int64_t esp_http_client_get_content_length(esp_http_client_handle_t c)
{
    return c ? c->content_length : -1;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    (void)write_len;
    c->streaming = true;
    c->body_len = c->body_pos = 0;
    return ESP_OK;
}

int esp_http_client_write(esp_http_client_handle_t c, const char *buffer, int len)
{
    const size_t old = c->post ? (size_t)c->post_len : 0;
    char *n = realloc(c->post, old + (size_t)len + 1);
    if (!n)
    {
        return -1;
    }
    memcpy(n + old, buffer, (size_t)len);
    c->post = n;
    c->post_len = (long)(old + (size_t)len);
    n[c->post_len] = 0;
    return len;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (esp_http_client_perform(c) != ESP_OK)
    {
        return -1;
    }
    return (int64_t)c->body_len;
}

int esp_http_client_read(esp_http_client_handle_t c, char *buffer, int len)
{
    const size_t left = c->body_len - c->body_pos;
    const size_t n = left < (size_t)len ? left : (size_t)len;
    memcpy(buffer, c->body + c->body_pos, n);
    c->body_pos += n;
    return (int)n;
}

bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c)
{
    return c->complete && c->body_pos == c->body_len;
}

esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c)
{
    char *loc = NULL;
    curl_easy_getinfo(c->curl, CURLINFO_REDIRECT_URL, &loc);
    return loc ? esp_http_client_set_url(c, loc) : ESP_FAIL;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    (void)c;
    return ESP_OK;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (c->curl)
    {
        curl_easy_cleanup(c->curl);
    }
    curl_slist_free_all(c->headers);
    free(c->url);
    if (c->post)
    {
        memset(c->post, 0, (size_t)c->post_len); /* may hold a password */
    }
    free(c->post);
    free(c->body);
    free(c);
    return ESP_OK;
}
