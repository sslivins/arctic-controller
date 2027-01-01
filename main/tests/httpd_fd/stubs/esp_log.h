#pragma once
/* Logging is compiled out; the arguments are still evaluated for side effects. */
#define ESP_LOG_NOOP_(tag, ...) do { (void)(tag); } while (0)
#define ESP_LOGE ESP_LOG_NOOP_
#define ESP_LOGW ESP_LOG_NOOP_
#define ESP_LOGI ESP_LOG_NOOP_
#define ESP_LOGD ESP_LOG_NOOP_
#define ESP_LOGV ESP_LOG_NOOP_
