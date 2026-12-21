/* HomeLink-616: small ESP-IDF runtime pieces (log sink, heap_caps, MAC, esp_err_to_name). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_log_write.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"

#ifndef HL_PORT_HOST
#include "FreeRTOS.h"
#include "task.h"
#include "mm.h"
#else
#include <time.h>
#endif

/* ---- log ---- */
static volatile vprintf_like_t s_sink = vprintf;

vprintf_like_t esp_log_set_vprintf(vprintf_like_t func) {
    vprintf_like_t prev = s_sink;
    s_sink = func ? func : vprintf;
    return prev ? prev : vprintf;
}

uint32_t esp_log_timestamp(void) {
#ifndef HL_PORT_HOST
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
#else
    return (uint32_t)(clock() / (CLOCKS_PER_SEC / 1000));
#endif
}

void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...) {
    (void)level;
    (void)tag;
    va_list ap;
    va_start(ap, format);
    vprintf_like_t sink = s_sink;
    sink(format, ap);
    va_end(ap);
}

/* ---- heap_caps ----
 * A2 build (no PSRAM): everything from the main heap, caps ignored.
 * B1 build (CONFIG_PSRAM, P7.3): MALLOC_CAP_SPIRAM requests come from the SDK's PSRAM heap, as upstream's PSRAM
 * boards do (session buffers, tunnel slots, diagnostic ring). A PSRAM failure returns NULL: upstream callers carry
 * their own internal-RAM fallback. Blocks are released with plain free() (kfree finds the heap by address).
 * Free-size queries follow the same split: SPIRAM = PSRAM heap; DMA = WRAM, the pool Wi-Fi and lwIP send from
 * (upstream gates tunnel TX on DMA headroom because its Wi-Fi/AES buffers live there; WRAM is our equivalent);
 * anything else = OCRAM + WRAM, so a 4 MB PSRAM never hides an internal-RAM shortage. */
#if defined(CONFIG_PSRAM) && !defined(HL_PORT_HOST)
#define HL_HEAP_CAPS_PSRAM 1
static uint32_t hl_align_flag(size_t a) {
    return a <= 4 ? MM_FLAG_ALIGN_4BYTE : a <= 8 ? MM_FLAG_ALIGN_8BYTE : a <= 16 ? MM_FLAG_ALIGN_16BYTE
         : a <= 32 ? MM_FLAG_ALIGN_32BYTE : a <= 64 ? MM_FLAG_ALIGN_64BYTE : a <= 128 ? MM_FLAG_ALIGN_128BYTE
         : MM_FLAG_ALIGN_256BYTE;
}
#endif

void *heap_caps_malloc(size_t size, uint32_t caps) {
#ifdef HL_HEAP_CAPS_PSRAM
    if (caps & MALLOC_CAP_SPIRAM) return kmalloc(size, MM_FLAG_HEAP_PSRAM_0);
#endif
    (void)caps;
    return malloc(size);
}

void *heap_caps_calloc(size_t n, size_t size, uint32_t caps) {
#ifdef HL_HEAP_CAPS_PSRAM
    if (caps & MALLOC_CAP_SPIRAM) {
        if (size && n > (size_t)-1 / size) return NULL;
        void *p = kmalloc(n * size, MM_FLAG_HEAP_PSRAM_0);
        if (p) memset(p, 0, n * size);
        return p;
    }
#endif
    (void)caps;
    return calloc(n, size);
}

void heap_caps_free(void *ptr) { free(ptr); }

/* SYNC 093f5309 (log_tee.c, noise_control.cpp): ESP-IDF heap_caps_malloc_prefer - each caps set in turn. */
void *heap_caps_malloc_prefer(size_t size, size_t num, ...) {
    va_list ap;
    va_start(ap, num);
    void *p = NULL;
    while (num-- && !p) p = heap_caps_malloc(size, va_arg(ap, uint32_t));
    va_end(ap);
    return p;
}

/* newlib memalign -> SDK kmemalign (TLSF); the result is released with plain free(), as upstream does. */
void *memalign(size_t align, size_t size);
void *heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps) {
#ifdef HL_HEAP_CAPS_PSRAM
    if (caps & MALLOC_CAP_SPIRAM) return kmalloc(size, MM_FLAG_HEAP_PSRAM_0 | hl_align_flag(alignment));
#endif
    (void)caps;
    return memalign(alignment, size);
}

void *heap_caps_aligned_calloc(size_t alignment, size_t n, size_t size, uint32_t caps) {
    if (size && n > (size_t)-1 / size) return NULL;
    void *p = heap_caps_aligned_alloc(alignment, n * size, caps);
    if (p) memset(p, 0, n * size);
    return p;
}

/* ---- app description (link.register "version") ---- */
#include "esp_app_desc.h"
#ifndef HL_FW_VERSION_STR
#define HL_FW_VERSION_STR "homelink616-p6.3"
#endif
const esp_app_desc_t *esp_app_get_description(void) {
    static const esp_app_desc_t d = { HL_FW_VERSION_STR, "homelink616", "bouffalo_sdk" };
    return &d;
}

