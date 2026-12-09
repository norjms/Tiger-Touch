/* A small RFC 6455 client (ws:// only) in place of esp_websocket_client. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_websocket_client.h"
#include "mbedtls/base64.h"

static const char *TAG = "websocket";

esp_event_base_t const WEBSOCKET_EVENTS = "WEBSOCKET_EVENTS";

#define MAX_FRAME (4 * 1024 * 1024)

struct tt_ws_client
{
    esp_websocket_client_config_t cfg;
    char *uri, *host, *path, *headers, *subprotocol;
    int port;
    esp_event_handler_t handler;
    void *handler_arg;
    int event_mask; /* -1: all */

    pthread_t thread;
    bool started, stop;
    pthread_mutex_t lock;  /* fields below, and the wait */
    pthread_cond_t wake;
    pthread_mutex_t tx;    /* one writer at a time */
    int fd;
    bool connected;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void emit(struct tt_ws_client *c, esp_websocket_event_id_t id, const char *data, int len, uint8_t op)
{
    if (!c->handler || (c->event_mask != WEBSOCKET_EVENT_ANY && c->event_mask != (int)id))
    {
        return;
    }
    esp_websocket_event_data_t d = {
        .data_ptr = data,
        .data_len = len,
        .fin = true,
        .op_code = op,
        .client = c,
        .user_context = c->cfg.user_context,
        .payload_len = len,
        .payload_offset = 0,
    };
    c->handler(c->handler_arg, WEBSOCKET_EVENTS, id, &d);
}

static char *dup_or_null(const char *s)
{
    return s ? strdup(s) : NULL;
}

/* ws://host[:port][/path] with host possibly [v6]. */
static bool parse_uri(struct tt_ws_client *c)
{
    const char *u = c->uri;
    if (strncasecmp(u, "ws://", 5) != 0)
    {
        ESP_LOGE(TAG, "only ws:// is supported here: %s", u);
        return false;
    }
    u += 5;
    const char *hs = u, *he;
    if (*u == '[')
    {
        hs = u + 1;
        he = strchr(hs, ']');
        if (!he)
        {
            return false;
        }
        u = he + 1;
    }
    else
    {
        he = u + strcspn(u, ":/");
        u = he;
    }
    c->host = strndup(hs, (size_t)(he - hs));
    c->port = 80;
    if (*u == ':')
    {
        c->port = atoi(u + 1);
        u += 1 + strspn(u + 1, "0123456789");
    }
    c->path = strdup(*u == '/' ? u : "/");
    if (c->cfg.port > 0)
    {
        c->port = c->cfg.port;
    }
    return c->host && c->path;
}

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *config)
{
    if (!config || !config->uri)
    {
        return NULL;
    }
    struct tt_ws_client *c = calloc(1, sizeof *c);
    if (!c)
    {
        return NULL;
    }
    c->cfg = *config;
    c->uri = strdup(config->uri);
    c->headers = dup_or_null(config->headers);
    c->subprotocol = dup_or_null(config->subprotocol);
    c->fd = -1;
    c->event_mask = WEBSOCKET_EVENT_ANY;
    pthread_mutex_init(&c->lock, NULL);
    pthread_mutex_init(&c->tx, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&c->wake, &ca);
    pthread_condattr_destroy(&ca);
    if (!c->uri || !parse_uri(c))
    {
        esp_websocket_client_destroy(c);
        return NULL;
    }
    if (c->cfg.reconnect_timeout_ms <= 0)
    {
        c->cfg.reconnect_timeout_ms = 10000;
    }
    if (c->cfg.network_timeout_ms <= 0)
    {
        c->cfg.network_timeout_ms = 10000;
    }
    if (c->cfg.ping_interval_sec == 0)
    {
        c->cfg.ping_interval_sec = 10;
    }
    if (c->cfg.pingpong_timeout_sec <= 0)
    {
        c->cfg.pingpong_timeout_sec = 120;
    }
    return c;
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t c, esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *handler_args)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    c->handler = handler;
    c->handler_arg = handler_args;
    c->event_mask = event;
    return ESP_OK;
}

