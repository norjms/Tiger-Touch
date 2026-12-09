#pragma once
#include "esp_err.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_mac.h"
/* Starts the program again in place (main() leaves its arguments for it);
 * failing that, exits with status 3 for the systemd unit to start it again. */
void esp_restart(void) __attribute__((noreturn));
