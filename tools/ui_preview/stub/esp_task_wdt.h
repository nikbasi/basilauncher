#pragma once
#ifndef ESP_OK
#define ESP_OK 0
#endif
inline int esp_task_wdt_status(void*) { return -1; }
inline void esp_task_wdt_reset() {}
