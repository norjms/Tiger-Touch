/* A small HTTP/1.1 server in place of esp_http_server. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "esp_log.h"

static const char *TAG = "httpd";

#define MAX_HANDLERS 16
#define MAX_RESP_HDRS 12
#define MAX_REQ_HDR 8192

typedef struct server
{
    int lfd;
    pthread_t thread;
    volatile bool stop;
    httpd_uri_t uris[MAX_HANDLERS];
    char *uri_names[MAX_HANDLERS];
    int nuris;
    int open;          /* requests being served */
    int max_open;
    pthread_mutex_t lock;
} server_t;

/* Lives with the connection: req->aux. */
typedef struct conn
{
    int fd;
    server_t *srv;
    char *headers; /* the request's header block, NUL-terminated */
    char *body;    /* what was read past the headers */
    size_t body_len, body_pos;
    const char *status;
    char *type;
    char *hk[MAX_RESP_HDRS], *hv[MAX_RESP_HDRS];
    int nh;
    bool head_sent, chunked, async, done;
} conn_t;

static const char *METHODS[] = {[HTTP_DELETE] = "DELETE", [HTTP_GET] = "GET",   [HTTP_HEAD] = "HEAD",
                                [HTTP_POST] = "POST",     [HTTP_PUT] = "PUT",   [HTTP_OPTIONS] = "OPTIONS",
                                [HTTP_PATCH] = "PATCH"};

static int method_of(const char *m)
{
    for (size_t i = 0; i < sizeof METHODS / sizeof METHODS[0]; i++)
    {
        if (METHODS[i] && strcmp(METHODS[i], m) == 0)
        {
            return (int)i;
        }
    }
    return -1;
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

static void conn_free(conn_t *c)
{
    if (c->fd >= 0)
    {
        shutdown(c->fd, SHUT_WR);
        close(c->fd);
    }
    free(c->headers);
    free(c->body);
    free(c->type);
    for (int i = 0; i < c->nh; i++)
    {
        free(c->hk[i]);
        free(c->hv[i]);
    }
    pthread_mutex_lock(&c->srv->lock);
    c->srv->open--;
    pthread_mutex_unlock(&c->srv->lock);
    free(c);
}

static bool send_head(conn_t *c, long content_len)
{
    char h[2048];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nContent-Type: %s\r\nConnection: close\r\n",
                     c->status ? c->status : HTTPD_200, c->type ? c->type : "text/html");
    for (int i = 0; i < c->nh && n < (int)sizeof h; i++)
    {
        n += snprintf(h + n, sizeof h - (size_t)n, "%s: %s\r\n", c->hk[i], c->hv[i]);
    }
    if (n < (int)sizeof h)
    {
        n += content_len >= 0 ? snprintf(h + n, sizeof h - (size_t)n, "Content-Length: %ld\r\n\r\n", content_len)
                              : snprintf(h + n, sizeof h - (size_t)n, "Transfer-Encoding: chunked\r\n\r\n");
    }
    if (n >= (int)sizeof h)
    {
        return false;
    }
    c->head_sent = true;
    return write_all(c->fd, h, (size_t)n);
}

esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status)
{
    ((conn_t *)r->aux)->status = status;
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type)
{
    conn_t *c = r->aux;
    free(c->type);
    c->type = strdup(type);
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value)
{
    conn_t *c = r->aux;
    if (c->nh >= MAX_RESP_HDRS)
    {
        return ESP_ERR_HTTPD_RESP_HDR;
    }
    c->hk[c->nh] = strdup(field);
    c->hv[c->nh] = strdup(value);
    c->nh++;
    return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t len)
{
    conn_t *c = r->aux;
    if (len == HTTPD_RESP_USE_STRLEN)
    {
        len = buf ? (ssize_t)strlen(buf) : 0;
    }
    if (!buf)
    {
        len = 0;
    }
    const bool ok = send_head(c, (long)len) && (len == 0 || write_all(c->fd, buf, (size_t)len));
    c->done = true;
    return ok ? ESP_OK : ESP_ERR_HTTPD_RESP_SEND;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t len)
{
    conn_t *c = r->aux;
    if (len == HTTPD_RESP_USE_STRLEN)
    {
        len = buf ? (ssize_t)strlen(buf) : 0;
    }
    if (!buf)
    {
        len = 0;
    }
    if (!c->head_sent)
    {
        c->chunked = true;
        if (!send_head(c, -1))
        {
            return ESP_ERR_HTTPD_RESP_SEND;
        }
    }
    char sz[24];
    const int n = snprintf(sz, sizeof sz, "%zx\r\n", (size_t)len);
    bool ok = write_all(c->fd, sz, (size_t)n) && (len == 0 || write_all(c->fd, buf, (size_t)len)) &&
              write_all(c->fd, "\r\n", 2);
    if (len == 0)
    {
        c->done = true;
    }
    return ok ? ESP_OK : ESP_ERR_HTTPD_RESP_SEND;
}

esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *str)
{
    return httpd_resp_send(r, str, HTTPD_RESP_USE_STRLEN);
}

esp_err_t httpd_resp_sendstr_chunk(httpd_req_t *r, const char *str)
{
    return httpd_resp_send_chunk(r, str, str ? HTTPD_RESP_USE_STRLEN : 0);
}

esp_err_t httpd_resp_send_err(httpd_req_t *r, int error, const char *msg)
{
    char st[48];
    snprintf(st, sizeof st, "%d Error", error);
    httpd_resp_set_status(r, error == 404 ? HTTPD_404 : error == 400 ? HTTPD_400 : HTTPD_500);
    return httpd_resp_sendstr(r, msg ? msg : st);
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t len)
{
    const char *q = strchr(r->uri, '?');
    if (!q)
    {
        return ESP_ERR_NOT_FOUND;
    }
    q++;
    if (strlen(q) >= len)
    {
        snprintf(buf, len, "%s", q);
        return ESP_ERR_HTTPD_RESULT_TRUNC;
    }
    strcpy(buf, q);
    return ESP_OK;
}

esp_err_t httpd_query_key_value(const char *qry, const char *key, char *val, size_t size)
{
    const size_t kl = strlen(key);
    const char *p = qry;
    while (p && *p)
    {
        const char *end = strchr(p, '&');
        const size_t seg = end ? (size_t)(end - p) : strlen(p);
        if (seg > kl && strncmp(p, key, kl) == 0 && p[kl] == '=')
        {
            const size_t vl = seg - kl - 1;
            const size_t n = vl < size - 1 ? vl : size - 1;
            memcpy(val, p + kl + 1, n);
            val[n] = 0;
            return vl < size ? ESP_OK : ESP_ERR_HTTPD_RESULT_TRUNC;
        }
        p = end ? end + 1 : NULL;
    }
    return ESP_ERR_NOT_FOUND;
}

static const char *find_hdr(conn_t *c, const char *field, size_t *vlen)
{
    const size_t fl = strlen(field);
    for (const char *line = strstr(c->headers, "\r\n"); line; line = strstr(line + 2, "\r\n"))
    {
        const char *s = line + 2;
        if (strncasecmp(s, field, fl) == 0 && s[fl] == ':')
        {
            s += fl + 1;
            while (*s == ' ' || *s == '\t')
            {
                s++;
            }
            const char *e = strstr(s, "\r\n");
            *vlen = e ? (size_t)(e - s) : strlen(s);
            return s;
        }
    }
    return NULL;
}

size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field)
{
    size_t vl = 0;
    return find_hdr(r->aux, field, &vl) ? vl : 0;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t size)
{
    size_t vl = 0;
    const char *v = find_hdr(r->aux, field, &vl);
    if (!v)
    {
        return ESP_ERR_NOT_FOUND;
    }
    const size_t n = vl < size - 1 ? vl : size - 1;
    memcpy(val, v, n);
    val[n] = 0;
    return vl < size ? ESP_OK : ESP_ERR_HTTPD_RESULT_TRUNC;
}