static int dial(const char *host, int port, int timeout_ms)
{
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *res = NULL;
    if (getaddrinfo(host, ps, &hints, &res) != 0)
    {
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *a = res; a; a = a->ai_next)
    {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0)
        {
            continue;
        }
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0)
        {
            break;
        }
        if (errno == EINPROGRESS)
        {
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int err = 0;
            socklen_t el = sizeof err;
            if (poll(&p, 1, timeout_ms) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0)
            {
                break;
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0)
    {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    return fd;
}

static bool write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len)
    {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len)
    {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool handshake(struct tt_ws_client *c, int fd)
{
    uint8_t raw[16];
    esp_fill_random(raw, sizeof raw);
    unsigned char key[32];
    size_t kl = 0;
    mbedtls_base64_encode(key, sizeof key, &kl, raw, sizeof raw);
    key[kl] = 0;
    char hostport[300];
    if (strchr(c->host, ':'))
    {
        snprintf(hostport, sizeof hostport, "[%s]:%d", c->host, c->port);
    }
    else
    {
        snprintf(hostport, sizeof hostport, "%s:%d", c->host, c->port);
    }
    char req[2048];
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nUser-Agent: %s\r\n%s%s%s%s",
                     c->path, hostport, key, c->cfg.user_agent ? c->cfg.user_agent : "ESP32 Websocket Client",
                     c->subprotocol ? "Sec-WebSocket-Protocol: " : "", c->subprotocol ? c->subprotocol : "",
                     c->subprotocol ? "\r\n" : "", c->headers ? c->headers : "");
    if (n <= 0 || n >= (int)sizeof req - 3)
    {
        return false;
    }
    n += snprintf(req + n, sizeof req - (size_t)n, "\r\n");
    if (!write_all(fd, req, (size_t)n))
    {
        return false;
    }
    char resp[4096];
    size_t got = 0;
    while (got < sizeof resp - 1)
    {
        ssize_t r = recv(fd, resp + got, 1, 0); /* byte by byte: frames may follow the headers */
        if (r <= 0)
        {
            return false;
        }
        got++;
        if (got >= 4 && memcmp(resp + got - 4, "\r\n\r\n", 4) == 0)
        {
            break;
        }
    }
    resp[got] = 0;
    if (strncmp(resp, "HTTP/1.1 101", 12) != 0 && strncmp(resp, "HTTP/1.0 101", 12) != 0)
    {
        ESP_LOGW(TAG, "%s: upgrade refused: %.40s", c->uri, resp);
        return false;
    }
    return true;
}

static int send_frame(struct tt_ws_client *c, uint8_t op, const char *data, int len)
{
    if (len < 0)
    {
        return -1;
    }
    uint8_t hdr[14];
    size_t hl = 0;
    hdr[hl++] = 0x80 | op;
    if (len < 126)
    {
        hdr[hl++] = 0x80 | (uint8_t)len;
    }
    else if (len < 65536)
    {
        hdr[hl++] = 0x80 | 126;
        hdr[hl++] = (uint8_t)(len >> 8);
        hdr[hl++] = (uint8_t)len;
    }
    else
    {
        hdr[hl++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--)
        {
            hdr[hl++] = (uint8_t)((uint64_t)len >> (8 * i));
        }
    }
    uint8_t mask[4];
    esp_fill_random(mask, 4);
    memcpy(hdr + hl, mask, 4);
    hl += 4;
    char *body = malloc((size_t)len + 1);
    if (!body)
    {
        return -1;
    }
    for (int i = 0; i < len; i++)
    {
        body[i] = (char)(data[i] ^ mask[i & 3]);
    }
    pthread_mutex_lock(&c->tx);
    pthread_mutex_lock(&c->lock);
    const int fd = c->connected ? c->fd : -1;
    pthread_mutex_unlock(&c->lock);
    bool ok = fd >= 0 && write_all(fd, hdr, hl) && write_all(fd, body, (size_t)len);
    pthread_mutex_unlock(&c->tx);
    free(body);
    return ok ? len : -1;
}

