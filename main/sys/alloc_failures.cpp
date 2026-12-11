// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// Every heap allocation that failed since the start (alloc_failures.h)

#include "alloc_failures.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

extern "C"
{
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
}

namespace
{
    std::atomic<unsigned> s_failures{0};
    static_assert(std::atomic<unsigned>::is_always_lock_free, "the callback runs inside the allocator");

    // Called by the heap in the failing task, also while the flash cache may be off (heap_caps_alloc_failed() is in
    // IRAM): in IRAM, no logging, no allocation
    IRAM_ATTR void on_failed(size_t, uint32_t, const char *)
    {
        s_failures.fetch_add(1, std::memory_order_relaxed);
    }
} // namespace

void alloc_failures_install()
{
    if (heap_caps_register_failed_alloc_callback(on_failed) != ESP_OK)
        ESP_LOGE("alloc_failures", "The failed allocation callback could not be registered");
}

unsigned alloc_failures()
{
    return s_failures.load(std::memory_order_relaxed);
}
