// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// Every heap allocation that failed since the start, in every task. ESP-IDF 6.1.1 calls the callback registered with
// heap_caps_register_failed_alloc_callback() from every heap_caps_* allocation that returns NULL to its caller (heap
// heap_caps.c: heap_caps_malloc, _calloc, _realloc, the aligned ones, malloc_default and realloc_default behind malloc(),
// calloc() and realloc(), and _prefer only after all its capabilities failed), so also for the blocks that FreeRTOS
// (pvPortMalloc: its mutexes and queues), pthread (pthread_mutex_init) and the drivers take. mbedTLS's own count
// (sys/mbedtls_mem.h) misses those: a mutex that mbedTLS creates during a signature fails without it, and the signature
// then ends in PSA_ERROR_GENERIC_ERROR. One callback can be registered; the firmware registers no other.
#pragma once

// Registers the callback (app_main(), right after mbedtls_mem_install(), before the web server starts)
void alloc_failures_install();

// The count. A caller that must tell a lack of memory from data that is not valid compares it before and after the call;
// a failure of another task at the same time counts too (the caller then takes the safe side).
unsigned alloc_failures();