size_t heap_caps_get_free_size(uint32_t caps) {
#ifdef HL_HEAP_CAPS_PSRAM
    if (caps & MALLOC_CAP_SPIRAM) return kfree_size(MM_HEAP_PSRAM_0);
    if (caps & MALLOC_CAP_DMA) return kfree_size(MM_HEAP_WRAM_0);
    return kfree_size(MM_HEAP_OCRAM_0) + kfree_size(MM_HEAP_WRAM_0);
#endif
    (void)caps;
#ifndef HL_PORT_HOST
    return kfree_size(0);
#else
    return 0;
#endif
}

size_t heap_caps_get_minimum_free_size(uint32_t caps) { return heap_caps_get_free_size(caps); }

size_t heap_caps_get_largest_free_block(uint32_t caps) {
#ifdef HL_HEAP_CAPS_PSRAM
    if (caps & MALLOC_CAP_SPIRAM) return kmax_free_size(MM_HEAP_PSRAM_0);
    if (caps & MALLOC_CAP_DMA) return kmax_free_size(MM_HEAP_WRAM_0);
    size_t o = kmax_free_size(MM_HEAP_OCRAM_0), w = kmax_free_size(MM_HEAP_WRAM_0);
    return o > w ? o : w;
#endif
    (void)caps;
#ifndef HL_PORT_HOST
    return kmax_free_size(0);
#else
    return 0;
#endif
}

/* ---- MAC ---- */
#ifndef HL_PORT_HOST
extern int mfg_media_read_macaddr_with_lock(uint8_t mac[6], uint8_t reload);
#endif

esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type) {
    if (!mac) return ESP_ERR_INVALID_ARG;
    if (type != ESP_MAC_WIFI_STA) return ESP_ERR_NOT_SUPPORTED; /* only STA is used (identity.c) */
#ifndef HL_PORT_HOST
    /* Same call the wl80211 driver uses for the STA netif (prints "mac addr:" at boot). */
    return mfg_media_read_macaddr_with_lock(mac, 1) == 0 ? ESP_OK : ESP_FAIL;
#else
    static const uint8_t host_mac[6] = {0x4c, 0xa0, 0x3d, 0x30, 0x25, 0xd9};
    memcpy(mac, host_mac, 6);
    return ESP_OK;
#endif
}

/* ---- esp_random / esp_timer (P5.1: link_pairing.c) ---- */
#ifndef HL_PORT_HOST
#include "bflb_sec_trng.h"
#include "bflb_mtimer.h"
/* Same TRNG the SDK's mbedtls entropy port uses (components/crypto/mbedtls/port/entropy_poll_alt.c). */
void esp_fill_random(void *buf, size_t len) {
    if (buf && len) bflb_trng_readlen((uint8_t *)buf, (uint32_t)len);
}
int64_t esp_timer_get_time(void) { return (int64_t)bflb_mtimer_get_time_us(); }
#else
void esp_fill_random(void *buf, size_t len) {
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(buf, 1, len, f) : 0;
    if (f) fclose(f);
    if (got != len) abort();
}
/* Host tests drive time explicitly. */
int64_t hl_test_now_us = 1;
int64_t esp_timer_get_time(void) { return hl_test_now_us; }
#endif
uint32_t esp_random(void) {
    uint32_t v = 0;
    esp_fill_random(&v, sizeof v);
    return v;
}

/* ---- esp_err_to_name ---- */
const char *esp_err_to_name(esp_err_t code) {
    switch (code) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
        case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
        case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
        case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        case ESP_ERR_NVS_NOT_INITIALIZED: return "ESP_ERR_NVS_NOT_INITIALIZED";
        case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
        case ESP_ERR_NVS_READ_ONLY: return "ESP_ERR_NVS_READ_ONLY";
        case ESP_ERR_NVS_NOT_ENOUGH_SPACE: return "ESP_ERR_NVS_NOT_ENOUGH_SPACE";
        case ESP_ERR_NVS_INVALID_NAME: return "ESP_ERR_NVS_INVALID_NAME";
        case ESP_ERR_NVS_INVALID_HANDLE: return "ESP_ERR_NVS_INVALID_HANDLE";
        case ESP_ERR_NVS_KEY_TOO_LONG: return "ESP_ERR_NVS_KEY_TOO_LONG";
        case ESP_ERR_NVS_INVALID_LENGTH: return "ESP_ERR_NVS_INVALID_LENGTH";
        case ESP_ERR_NVS_NO_FREE_PAGES: return "ESP_ERR_NVS_NO_FREE_PAGES";
        case ESP_ERR_NVS_NEW_VERSION_FOUND: return "ESP_ERR_NVS_NEW_VERSION_FOUND";
        default: return "ESP_ERR_UNKNOWN";
    }
}
