/**
 * lv_port.h
 * LVGL 9 port for an ESP32-P4 MIPI-DSI (DPI) panel: RGB565 draw buffers, flush, touch input.
 * Rotation 0 copies areas into the frame buffer; rotation 90 rotates them there with the PPA.
 * LVGL runs in its own task; other tasks must hold lvgl_port_lock() (or LvglLock).
 **/
#ifndef LV_PORT_H_
#define LV_PORT_H_

#include <stdint.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_err.h>
#include <esp_lcd_types.h>
#include <lvgl.h>

/* LVGL task configuration (override with -D in platformio.ini if needed) */
#ifndef LVGL_PORT_TASK_PRIORITY
#define LVGL_PORT_TASK_PRIORITY      (2)          // Above Arduino loop() (1)
#endif
#ifndef LVGL_PORT_TASK_STACK_SIZE
#define LVGL_PORT_TASK_STACK_SIZE    (10 * 1024)  // Bytes
#endif
#ifndef LVGL_PORT_TASK_CORE
#define LVGL_PORT_TASK_CORE          (1)          // 0/1, or tskNO_AFFINITY
#endif
#ifndef LVGL_PORT_TASK_MIN_DELAY_MS
#define LVGL_PORT_TASK_MIN_DELAY_MS  (2)          // Always yield at least this long
#endif
#ifndef LVGL_PORT_TASK_MAX_DELAY_MS
#define LVGL_PORT_TASK_MAX_DELAY_MS  (10)         // Upper bound so touch stays responsive
#endif

/* Two draw buffers in internal DMA SRAM. Lines shrink from MAX to MIN until both fit with RESERVE
 * bytes left free; otherwise PSRAM (slow). Rotated, MAX counts native panel lines. */
#ifndef LVGL_PORT_BUF_LINES_MAX
#define LVGL_PORT_BUF_LINES_MAX      (80)
#endif
#ifndef LVGL_PORT_BUF_LINES_MIN
#define LVGL_PORT_BUF_LINES_MIN      (20)
#endif
#ifndef LVGL_PORT_INTERNAL_RESERVE
#define LVGL_PORT_INTERNAL_RESERVE   (96 * 1024)  // Internal RAM left for LVGL objects (<4 KB allocs), DMA, stacks
#endif

/* Flush timeout (a lost PPA job restarts the device) and how long lvgl_port_deinit() waits. */
#ifndef LVGL_PORT_FLUSH_TIMEOUT_MS
#define LVGL_PORT_FLUSH_TIMEOUT_MS   (1000)
#endif
#ifndef LVGL_PORT_DEINIT_TIMEOUT_MS
#define LVGL_PORT_DEINIT_TIMEOUT_MS  (2000)
#endif

/* Render/flush statistics on the serial log (frame times, wait times, internal RAM). */
#ifndef LVGL_PORT_PROFILE
#define LVGL_PORT_PROFILE            (0)
#endif
#ifndef LVGL_PORT_PROFILE_PERIOD_MS
#define LVGL_PORT_PROFILE_PERIOD_MS  (2000)
#endif

// Clockwise rotation of the picture on the panel (LVGL renders the rotated resolution).
typedef enum {
    LVGL_PORT_ROTATION_0 = 0,
    LVGL_PORT_ROTATION_90,
} lvgl_port_rotation_t;

typedef struct {
    // DPI panel (required). The port replaces its DPI event callbacks until lvgl_port_deinit().
    esp_lcd_panel_handle_t panel = nullptr;

    // Optional: latest touch in native panel coordinates. Called from the LVGL task, so it must not
    // block or access a bus. Return true if more samples are queued (read again at once).
    bool (*touch_read)(uint16_t *x, uint16_t *y, bool *pressed) = nullptr;

    // Native panel resolution (LVGL uses ver_res x hor_res at rotation 90).
    uint16_t hor_res = 0;
    uint16_t ver_res = 0;

    lvgl_port_rotation_t rotation = LVGL_PORT_ROTATION_0; // Fixed at init; touch follows it
} lvgl_port_config_t;

// Init LVGL, display, touch input, mutex and the LVGL task. The DPI frame buffer must be RGB565;
// nothing else may draw on the panel while the port runs.
esp_err_t lvgl_port_init(const lvgl_port_config_t *config);

// Stop the LVGL task and free everything lvgl_port_init() created (panel/touch handles are kept).
// Not from the LVGL task or with the lock held. ESP_ERR_TIMEOUT: task did not stop, nothing freed.
esp_err_t lvgl_port_deinit();

// Take the recursive LVGL mutex; timeout_ms < 0 waits forever. True if taken.
bool lvgl_port_lock(int timeout_ms = -1);

// Release the LVGL mutex taken by a successful lvgl_port_lock().
void lvgl_port_unlock();

// Wait until the last flushed frame is on screen (double buffering swaps at a later scan-out
// restart), e.g. before turning the backlight on. Any task; false on timeout.
bool lvgl_port_wait_shown(uint32_t timeout_ms);

// LVGL display / touch input device (nullptr if not initialized / no touch).
lv_display_t *lvgl_port_get_display();
lv_indev_t *lvgl_port_get_indev();

// RAII lock: `{ LvglLock lock; lv_label_set_text(...); }`
class LvglLock {
public:
    explicit LvglLock(int timeout_ms = -1) : _locked(lvgl_port_lock(timeout_ms)) {}
    ~LvglLock() { if (_locked) lvgl_port_unlock(); }
    LvglLock(const LvglLock &) = delete;
    LvglLock &operator=(const LvglLock &) = delete;
    explicit operator bool() const { return _locked; }

private:
    bool _locked;
};

#endif // LV_PORT_H_
