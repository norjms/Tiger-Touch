/* esp-mqtt on libmosquitto, with its TLS done by an OpenSSL context built here
 * so that each of Tiger Touch's cases keeps its meaning:
 *  - crt_bundle_attach = esp_crt_bundle_attach: the system CA store;
 *  - another crt_bundle_attach (Anycubic's cloud): the hook fills an mbedTLS
 *    configuration as on the ESP32, and its CA chain is carried over, with
 *    SHA-1 signatures allowed as the hook allows them;
 *  - skip_cert_common_name_check alone (a printer's own self-signed
 *    certificate on the LAN): no verification, as esp-tls does then. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include <errno.h>
#include <mosquitto.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "mbedtls/ssl.h"
#include "mbedtls/version.h"
#include "mbedtls/x509_crt.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_client";

esp_event_base_t const MQTT_EVENTS = "MQTT_EVENTS";

const char *tt_ca_file(void);

/* Owned copies of the configuration's strings. */
typedef struct
{
    esp_mqtt_client_config_t c;
    char *s[16];
    int n;
} cfg_copy_t;

struct tt_mqtt_client
{
    pthread_mutex_t lock;
    pthread_cond_t wake;
    cfg_copy_t cfg;
    esp_event_handler_t handler;
    void *handler_arg;
    int event_mask;

    pthread_t thread;
    bool started, stop;
    struct mosquitto *m; /* the current session, under lock */
    bool connected;
    bool refused; /* this session's CONNACK said no */
    bool tls;
    cfg_copy_t *retired; /* configurations a running session may still point at */
    int nretired;
    char host[256];
    int port;
};

static void cfg_free(cfg_copy_t *k)
{
    for (int i = 0; i < k->n; i++)
    {
        if (k->s[i])
        {
            memset(k->s[i], 0, strlen(k->s[i])); /* passwords and keys */
            free(k->s[i]);
        }
    }
    memset(k, 0, sizeof *k);
}

static const char *keep(cfg_copy_t *k, const char *s, size_t len)
{
    if (!s || k->n >= (int)(sizeof k->s / sizeof k->s[0]))
    {
        return NULL;
    }
    char *d = len ? strndup(s, len) : strdup(s);
    k->s[k->n++] = d;
    return d;
}

static void cfg_set(cfg_copy_t *k, const esp_mqtt_client_config_t *src)
{
    cfg_copy_t n = {.c = *src};
    esp_mqtt_client_config_t *c = &n.c;
    c->broker.address.uri = keep(&n, src->broker.address.uri, 0);
    c->broker.address.hostname = keep(&n, src->broker.address.hostname, 0);
    c->broker.address.path = keep(&n, src->broker.address.path, 0);
    c->broker.verification.certificate = keep(&n, src->broker.verification.certificate, src->broker.verification.certificate_len);
    c->broker.verification.common_name = keep(&n, src->broker.verification.common_name, 0);
    c->credentials.username = keep(&n, src->credentials.username, 0);
    c->credentials.client_id = keep(&n, src->credentials.client_id, 0);
    c->credentials.authentication.password = keep(&n, src->credentials.authentication.password, 0);
    c->credentials.authentication.certificate =
        keep(&n, src->credentials.authentication.certificate, src->credentials.authentication.certificate_len);
    c->credentials.authentication.key = keep(&n, src->credentials.authentication.key, src->credentials.authentication.key_len);
    c->session.last_will.topic = keep(&n, src->session.last_will.topic, 0);
    c->session.last_will.msg = keep(&n, src->session.last_will.msg, (size_t)src->session.last_will.msg_len);
    c->broker.verification.alpn_protos = NULL;
    c->credentials.authentication.key_password = NULL;
    if (c->network.reconnect_timeout_ms <= 0)
    {
        c->network.reconnect_timeout_ms = 10000;
    }
    if (c->network.timeout_ms <= 0)
    {
        c->network.timeout_ms = 10000;
    }
    if (c->session.keepalive <= 0)
    {
        c->session.keepalive = 120;
    }
    cfg_free(k);
    *k = n;
}

