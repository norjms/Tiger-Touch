#pragma once

#include "esp_heap_caps.h"
#include "freertos/task.h"

#define xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, core, caps) \
    ((void)(caps), xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, core))
#define xTaskCreateWithCaps(fn, name, stack, arg, prio, out, caps) \
    ((void)(caps), xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, -1))
#define vTaskDeleteWithCaps(t) vTaskDelete(t)