/* Waits up to ms, or until stop. Returns false when stopping. */
static bool nap(struct tt_ws_client *c, int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&c->lock);
    while (!c->stop && pthread_cond_timedwait(&c->wake, &c->lock, &ts) == 0)
    {
    }
    const bool go = !c->stop;
    pthread_mutex_unlock(&c->lock);
    return go;
}

/* One session: frames until the connection ends. */
static void session(struct tt_ws_client *c, int fd)
{
    int64_t last_ping = now_ms(), last_pong = now_ms();
    char *msg = NULL;
    size_t cap = 0;
    for (;;)
    {
        pthread_mutex_lock(&c->lock);
        const bool stop = c->stop;
        pthread_mutex_unlock(&c->lock);
        if (stop)
        {
            uint8_t close_frame[6] = {0x88, 0x80, 0, 0, 0, 0};
            pthread_mutex_lock(&c->tx);
            write_all(fd, close_frame, sizeof close_frame);
            pthread_mutex_unlock(&c->tx);
            break;
        }
        const int64_t t = now_ms();
        if (t - last_ping >= (int64_t)c->cfg.ping_interval_sec * 1000)
        {
            send_frame(c, 0x9, "", 0);
            last_ping = t;
        }
        if (!c->cfg.disable_pingpong_discon && t - last_pong > (int64_t)c->cfg.pingpong_timeout_sec * 1000)
        {
            ESP_LOGW(TAG, "%s: no pong for %d s", c->uri, c->cfg.pingpong_timeout_sec);
            break;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        const int pr = poll(&p, 1, 500);
        if (pr < 0 && errno == EINTR)
        {
            continue;
        }
        if (pr <= 0)
        {
            continue;
        }
        uint8_t h[2];
        if (!read_all(fd, h, 2))
        {
            break;
        }
        const uint8_t op = h[0] & 0x0f;
        uint64_t len = h[1] & 0x7f;
        if (len == 126)
        {
            uint8_t e[2];
            if (!read_all(fd, e, 2))
            {
                break;
            }
            len = ((uint64_t)e[0] << 8) | e[1];
        }
        else if (len == 127)
        {
            uint8_t e[8];
            if (!read_all(fd, e, 8))
            {
                break;
            }
            len = 0;
            for (int i = 0; i < 8; i++)
            {
                len = (len << 8) | e[i];
            }
        }
        uint8_t mask[4] = {0};
        const bool masked = (h[1] & 0x80) != 0;
        if (masked && !read_all(fd, mask, 4))
        {
            break;
        }
        if (len > MAX_FRAME)
        {
            ESP_LOGW(TAG, "%s: frame of %llu bytes refused", c->uri, (unsigned long long)len);
            break;
        }
        if (len + 1 > cap)
        {
            char *nb = realloc(msg, (size_t)len + 1);
            if (!nb)
            {
                break;
            }
            msg = nb;
            cap = (size_t)len + 1;
        }
        if (len && !read_all(fd, msg, (size_t)len))
        {
            break;
        }
        if (masked)
        {
            for (uint64_t i = 0; i < len; i++)
            {
                msg[i] ^= (char)mask[i & 3];
            }
        }
        msg[len] = 0;
        last_pong = now_ms(); /* any traffic shows the peer is there */
        if (op == 0x9)
        {
            send_frame(c, 0xA, msg, (int)len);
        }
        else if (op == 0x8)
        {
            send_frame(c, 0x8, msg, len >= 2 ? 2 : 0);
            emit(c, WEBSOCKET_EVENT_CLOSED, NULL, 0, op);
            free(msg);
            return;
        }
        else if (op != 0xA)
        {
            emit(c, WEBSOCKET_EVENT_DATA, msg, (int)len, op);
        }
    }
    free(msg);
    emit(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
}

static void *run(void *arg)
{
    struct tt_ws_client *c = arg;
    pthread_setname_np(pthread_self(), "websocket");
    emit(c, WEBSOCKET_EVENT_BEGIN, NULL, 0, 0);
    for (;;)
    {
        pthread_mutex_lock(&c->lock);
        const bool stop = c->stop;
        pthread_mutex_unlock(&c->lock);
        if (stop)
        {
            break;
        }
        emit(c, WEBSOCKET_EVENT_BEFORE_CONNECT, NULL, 0, 0);
        int fd = dial(c->host, c->port, c->cfg.network_timeout_ms);
        if (fd >= 0 && !handshake(c, fd))
        {
            close(fd);
            fd = -1;
        }
        if (fd < 0)
        {
            ESP_LOGD(TAG, "%s: could not connect", c->uri);
            emit(c, WEBSOCKET_EVENT_ERROR, NULL, 0, 0);
            emit(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
        }
        else
        {
            /* the receive timeout is only for the handshake now */
            struct timeval tv = {0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            pthread_mutex_lock(&c->lock);
            c->fd = fd;
            c->connected = true;
            pthread_mutex_unlock(&c->lock);
            emit(c, WEBSOCKET_EVENT_CONNECTED, NULL, 0, 0);
            session(c, fd);
            pthread_mutex_lock(&c->tx);
            pthread_mutex_lock(&c->lock);
            c->connected = false;
            c->fd = -1;
            pthread_mutex_unlock(&c->lock);
            pthread_mutex_unlock(&c->tx);
            close(fd);
        }
        if (c->cfg.disable_auto_reconnect || !nap(c, c->cfg.reconnect_timeout_ms))
        {
            break;
        }
    }
    emit(c, WEBSOCKET_EVENT_FINISH, NULL, 0, 0);
    return NULL;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c)
{
    if (!c || c->started)
    {
        return ESP_FAIL;
    }
    c->stop = false;
    if (pthread_create(&c->thread, NULL, run, c) != 0)
    {
        return ESP_FAIL;
    }
    c->started = true;
    return ESP_OK;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c)
{
    if (!c || !c->started)
    {
        return ESP_FAIL;
    }
    if (pthread_equal(pthread_self(), c->thread))
    {
        ESP_LOGE(TAG, "stop called from the client's own handler");
        return ESP_FAIL;
    }
    pthread_mutex_lock(&c->lock);
    c->stop = true;
    pthread_cond_broadcast(&c->wake);
    pthread_mutex_unlock(&c->lock);
    pthread_join(c->thread, NULL);
    c->started = false;
    return ESP_OK;
}

esp_err_t esp_websocket_client_close(esp_websocket_client_handle_t c, TickType_t timeout)
{
    (void)timeout;
    return esp_websocket_client_stop(c);
}

esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t c)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (c->started)
    {
        esp_websocket_client_stop(c);
    }
    pthread_mutex_destroy(&c->lock);
    pthread_mutex_destroy(&c->tx);
    pthread_cond_destroy(&c->wake);
    free(c->uri);
    free(c->host);
    free(c->path);
    free(c->headers);
    free(c->subprotocol);
    free(c);
    return ESP_OK;
}

int esp_websocket_client_send_text(esp_websocket_client_handle_t c, const char *data, int len, TickType_t timeout)
{
    (void)timeout;
    return c ? send_frame(c, 0x1, data, len) : -1;
}

int esp_websocket_client_send_bin(esp_websocket_client_handle_t c, const char *data, int len, TickType_t timeout)
{
    (void)timeout;
    return c ? send_frame(c, 0x2, data, len) : -1;
}

bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c)
{
    if (!c)
    {
        return false;
    }
    pthread_mutex_lock(&c->lock);
    const bool r = c->connected;
    pthread_mutex_unlock(&c->lock);
    return r;
}
