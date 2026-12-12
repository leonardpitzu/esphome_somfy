#pragma once

#include <cstddef>
#include <cstdint>

// Defined by the test translation unit, so ids and keys are deterministic.
uint32_t esp_random();
void esp_fill_random(void *buf, size_t len);