int httpd_req_recv(httpd_req_t *r, char *buf, size_t len)
{
    conn_t *c = r->aux;
    size_t left = r->content_len - c->body_pos;
    if (left == 0)
    {
        return 0;
    }
    if (len > left)
    {
        len = left;
    }
    if (c->body_pos < c->body_len)
    {
        size_t n = c->body_len - c->body_pos;
        n = n < len ? n : len;
        memcpy(buf, c->body + c->body_pos, n);
        c->body_pos += n;
        return (int)n;
    }
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n > 0)
    {
        c->body_pos += (size_t)n;
    }
    return n > 0 ? (int)n : -1;
}

esp_err_t httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out)
{
    httpd_req_t *copy = malloc(sizeof *copy);
    if (!copy)
    {
        return ESP_ERR_NO_MEM;
    }
    *copy = *r;
    ((conn_t *)r->aux)->async = true;
    *out = copy;
    return ESP_OK;
}

esp_err_t httpd_req_async_handler_complete(httpd_req_t *r)
{
    conn_t *c = r->aux;
    if (!c->head_sent)
    {
        httpd_resp_send(r, NULL, 0);
    }
    conn_free(c);
    free(r);
    return ESP_OK;
}

static void *serve(void *arg)
{
    conn_t *c = arg;
    pthread_setname_np(pthread_self(), "httpd_req");
    char *buf = malloc(MAX_REQ_HDR + 1);
    size_t got = 0;
    char *end = NULL;
    while (buf && got < MAX_REQ_HDR)
    {
        ssize_t n = recv(c->fd, buf + got, MAX_REQ_HDR - got, 0);
        if (n <= 0)
        {
            break;
        }
        got += (size_t)n;
        buf[got] = 0;
        if ((end = strstr(buf, "\r\n\r\n")) != NULL)
        {
            break;
        }
    }
    if (!end)
    {
        free(buf);
        conn_free(c);
        return NULL;
    }
    end[2] = 0; /* keep the last header's CRLF */
    c->headers = buf;
    c->body_len = got - (size_t)(end + 4 - buf);
    if (c->body_len)
    {
        c->body = malloc(c->body_len);
        memcpy(c->body, end + 4, c->body_len);
    }
    char m[12] = "", uri[512] = "";
    httpd_req_t req = {.handle = c->srv, .aux = c};
    if (sscanf(buf, "%11s %511s", m, uri) != 2)
    {
        conn_free(c);
        return NULL;
    }
    req.method = method_of(m);
    snprintf(req.uri, sizeof req.uri, "%s", uri);
    size_t vl = 0;
    const char *cl = find_hdr(c, "Content-Length", &vl);
    req.content_len = cl ? (size_t)strtoul(cl, NULL, 10) : 0;
    const size_t path_len = strcspn(uri, "?");
    const httpd_uri_t *h = NULL;
    pthread_mutex_lock(&c->srv->lock);
    for (int i = 0; i < c->srv->nuris; i++)
    {
        const httpd_uri_t *u = &c->srv->uris[i];
        if ((int)u->method == req.method && strlen(u->uri) == path_len && strncmp(u->uri, uri, path_len) == 0)
        {
            h = u;
            break;
        }
    }
    pthread_mutex_unlock(&c->srv->lock);
    if (!h)
    {
        httpd_resp_send_err(&req, 404, "Not found");
        conn_free(c);
        return NULL;
    }
    req.user_ctx = h->user_ctx;
    const esp_err_t err = h->handler(&req);
    if (c->async)
    {
        return NULL; /* finished by httpd_req_async_handler_complete */
    }
    if (err != ESP_OK && !c->head_sent)
    {
        httpd_resp_send_err(&req, 500, "Internal error");
    }
    else if (c->chunked && !c->done)
    {
        httpd_resp_send_chunk(&req, NULL, 0);
    }
    else if (!c->head_sent)
    {
        httpd_resp_send(&req, NULL, 0);
    }
    conn_free(c);
    return NULL;
}