static void emit(esp_mqtt_client_handle_t c, esp_mqtt_event_t *ev)
{
    if (!c->handler || (c->event_mask != MQTT_EVENT_ANY && c->event_mask != (int)ev->event_id))
    {
        return;
    }
    ev->client = c;
    c->handler(c->handler_arg, MQTT_EVENTS, ev->event_id, ev);
}

static void emit_simple(esp_mqtt_client_handle_t c, esp_mqtt_event_id_t id)
{
    esp_mqtt_event_t ev = {.event_id = id};
    emit(c, &ev);
}

/* scheme://host[:port][/path] */
static bool parse_uri(esp_mqtt_client_handle_t c)
{
    const esp_mqtt_client_config_t *k = &c->cfg.c;
    const char *u = k->broker.address.uri;
    c->tls = k->broker.address.transport == MQTT_TRANSPORT_OVER_SSL;
    c->port = 0;
    c->host[0] = 0;
    if (u)
    {
        const char *sep = strstr(u, "://");
        if (!sep)
        {
            return false;
        }
        const size_t sl = (size_t)(sep - u);
        if ((sl == 5 && strncasecmp(u, "mqtts", 5) == 0) || (sl == 3 && strncasecmp(u, "ssl", 3) == 0))
        {
            c->tls = true;
        }
        else if (!((sl == 4 && strncasecmp(u, "mqtt", 4) == 0) || (sl == 3 && strncasecmp(u, "tcp", 3) == 0)))
        {
            ESP_LOGE(TAG, "unsupported broker address: %s", u);
            return false;
        }
        u = sep + 3;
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
        snprintf(c->host, sizeof c->host, "%.*s", (int)(he - hs), hs);
        if (*u == ':')
        {
            c->port = atoi(u + 1);
        }
    }
    else if (k->broker.address.hostname)
    {
        snprintf(c->host, sizeof c->host, "%s", k->broker.address.hostname);
    }
    if (k->broker.address.port)
    {
        c->port = (int)k->broker.address.port;
    }
    if (!c->port)
    {
        c->port = c->tls ? 8883 : 1883;
    }
    return c->host[0] != 0;
}

static bool add_pem_cas(X509_STORE *st, const char *pem)
{
    BIO *b = BIO_new_mem_buf(pem, -1);
    bool any = false;
    X509 *x;
    while (b && (x = PEM_read_bio_X509(b, NULL, NULL, NULL)) != NULL)
    {
        any = X509_STORE_add_cert(st, x) == 1 || any;
        X509_free(x);
    }
    BIO_free(b);
    ERR_clear_error();
    return any;
}

