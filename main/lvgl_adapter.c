#include "lvgl_adapter.h"
#include "ssd1322_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "ui/ui.h"
#include <string.h>

static const char *TAG = "LVGL_ADAPTER";
static lv_display_t *g_disp = NULL;
static uint8_t *g_i4_buffer = NULL;
static SemaphoreHandle_t g_lvgl_mutex = NULL;
static TaskHandle_t g_lvgl_task_handle = NULL;
static volatile uint32_t g_flush_count = 0;

#define PARTIAL_SEND_BUF_SIZE 1024
static uint8_t *g_partial_send_buf = NULL;

static void lvgl_task(void *arg);

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    int x_start = area->x1;
    int y_start = area->y1;
    int x_end = area->x2;
    int y_end = area->y2;

    int width = x_end - x_start + 1;
    int height = y_end - y_start + 1;

    if (!g_i4_buffer) {
        lv_display_flush_ready(disp);
        return;
    }

    /* Step 1: Update full-screen I4 mirror with new LVGL pixels.
     * SSD1322 column addressing is at 4-pixel granularity (1 col = 2 GDDRAM
     * bytes = 4 4-bit pixels), so we need the mirror to provide correct data
     * for edge pixels when the column window is rounded outward. */
    const int row_bytes = LCD_H_RES / 2;  /* 128 bytes/row I4 */

    for (int y = 0; y < height; y++) {
        int dst_row = (y_start + y) * row_bytes;
        int src_row = y * width;
        for (int x = 0; x < width; x++) {
            int abs_x = x_start + x;
            int byte_idx = dst_row + (abs_x / 2);
            uint8_t nib = px_map[src_row + x] >> 4;
            if (abs_x & 1) {
                g_i4_buffer[byte_idx] = (g_i4_buffer[byte_idx] & 0xF0) | (nib & 0x0F);
            } else {
                g_i4_buffer[byte_idx] = (g_i4_buffer[byte_idx] & 0x0F) | (nib << 4);
            }
        }
    }

    /* Step 2: Calculate SSD1322 column window (4-pixel granularity). */
    int col_start      = x_start / 4;   /* rounds down */
    int col_end        = x_end / 4;
    int cols           = col_end - col_start + 1;
    int bytes_per_row  = cols * 2;      /* 2 I4 bytes per SSD1322 column */
    int col_addr_start = 0x1C + col_start;
    int col_addr_end   = 0x1C + col_end;

    /* Step 3: Send — partial-column path if narrower than full width. */
    if (bytes_per_row < row_bytes && g_partial_send_buf) {
        int rows_per_batch = PARTIAL_SEND_BUF_SIZE / bytes_per_row;
        if (rows_per_batch < 1) rows_per_batch = 1;

        int col_byte_offset = col_start * 2;

        for (int batch_y = 0; batch_y < height; batch_y += rows_per_batch) {
            int batch_h = rows_per_batch;
            if (batch_y + batch_h > height) batch_h = height - batch_y;

            /* Pack partial-row bytes from I4 mirror into send buffer */
            int batch_bytes = batch_h * bytes_per_row;
            for (int y = 0; y < batch_h; y++) {
                memcpy(g_partial_send_buf + (size_t)y * bytes_per_row,
                       g_i4_buffer + (size_t)(y_start + batch_y + y) * row_bytes + col_byte_offset,
                       bytes_per_row);
            }

            ssd1322_set_window(col_addr_start, col_addr_end,
                               y_start + batch_y,
                               y_start + batch_y + batch_h - 1);
            ssd1322_send_cmd(0x5C);

            gpio_set_level(PIN_NUM_DC, 1);
            spi_transaction_t t = {
                .length = (size_t)batch_bytes * 8,
                .tx_buffer = g_partial_send_buf,
            };
            spi_device_queue_trans(ssd1322_get_spi_handle(), &t, portMAX_DELAY);
            spi_transaction_t *ret_trans = NULL;
            esp_err_t spi_err = spi_device_get_trans_result(
                ssd1322_get_spi_handle(), &ret_trans, pdMS_TO_TICKS(100));
            if (spi_err != ESP_OK) {
                ESP_LOGE(TAG, "SPI transmit timeout, display may be corrupted");
            }
        }
    } else {
        /* Full-width path: data is contiguous in I4 mirror — single SPI tx. */
        ssd1322_set_window(0x1C, 0x5B, y_start, y_end);
        ssd1322_send_cmd(0x5C);

        gpio_set_level(PIN_NUM_DC, 1);
        spi_transaction_t t = {
            .length = (size_t)row_bytes * height * 8,
            .tx_buffer = g_i4_buffer + (size_t)y_start * row_bytes,
        };
        /* Queue + timed wait: the old polling_transmit had no timeout and
         * could hang forever if the SPI DMA completion interrupt was lost
         * (CS is hardwired to GND so the bus is always selected). A hung
         * SPI transfer inside lv_timer_handler starves IDLE and triggers
         * the task watchdog after 5 s. */
        spi_device_queue_trans(ssd1322_get_spi_handle(), &t, portMAX_DELAY);
        spi_transaction_t *ret_trans = NULL;
        esp_err_t spi_err = spi_device_get_trans_result(
            ssd1322_get_spi_handle(), &ret_trans, pdMS_TO_TICKS(100));
        if (spi_err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit timeout, display may be corrupted");
        }
    }

    g_flush_count++;
    lv_display_flush_ready(disp);
}

