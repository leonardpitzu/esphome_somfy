#pragma once

// Minimal stand-in for the ESP-IDF NVS API. The RTS cover suite only needs the
// handle type (it replaces NVSRollingCodeStorage in its own translation unit);
// the slot suite defines these functions over an in-memory map so the real
// NVSRollingCodeStorage and NvsSlotStorage run unchanged.

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

using nvs_handle = uint32_t;
using nvs_handle_t = nvs_handle;

enum nvs_open_mode_t { NVS_READONLY, NVS_READWRITE };

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_get_u16(nvs_handle_t handle, const char *key, uint16_t *out);
esp_err_t nvs_set_u16(nvs_handle_t handle, const char *key, uint16_t value);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
esp_err_t nvs_commit(nvs_handle_t handle);