/* The TLS context for this session, or NULL on failure. */
static SSL_CTX *make_ctx(esp_mqtt_client_handle_t c)
{
    const esp_mqtt_client_config_t *k = &c->cfg.c;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx)
    {
        return NULL;
    }
    bool verify = true;
    if (k->broker.verification.crt_bundle_attach == esp_crt_bundle_attach)
    {
        const char *ca = tt_ca_file();
        if (!ca || SSL_CTX_load_verify_locations(ctx, ca, NULL) != 1)
        {
            SSL_CTX_set_default_verify_paths(ctx);
        }
    }
    else if (k->broker.verification.crt_bundle_attach)
    {
        /* Run the hook on an mbedTLS configuration, as esp-tls does, and
         * carry over the CA chain it names. Its certificate profile allows
         * SHA-1: security level 0 does the same here. */
        mbedtls_ssl_config conf;
        mbedtls_ssl_config_init(&conf);
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        k->broker.verification.crt_bundle_attach(&conf);
        X509_STORE *st = SSL_CTX_get_cert_store(ctx);
        int n = 0;
        for (const mbedtls_x509_crt *crt = conf.ca_chain; crt && crt->raw.p; crt = crt->next)
        {
            const unsigned char *p = crt->raw.p;
            X509 *x = d2i_X509(NULL, &p, (long)crt->raw.len);
            if (x)
            {
                n += X509_STORE_add_cert(st, x) == 1;
                X509_free(x);
            }
        }
        mbedtls_ssl_config_free(&conf);
        SSL_CTX_set_security_level(ctx, 0);
        if (!n)
        {
            ESP_LOGW(TAG, "the TLS hook named no CA: using the system store");
            SSL_CTX_set_default_verify_paths(ctx);
        }
    }
    else if (k->broker.verification.certificate)
    {
        add_pem_cas(SSL_CTX_get_cert_store(ctx), k->broker.verification.certificate);
    }
    else if (k->broker.verification.skip_cert_common_name_check)
    {
        verify = false; /* a printer's own certificate, on the LAN */
        SSL_CTX_set_security_level(ctx, 0);
    }
    else
    {
        const char *ca = tt_ca_file();
        if (!ca || SSL_CTX_load_verify_locations(ctx, ca, NULL) != 1)
        {
            SSL_CTX_set_default_verify_paths(ctx);
        }
    }
    if (verify)
    {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        if (!k->broker.verification.skip_cert_common_name_check)
        {
            const char *name = k->broker.verification.common_name ? k->broker.verification.common_name : c->host;
            X509_VERIFY_PARAM *vp = SSL_CTX_get0_param(ctx);
            X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            X509_VERIFY_PARAM_set1_host(vp, name, 0);
        }
    }
    else
    {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    }
    const char *cert = k->credentials.authentication.certificate, *key = k->credentials.authentication.key;
    if (cert && key)
    {
        BIO *cb = BIO_new_mem_buf(cert, -1), *kb = BIO_new_mem_buf(key, -1);
        X509 *x = cb ? PEM_read_bio_X509(cb, NULL, NULL, NULL) : NULL;
        EVP_PKEY *pk = kb ? PEM_read_bio_PrivateKey(kb, NULL, NULL, NULL) : NULL;
        if (!x || !pk || SSL_CTX_use_certificate(ctx, x) != 1 || SSL_CTX_use_PrivateKey(ctx, pk) != 1)
        {
            ESP_LOGE(TAG, "the client certificate or key could not be read");
        }
        X509_free(x);
        EVP_PKEY_free(pk);
        BIO_free(cb);
        BIO_free(kb);
    }
    ERR_clear_error();
    return ctx;
}

/* ---- callbacks, in the client's own thread ---- */

static void on_connect(struct mosquitto *m, void *obj, int rc)
{
    (void)m;
    esp_mqtt_client_handle_t c = obj;
    if (rc != 0)
    {
        pthread_mutex_lock(&c->lock);
        c->refused = true;
        pthread_mutex_unlock(&c->lock);
    }
    if (rc == 0)
    {
        pthread_mutex_lock(&c->lock);
        c->connected = true;
        pthread_mutex_unlock(&c->lock);
        emit_simple(c, MQTT_EVENT_CONNECTED);
        return;
    }
    esp_mqtt_error_codes_t e = {.error_type = MQTT_ERROR_TYPE_CONNECTION_REFUSED,
                                .connect_return_code = (esp_mqtt_connect_return_code_t)rc};
    esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_ERROR, .error_handle = &e};
    emit(c, &ev);
}

static void on_disconnect(struct mosquitto *m, void *obj, int rc)
{
    (void)m;
    (void)rc;
    esp_mqtt_client_handle_t c = obj;
    pthread_mutex_lock(&c->lock);
    c->connected = false;
    pthread_mutex_unlock(&c->lock);
}

static void on_message(struct mosquitto *m, void *obj, const struct mosquitto_message *msg)
{
    (void)m;
    esp_mqtt_client_handle_t c = obj;
    esp_mqtt_event_t ev = {
        .event_id = MQTT_EVENT_DATA,
        .data = msg->payload,
        .data_len = msg->payloadlen,
        .total_data_len = msg->payloadlen,
        .current_data_offset = 0,
        .topic = msg->topic,
        .topic_len = msg->topic ? (int)strlen(msg->topic) : 0,
        .msg_id = msg->mid,
        .retain = msg->retain,
        .qos = msg->qos,
    };
    emit(c, &ev);
}

