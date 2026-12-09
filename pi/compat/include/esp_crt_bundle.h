#pragma once
#include "esp_err.h"
/* On Linux the system's CA store stands in for ESP-IDF's certificate bundle: a
 * client given this function verifies against /etc/ssl/certs. Called with an
 * mbedtls_ssl_config it loads that store into it. */
esp_err_t esp_crt_bundle_attach(void *conf);