static void *listen_loop(void *arg)
{
    server_t *s = arg;
    pthread_setname_np(pthread_self(), "httpd");
    while (!s->stop)
    {
        struct pollfd p = {.fd = s->lfd, .events = POLLIN};
        if (poll(&p, 1, 200) <= 0)
        {
            continue;
        }
        const int fd = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0)
        {
            continue;
        }
        pthread_mutex_lock(&s->lock);
        const bool full = s->open >= s->max_open;
        if (!full)
        {
            s->open++;
        }
        pthread_mutex_unlock(&s->lock);
        if (full)
        {
            close(fd);
            continue;
        }
        struct timeval tv = {.tv_sec = 10};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        conn_t *c = calloc(1, sizeof *c);
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&a, 512 * 1024); /* a screenshot is drawn on it */
        if (!c)
        {
            close(fd);
            pthread_mutex_lock(&s->lock);
            s->open--;
            pthread_mutex_unlock(&s->lock);
        }
        else
        {
            c->fd = fd;
            c->srv = s;
            if (pthread_create(&t, &a, serve, c) != 0)
            {
                conn_free(c);
            }
        }
        pthread_attr_destroy(&a);
    }
    return NULL;
}

static int bind_port(int port)
{
    /* Both IPv6 and IPv4 on one socket where the machine has IPv6; IPv4 alone
     * where it does not. */
    for (int v6 = 1; v6 >= 0; v6--)
    {
        int fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
        {
            if (v6)
            {
                continue;
            }
            return -1;
        }
        const int one = 1, zero = 0;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        int r;
        if (v6)
        {
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
            struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port), .sin6_addr = in6addr_any};
            r = bind(fd, (struct sockaddr *)&a, sizeof a);
        }
        else
        {
            struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
            r = bind(fd, (struct sockaddr *)&a, sizeof a);
        }
        if (r == 0 && listen(fd, 8) == 0)
        {
            return fd;
        }
        const int e = errno;
        close(fd);
        errno = e;
        if (!v6 || (e != EAFNOSUPPORT && e != EADDRNOTAVAIL))
        {
            return -1;
        }
    }
    return -1;
}

esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config)
{
    server_t *s = calloc(1, sizeof *s);
    if (!s)
    {
        return ESP_ERR_NO_MEM;
    }
    int port = config->server_port;
    const char *env = getenv("TT_HTTP_PORT");
    if (env && atoi(env) > 0)
    {
        port = atoi(env);
    }
    s->lfd = bind_port(port);
    if (s->lfd < 0 && errno == EACCES && port < 1024)
    {
        /* Port 80 wants CAP_NET_BIND_SERVICE (the systemd unit grants it). */
        ESP_LOGW(TAG, "port %d needs privileges: serving on 8080 instead", port);
        port = 8080;
        s->lfd = bind_port(port);
    }
    if (s->lfd < 0)
    {
        ESP_LOGE(TAG, "cannot listen on port %d: %s", port, strerror(errno));
        free(s);
        return ESP_FAIL;
    }
    s->max_open = config->max_open_sockets ? config->max_open_sockets : 7;
    pthread_mutex_init(&s->lock, NULL);
    if (pthread_create(&s->thread, NULL, listen_loop, s) != 0)
    {
        close(s->lfd);
        free(s);
        return ESP_ERR_HTTPD_TASK;
    }
    ESP_LOGI(TAG, "listening on port %d", port);
    *handle = s;
    return ESP_OK;
}

esp_err_t httpd_stop(httpd_handle_t handle)
{
    server_t *s = handle;
    if (!s)
    {
        return ESP_ERR_INVALID_ARG;
    }
    s->stop = true;
    pthread_join(s->thread, NULL);
    close(s->lfd);
    /* Requests still being served keep a pointer to the server: it is left
     * in place (a few hundred bytes per stop). */
    return ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *u)
{
    server_t *s = handle;
    pthread_mutex_lock(&s->lock);
    if (s->nuris >= MAX_HANDLERS)
    {
        pthread_mutex_unlock(&s->lock);
        return ESP_ERR_HTTPD_HANDLERS_FULL;
    }
    s->uri_names[s->nuris] = strdup(u->uri);
    s->uris[s->nuris] = *u;
    s->uris[s->nuris].uri = s->uri_names[s->nuris];
    s->nuris++;
    pthread_mutex_unlock(&s->lock);
    return ESP_OK;
}