static void on_subscribe(struct mosquitto *m, void *obj, int mid, int n, const int *granted)
{
    (void)m;
    esp_mqtt_client_handle_t c = obj;
    char q[16];
    n = n < (int)sizeof q ? n : (int)sizeof q;
    for (int i = 0; i < n; i++)
    {
        q[i] = (char)granted[i];
    }
    esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_SUBSCRIBED, .msg_id = mid, .data = q, .data_len = n};
    emit(c, &ev);
}

static void on_unsubscribe(struct mosquitto *m, void *obj, int mid)
{
    (void)m;
    esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_UNSUBSCRIBED, .msg_id = mid};
    emit(obj, &ev);
}

static void on_publish(struct mosquitto *m, void *obj, int mid)
{
    (void)m;
    esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_PUBLISHED, .msg_id = mid};
    emit(obj, &ev);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool should_stop(esp_mqtt_client_handle_t c)
{
    pthread_mutex_lock(&c->lock);
    const bool s = c->stop;
    pthread_mutex_unlock(&c->lock);
    return s;
}

static bool nap(esp_mqtt_client_handle_t c, int ms)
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

/* One session from connect to disconnect. */
static void session(esp_mqtt_client_handle_t c)
{
    pthread_mutex_lock(&c->lock);
    c->refused = false;
    const bool parsed = parse_uri(c);
    const esp_mqtt_client_config_t k = c->cfg.c; /* strings stay owned by c->cfg until the next set_config */
    pthread_mutex_unlock(&c->lock);
    if (!parsed)
    {
        emit_simple(c, MQTT_EVENT_ERROR);
        return;
    }
    const char *cid = k.credentials.set_null_client_id ? NULL : k.credentials.client_id;
    struct mosquitto *m = mosquitto_new(cid, !k.session.disable_clean_session, c);
    if (!m)
    {
        emit_simple(c, MQTT_EVENT_ERROR);
        return;
    }
    mosquitto_int_option(m, MOSQ_OPT_PROTOCOL_VERSION,
                         k.session.protocol_ver == MQTT_PROTOCOL_V_3_1 ? MQTT_PROTOCOL_V31 : MQTT_PROTOCOL_V311);
    if (k.credentials.username)
    {
        mosquitto_username_pw_set(m, k.credentials.username, k.credentials.authentication.password);
    }
    if (k.session.last_will.topic)
    {
        const char *msg = k.session.last_will.msg ? k.session.last_will.msg : "";
        const int ml = k.session.last_will.msg_len ? k.session.last_will.msg_len : (int)strlen(msg);
        mosquitto_will_set(m, k.session.last_will.topic, ml, msg, k.session.last_will.qos, k.session.last_will.retain);
    }
    SSL_CTX *ctx = NULL;
    if (c->tls)
    {
        ctx = make_ctx(c);
        if (!ctx)
        {
            mosquitto_destroy(m);
            emit_simple(c, MQTT_EVENT_ERROR);
            return;
        }
        mosquitto_int_option(m, MOSQ_OPT_SSL_CTX_WITH_DEFAULTS, 0);
        mosquitto_void_option(m, MOSQ_OPT_SSL_CTX, ctx);
        if (k.broker.verification.skip_cert_common_name_check)
        {
            mosquitto_tls_insecure_set(m, true);
        }
    }
    mosquitto_connect_callback_set(m, on_connect);
    mosquitto_disconnect_callback_set(m, on_disconnect);
    mosquitto_message_callback_set(m, on_message);
    mosquitto_subscribe_callback_set(m, on_subscribe);
    mosquitto_unsubscribe_callback_set(m, on_unsubscribe);
    mosquitto_publish_callback_set(m, on_publish);

    emit_simple(c, MQTT_EVENT_BEFORE_CONNECT);
    const int keepalive = k.session.disable_keepalive ? 0 : k.session.keepalive;
    int rc = mosquitto_connect_async(m, c->host, c->port, keepalive);
    if (rc == MOSQ_ERR_SUCCESS)
    {
        pthread_mutex_lock(&c->lock);
        c->m = m;
        pthread_mutex_unlock(&c->lock);
        const int64_t t0 = now_ms();
        bool up = false, timed_out = false;
        while (!should_stop(c))
        {
            rc = mosquitto_loop(m, 200, 1);
            if (rc != MOSQ_ERR_SUCCESS)
            {
                break;
            }
            pthread_mutex_lock(&c->lock);
            const bool conn = c->connected;
            pthread_mutex_unlock(&c->lock);
            if (conn)
            {
                up = true;
            }
            else if (up)
            {
                break; /* the broker hung up */
            }
            else if (now_ms() - t0 > k.network.timeout_ms)
            {
                timed_out = true;
                break;
            }
        }
        if (should_stop(c))
        {
            mosquitto_disconnect(m);
            mosquitto_loop(m, 100, 1);
        }
        pthread_mutex_lock(&c->lock);
        c->m = NULL;
        c->connected = false;
        const bool refused = c->refused;
        pthread_mutex_unlock(&c->lock);
        if (!up && !refused && (timed_out || rc != MOSQ_ERR_SUCCESS) && !should_stop(c))
        {
            ESP_LOGD(TAG, "%s:%d: %s", c->host, c->port, timed_out ? "timed out" : mosquitto_strerror(rc));
            esp_mqtt_error_codes_t e = {.error_type = MQTT_ERROR_TYPE_TCP_TRANSPORT,
                                        .esp_transport_sock_errno = rc == MOSQ_ERR_ERRNO ? errno : 0};
            esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_ERROR, .error_handle = &e};
            emit(c, &ev);
        }
    }
    else
    {
        ESP_LOGD(TAG, "%s:%d: %s", c->host, c->port, mosquitto_strerror(rc));
        esp_mqtt_error_codes_t e = {.error_type = MQTT_ERROR_TYPE_TCP_TRANSPORT,
                                    .esp_transport_sock_errno = rc == MOSQ_ERR_ERRNO ? errno : 0};
        esp_mqtt_event_t ev = {.event_id = MQTT_EVENT_ERROR, .error_handle = &e};
        emit(c, &ev);
    }
    /* esp-mqtt says DISCONNECTED after every failed or ended session. */
    emit_simple(c, MQTT_EVENT_DISCONNECTED);
    pthread_mutex_lock(&c->lock); /* a publisher may be inside mosquitto_publish */
    mosquitto_destroy(m);
    pthread_mutex_unlock(&c->lock);
    if (ctx)
    {
        SSL_CTX_free(ctx);
    }
}