uint32_t lvgl_adapter_get_flush_count(void)
{
    return g_flush_count;
}

static uint32_t lvgl_tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

esp_err_t lvgl_adapter_init(void)
{
    lv_init();
    /* LVGL v9 requires an explicit tick callback when built via Kconfig
     * (main/lv_conf.h is skipped). Without this, lv_tick_get() stays 0
     * forever so lv_timer_handler() never flushes dirty widgets or runs
     * marquee/UI timers. */
    lv_tick_set_cb(lvgl_tick_get_cb);

    /* Recursive: ui_tick() runs while the worker owns this mutex and calls
     * public clock_screen helpers which take the same lock. Public helpers
     * also call one another during initial screen construction. */
    g_lvgl_mutex = xSemaphoreCreateRecursiveMutex();
    if (!g_lvgl_mutex) {
        ESP_LOGE(TAG, "Failed to create LVGL mutex");
        return ESP_ERR_NO_MEM;
    }

    g_disp = lv_display_create(LCD_H_RES, LCD_V_RES);
    if (!g_disp) {
        ESP_LOGE(TAG, "Failed to create LVGL display");
        return ESP_FAIL;
    }

    lv_display_set_color_format(g_disp, LV_COLOR_FORMAT_L8);

    /* Eight scanlines are enough in LVGL partial-render mode. Keeping this
     * buffer to 1/8 screen saves 2KB of scarce DMA-capable internal RAM; LVGL
     * transparently splits taller invalidated areas into additional flushes. */
    size_t buf_size = LCD_H_RES * LCD_V_RES / 8;

    /* 全屏 I4 镜像：128 字节/行 × 64 行 = 8192 字节。作为持久 GDDRAM 镜像，
     * 让 flush 回调能以整宽发送任意 partial area（见 lvgl_flush_cb 注释）。 */
    size_t i4_buf_size = (LCD_H_RES / 2) * LCD_V_RES;

    g_i4_buffer = heap_caps_calloc(1, i4_buf_size, MALLOC_CAP_DMA);
    if (!g_i4_buffer) {
        ESP_LOGE(TAG, "Failed to allocate I4 buffer (%d)", (int)i4_buf_size);
        return ESP_ERR_NO_MEM;
    }

    /* Partial-send staging buffer — soft allocation. If OOM, partial refresh
     * is gracefully disabled and the existing full-width path is used. */
    g_partial_send_buf = heap_caps_malloc(PARTIAL_SEND_BUF_SIZE, MALLOC_CAP_DMA);
    if (!g_partial_send_buf) {
        ESP_LOGW(TAG, "Failed to allocate partial-send buffer (%d), partial refresh disabled",
                 PARTIAL_SEND_BUF_SIZE);
    }

    void *buf1 = heap_caps_calloc(1, buf_size, MALLOC_CAP_DMA);
    if (!buf1) {
        ESP_LOGE(TAG, "Failed to allocate LVGL buffer");
        return ESP_ERR_NO_MEM;
    }
    lv_display_set_buffers(g_disp, buf1, NULL, buf_size, LV_DISPLAY_RENDER_MODE_PARTIAL);

    lv_display_set_flush_cb(g_disp, lvgl_flush_cb);

    /* Critical: paint the default LVGL screen BLACK right now. The lvgl_task
     * is about to start calling lv_timer_handler() at 10 ms intervals, which
     * triggers a flush of whatever the active screen is — and at this moment
     * nobody has loaded a real screen yet, so it'd be LVGL's default white
     * background. The OLED is still off (ssd1322_display_on hasn't run), so
     * the white never reaches the panel — BUT ssd1322_flush_cb writes the
     * same colour into GDDRAM. When ssd1322_display_on() flips the panel
     * on a frame later, the user sees the stale GDDRAM contents flash white
     * for one frame before the real screen's first flush lands.
     *
     * Forcing the default screen to black here means those early flushes
     * write black into GDDRAM, which is invisible against the still-off panel.
     * Once the real screen (QR or clock) is loaded and force-flushed, it
     * overwrites the black and the user sees the intended first frame. */
    lv_obj_t *boot_scr = lv_display_get_screen_active(g_disp);
    lv_obj_set_style_bg_color(boot_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(boot_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(boot_scr, LV_OPA_COVER, LV_PART_MAIN);

    /* The caller now builds the first screen before starting lvgl_task.
     * Running lv_timer_handler concurrently with screen construction corrupts
     * LVGL's invalidation lists and can make the display task spin forever. */
    ESP_LOGI(TAG, "LVGL adapter initialized (refresh worker deferred)");
    return ESP_OK;
}

esp_err_t lvgl_adapter_start_task(void)
{
    if (g_lvgl_task_handle) {
        return ESP_OK;
    }

    /* Priority 3 — below audio mixer (5) and HTTP download (6) so that
     * the blocking SPI flush (~10ms) in lv_timer_handler can't starve the
     * audio decoder and cause I2S underrun stutter. */
    if (xTaskCreate(lvgl_task, "lvgl_task", 4096, NULL, 3,
                    &g_lvgl_task_handle) != pdPASS) {
        g_lvgl_task_handle = NULL;
        ESP_LOGE(TAG, "Failed to start LVGL task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void lvgl_task(void *arg)
{
    ESP_LOGI(TAG, "Starting LVGL task");
    uint32_t last_ui_tick_ms = lv_tick_get();
    while (1) {
        uint32_t next_delay_ms = 50;
        if (xSemaphoreTakeRecursive(g_lvgl_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            uint32_t t0 = lv_tick_get();
            uint32_t lv_next = lv_timer_handler();
            uint32_t dt = lv_tick_elaps(t0);
            if (lv_tick_elaps(last_ui_tick_ms) >= 1000) {
                ui_tick();
                last_ui_tick_ms = lv_tick_get();
            }
            xSemaphoreGiveRecursive(g_lvgl_mutex);
            if (dt > 200) {
                ESP_LOGW(TAG, "lv_timer_handler slow: %u ms", (unsigned)dt);
            }
            /* Dynamically adapt sleep interval: fast (~20ms) during marquee
             * scrolling, relaxed (200ms) when screen is static — cuts CPU
             * wakeups and PCB self-heating significantly. */
            if (lv_next < 20) {
                next_delay_ms = 20;
            } else if (lv_next > 200) {
                next_delay_ms = 200;
            } else {
                next_delay_ms = lv_next;
            }
        }
        /* Interruptible sleep: wakes early on lvgl_adapter_wake() for instant
         * button/UI feedback while staying at 200ms idle cadence otherwise. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(next_delay_ms));
    }
}

void lvgl_adapter_wake(void)
{
    TaskHandle_t task = g_lvgl_task_handle;
    if (task) {
        xTaskNotifyGive(task);
    }
}

void lvgl_adapter_lock(void)
{
    if (g_lvgl_mutex) {
        xSemaphoreTakeRecursive(g_lvgl_mutex, portMAX_DELAY);
    }
}

void lvgl_adapter_unlock(void)
{
    if (g_lvgl_mutex) {
        xSemaphoreGiveRecursive(g_lvgl_mutex);
    }
}

void lvgl_adapter_stop_task(void)
{
    if (!g_lvgl_task_handle) return;

    /* Take ownership first so the worker cannot be deleted while it owns the
     * recursive mutex or while a DMA-backed flush is still in progress. */
    lvgl_adapter_lock();
    TaskHandle_t task = g_lvgl_task_handle;
    g_lvgl_task_handle = NULL;
    vTaskDelete(task);
    lvgl_adapter_unlock();
    ESP_LOGI(TAG, "LVGL task stopped");
}

void lvgl_adapter_refr_now(void)
{
    lvgl_adapter_lock();
    lv_timer_handler();
    lv_refr_now(g_disp);
    lvgl_adapter_unlock();
}
