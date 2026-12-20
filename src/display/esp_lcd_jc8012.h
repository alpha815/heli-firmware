/**
 * esp_lcd_jc8012.h
 * JC8012P4A1 board driver: JD9365 800x1280 MIPI-DSI panel, backlight and GSL3680 touch (esp_lcd).
 * Only native portrait (rotation 0) is supported; the DPI panel has no hardware swap_xy.
 * Touch: I2C SDA 7, SCL 8, RST 22; INT 21 is handled by touch_task, not by this driver.
 **/
#ifndef ESP_LCD_JC8012_H_
#define ESP_LCD_JC8012_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_types.h"
#include "driver/gpio.h"
#include "drivers/esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

// Native panel resolution (portrait).
#define JC8012_LCD_H_RES (800)
#define JC8012_LCD_V_RES (1280)

// Max simultaneous touch points the GSL3680 reports.
#define JC8012_TOUCH_MAX_POINTS (5)

// Clockwise rotation from native portrait. Only JC8012_ROTATION_0 is supported.
typedef enum {
    JC8012_ROTATION_0 = 0, // Portrait 800x1280 (native)
    JC8012_ROTATION_90,    // Not supported
    JC8012_ROTATION_180,   // Not supported
    JC8012_ROTATION_270,   // Not supported
} jc8012_rotation_t;

typedef struct {
    jc8012_rotation_t rotation; // Must be JC8012_ROTATION_0
    uint8_t brightness;         // Backlight percent (0..100), applied after the screen is cleared
    bool enable_touch;          // Init touch now (~1.3 s firmware load); else use jc8012_touch_init() later
    bool touch_optional;        // On touch init failure, log and still return ESP_OK
} jc8012_lcd_config_t;

#define JC8012_LCD_DEFAULT_CONFIG()      \
    {                                    \
        .rotation = JC8012_ROTATION_0,   \
        .brightness = 100,               \
        .enable_touch = true,            \
        .touch_optional = false,         \
    }

typedef struct {
    uint16_t x;        // Screen X
    uint16_t y;        // Screen Y
    uint16_t strength;
    uint16_t raw_x;    // Controller X before board correction
    uint16_t raw_y;    // Controller Y before board correction
} jc8012_touch_point_t;

/* ---- Init / deinit ---- */

// Bring up backlight, DSI PHY power, DSI bus, panel (cleared to black) and optionally touch.
// On failure everything is released so the call can be retried. ESP_ERR_NOT_FOUND: no touch on I2C.
esp_err_t jc8012_lcd_init(const jc8012_lcd_config_t *config);

// Release touch, panel, bus, PHY power and backlight. Safe on a partly initialized driver.
esp_err_t jc8012_lcd_deinit(void);

// Bring up touch after jc8012_lcd_init(enable_touch = false), so the ~1.3 s firmware load does not
// delay the first frame. Blocking; call once and do not use touch until it returns.
esp_err_t jc8012_touch_init(void);

/* ---- Panel ---- */

// Only JC8012_ROTATION_0 is accepted; anything else returns ESP_ERR_NOT_SUPPORTED.
esp_err_t jc8012_lcd_set_rotation(jc8012_rotation_t rotation);
jc8012_rotation_t jc8012_lcd_get_rotation(void);

// Logical size for the current rotation (0 if not initialized).
uint16_t jc8012_lcd_get_width(void);
uint16_t jc8012_lcd_get_height(void);

// Backlight in percent (0..100).
esp_err_t jc8012_lcd_set_brightness(uint8_t percent);

// Copy RGB565 pixels to [x_start, x_end) x [y_start, y_end) and wait up to timeout_ms.
// This and the fill/test functions take over the DPI transfer-done callback: not while lv_port runs.
esp_err_t jc8012_lcd_draw_bitmap(int x_start, int y_start, int x_end, int y_end,
                                 const void *color_data, uint32_t timeout_ms);

// Fill [x, x+w) x [y, y+h), clipped to the screen, with one RGB565 color.
esp_err_t jc8012_lcd_fill_rect(int x, int y, int w, int h, uint16_t color);

// Fill the whole screen with one RGB565 color.
esp_err_t jc8012_lcd_fill_screen(uint16_t color);

// Top half: 8 color bars; bottom half: 20 px checkerboard.
esp_err_t jc8012_lcd_draw_test_pattern(void);

// Self test: pattern, then red / green / blue / pattern / black, `cycles` times, step_ms per screen.
esp_err_t jc8012_lcd_run_self_test(uint32_t cycles, uint32_t step_ms);

// Raw esp_lcd handles (NULL if not initialized). The panel IO is the DBI command channel.
esp_lcd_panel_handle_t jc8012_lcd_get_panel(void);
esp_lcd_panel_io_handle_t jc8012_lcd_get_panel_io(void);

/* ---- Touch ---- */

// Read up to max_points touch points in screen coordinates (plus raw). ESP_OK also when not touched.
// Do not call while touch_task reads the same handle.
esp_err_t jc8012_touch_read(jc8012_touch_point_t *points, uint8_t max_points, uint8_t *count);

// Raw coordinates of the first point of the last touched read. Unsynchronized; false if no touch.
bool jc8012_touch_get_last_raw(uint16_t *raw_x, uint16_t *raw_y);

// Raw esp_lcd_touch handle (NULL if touch is not initialized).
esp_lcd_touch_handle_t jc8012_touch_get_handle(void);

// Touch INT line (GPIO 21), for touch_task.
gpio_num_t jc8012_touch_get_int_gpio(void);

#ifdef __cplusplus
}
#endif

#endif // ESP_LCD_JC8012_H_