static void *run(void *arg)
{
    esp_mqtt_client_handle_t c = arg;
    pthread_setname_np(pthread_self(), "mqtt");
    while (!should_stop(c))
    {
        session(c);
        pthread_mutex_lock(&c->lock);
        const int wait = c->cfg.c.network.reconnect_timeout_ms;
        const bool once = c->cfg.c.network.disable_auto_reconnect;
        pthread_mutex_unlock(&c->lock);
        if (once || !nap(c, wait))
        {
            break;
        }
    }
    return NULL;
}

static pthread_once_t s_once = PTHREAD_ONCE_INIT;

static void lib_init(void)
{
    mosquitto_lib_init();
}

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *config)
{
    pthread_once(&s_once, lib_init);
    if (!config)
    {
        return NULL;
    }
    esp_mqtt_client_handle_t c = calloc(1, sizeof *c);
    if (!c)
    {
        return NULL;
    }
    pthread_mutex_init(&c->lock, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&c->wake, &ca);
    pthread_condattr_destroy(&ca);
    c->event_mask = MQTT_EVENT_ANY;
    cfg_set(&c->cfg, config);
    if (!parse_uri(c))
    {
        esp_mqtt_client_destroy(c);
        return NULL;
    }
    return c;
}

esp_err_t esp_mqtt_set_config(esp_mqtt_client_handle_t c, const esp_mqtt_client_config_t *config)
{
    if (!c || !config)
    {
        return ESP_ERR_INVALID_ARG;
    }
    /* Called from a handler too: the session copied what it needs, and the
     * next one is built from this. */
    pthread_mutex_lock(&c->lock);
    cfg_copy_t *r = realloc(c->retired, sizeof *r * (size_t)(c->nretired + 1));
    if (!r)
    {
        pthread_mutex_unlock(&c->lock);
        return ESP_ERR_NO_MEM;
    }
    c->retired = r;
    r[c->nretired++] = c->cfg; /* the running session may still point at these */
    memset(&c->cfg, 0, sizeof c->cfg);
    cfg_set(&c->cfg, config);
    pthread_mutex_unlock(&c->lock);
    return ESP_OK;
}

esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, esp_mqtt_event_id_t event,
                                         esp_event_handler_t handler, void *arg)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    c->handler = handler;
    c->handler_arg = arg;
    c->event_mask = event;
    return ESP_OK;
}

esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c)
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

esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c)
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

esp_err_t esp_mqtt_client_reconnect(esp_mqtt_client_handle_t c)
{
    (void)c;
    return ESP_OK; /* reconnecting is automatic */
}

esp_err_t esp_mqtt_client_disconnect(esp_mqtt_client_handle_t c)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&c->lock);
    if (c->m)
    {
        mosquitto_disconnect(c->m);
    }
    pthread_mutex_unlock(&c->lock);
    return ESP_OK;
}

esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c)
{
    if (!c)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (c->started)
    {
        esp_mqtt_client_stop(c);
    }
    cfg_free(&c->cfg);
    for (int i = 0; i < c->nretired; i++)
    {
        cfg_free(&c->retired[i]);
    }
    free(c->retired);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->wake);
    free(c);
    return ESP_OK;
}

int esp_mqtt_client_subscribe_single(esp_mqtt_client_handle_t c, const char *topic, int qos)
{
    if (!c || !topic)
    {
        return -1;
    }
    int mid = -1;
    pthread_mutex_lock(&c->lock);
    if (!c->m || !c->connected || mosquitto_subscribe(c->m, &mid, topic, qos) != MOSQ_ERR_SUCCESS)
    {
        mid = -1;
    }
    pthread_mutex_unlock(&c->lock);
    return mid;
}

int esp_mqtt_client_unsubscribe(esp_mqtt_client_handle_t c, const char *topic)
{
    if (!c || !topic)
    {
        return -1;
    }
    int mid = -1;
    pthread_mutex_lock(&c->lock);
    if (!c->m || !c->connected || mosquitto_unsubscribe(c->m, &mid, topic) != MOSQ_ERR_SUCCESS)
    {
        mid = -1;
    }
    pthread_mutex_unlock(&c->lock);
    return mid;
}

int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char *topic, const char *data, int len, int qos,
                            int retain)
{
    if (!c || !topic)
    {
        return -1;
    }
    if (data && len <= 0)
    {
        len = (int)strlen(data);
    }
    int mid = -1;
    pthread_mutex_lock(&c->lock);
    if (!c->m || !c->connected ||
        mosquitto_publish(c->m, &mid, topic, data ? len : 0, data, qos, retain != 0) != MOSQ_ERR_SUCCESS)
    {
        mid = -1;
    }
    pthread_mutex_unlock(&c->lock);
    return mid < 0 ? -1 : (qos == 0 ? 0 : mid);
}

int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t c, const char *topic, const char *data, int len, int qos,
                            int retain, bool store)
{
    (void)store;
    return esp_mqtt_client_publish(c, topic, data, len, qos, retain);
}
