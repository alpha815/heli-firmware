/**
 * esp_lcd_jc8012.cpp
 * JC8012P4A1 board driver: DSI PHY power, MIPI-DSI bus, JD9365 panel, LEDC backlight, GSL3680 touch.
 **/
#include "soc/soc_caps.h"

#if SOC_MIPI_DSI_SUPPORTED // ESP32-P4 only

#include "esp_lcd_jc8012.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h" // esp_register_shutdown_handler
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_ldo_regulator.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_private/startup_internal.h" // ESP_SYSTEM_INIT_FN
#include "driver/i2c_master.h"
#include "drivers/esp_lcd_jd9365.h"
#include "drivers/esp_lcd_touch.h"
#include "drivers/esp_lcd_touch_gsl3680.h"

static const char *TAG = "jc8012_lcd";

/* ---------------------------------------------------------------------------------------------
 * Board configuration (JC8012P4A1)
 * ------------------------------------------------------------------------------------------- */

/* MIPI DSI PHY power: ESP32-P4 internal LDO channel 3 (VO3) at 2.5 V */
#define JC8012_DSI_PHY_LDO_CHAN       3
#define JC8012_DSI_PHY_LDO_VOLTAGE_MV 2500

/* 2 lanes: 60 MHz x 16 bpp = 960 Mbps (~480 per lane + overhead); 1500 Mbps/lane leaves headroom. */
#define JC8012_DSI_LANE_NUM           2
#define JC8012_DSI_LANE_BIT_RATE_MBPS 1500

/* DSI PHY PLL reference: chip rev < v3 needs DEFAULT_LEGACY (PLL_F20M); XTAL there aborts in
 * esp_lcd_new_dsi_bus(). Rev >= v3 uses DEFAULT (XTAL). */
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
#define JC8012_DSI_PHY_CLK_SRC        MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT_LEGACY
#else
#define JC8012_DSI_PHY_CLK_SRC        MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT
#endif

/* Panel reset (active low); -1 = not wired, the JD9365 driver sends SWRESET instead. */
#ifndef JC8012_LCD_RST_GPIO
#define JC8012_LCD_RST_GPIO           27
#endif

/* Backlight enable / PWM pin. */
#ifndef JC8012_LCD_BL_GPIO
#define JC8012_LCD_BL_GPIO            23
#endif

/* Touch: GSL3680 on I2C. INT is not used here; touch_task waits on it. */
#ifndef JC8012_TOUCH_I2C_PORT
#define JC8012_TOUCH_I2C_PORT         0
#endif
#ifndef JC8012_TOUCH_SDA_GPIO
#define JC8012_TOUCH_SDA_GPIO         7
#endif
#ifndef JC8012_TOUCH_SCL_GPIO
#define JC8012_TOUCH_SCL_GPIO         8
#endif
#ifndef JC8012_TOUCH_RST_GPIO
#define JC8012_TOUCH_RST_GPIO         22
#endif
#ifndef JC8012_TOUCH_INT_GPIO
#define JC8012_TOUCH_INT_GPIO         21
#endif
#ifndef JC8012_TOUCH_I2C_CLOCK_HZ
#define JC8012_TOUCH_I2C_CLOCK_HZ     400000
#endif

/* Board correction of raw touch coordinates to match the panel at JC8012_ROTATION_0:
 * mirror X only, no mirror Y, no swap. */
#ifndef JC8012_TOUCH_RAW_MIRROR_X
#define JC8012_TOUCH_RAW_MIRROR_X     1
#endif
#ifndef JC8012_TOUCH_RAW_MIRROR_Y
#define JC8012_TOUCH_RAW_MIRROR_Y     0
#endif
#ifndef JC8012_TOUCH_RAW_SWAP_XY
#define JC8012_TOUCH_RAW_SWAP_XY      0
#endif

/* ---------------------------------------------------------------------------------------------
 * Tunables
 * ------------------------------------------------------------------------------------------- */
#define JC8012_FILL_CHUNK_LINES  (40)   // lines per fill/pattern copy (800 x 40 x 2 = 64 KB)
#define JC8012_DRAW_TIMEOUT_MS   (1000) // per copy
#define JC8012_TOUCH_PROBE_TRIES (5)
#define JC8012_TOUCH_PROBE_GAP_MS (50)
#define JC8012_I2C_TIMEOUT_MS    (50)

#define JC8012_BL_TIMER          LEDC_TIMER_0
#define JC8012_BL_CHANNEL        LEDC_CHANNEL_0
#define JC8012_BL_MODE           LEDC_LOW_SPEED_MODE
#define JC8012_BL_RESOLUTION     LEDC_TIMER_10_BIT
#define JC8012_BL_MAX_DUTY       ((1u << 10) - 1)
// 25 kHz keeps the LED driver's whine above hearing; 10 bit needs a 25.6 MHz clock (LEDC_AUTO_CLK).
#ifndef JC8012_BL_FREQ_HZ
#define JC8012_BL_FREQ_HZ        (25000)
#endif

/* ---------------------------------------------------------------------------------------------
 * Driver state (single board, single display)
 * ------------------------------------------------------------------------------------------- */
typedef struct {
    esp_ldo_channel_handle_t ldo_dsi_phy; // LDO powering the MIPI DSI PHY
    esp_lcd_dsi_bus_handle_t dsi_bus;     // MIPI DSI bus
    esp_lcd_panel_io_handle_t dbi_io;     // MIPI DBI IO (command channel to the JD9365)
    esp_lcd_panel_handle_t panel;         // DPI panel with JD9365 ops
    SemaphoreHandle_t trans_done;         // Given by the DPI color-transfer-done callback
    bool backlight_ready;
    jc8012_rotation_t rotation;
    uint16_t width;
    uint16_t height;
    // Touch
    i2c_master_bus_handle_t i2c_bus;
    esp_lcd_panel_io_handle_t tp_io;
    esp_lcd_touch_handle_t touch;
    uint16_t raw_x[JC8012_TOUCH_MAX_POINTS]; // Last raw coordinates, captured in touch_process_raw()
    uint16_t raw_y[JC8012_TOUCH_MAX_POINTS];
} jc8012_state_t;

static jc8012_state_t s_jc = {};

/* ---------------------------------------------------------------------------------------------
 * Callbacks
 * ------------------------------------------------------------------------------------------- */

/* draw_bitmap() copy into the frame buffer finished (ISR for DMA2D, direct call for a CPU copy). */
static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                                          void *user_ctx)
{
    (void)panel;
    (void)edata;
    SemaphoreHandle_t sem = (SemaphoreHandle_t)user_ctx;
    BaseType_t high_task_awoken = pdFALSE;
    xSemaphoreGiveFromISR(sem, &high_task_awoken);
    return high_task_awoken == pdTRUE;
}

/* Records raw coordinates, then applies the board correction (before the rotation flags). */
static void touch_process_raw(esp_lcd_touch_handle_t tp, uint16_t *x, uint16_t *y, uint16_t *strength,
                              uint8_t *point_num, uint8_t max_point_num)
{
    (void)tp;
    (void)strength;
    (void)max_point_num;
    for (uint8_t i = 0; i < *point_num; i++) {
        if (i < JC8012_TOUCH_MAX_POINTS) {
            s_jc.raw_x[i] = x[i];
            s_jc.raw_y[i] = y[i];
        }
        // Clamp to the native panel area
        if (x[i] > JC8012_LCD_H_RES - 1) x[i] = JC8012_LCD_H_RES - 1;
        if (y[i] > JC8012_LCD_V_RES - 1) y[i] = JC8012_LCD_V_RES - 1;
#if JC8012_TOUCH_RAW_MIRROR_X
        x[i] = (JC8012_LCD_H_RES - 1) - x[i];
#endif
#if JC8012_TOUCH_RAW_MIRROR_Y
        y[i] = (JC8012_LCD_V_RES - 1) - y[i];
#endif
#if JC8012_TOUCH_RAW_SWAP_XY
        uint16_t t = x[i];
        x[i] = y[i];
        y[i] = t;
#endif
    }
}

/* ---------------------------------------------------------------------------------------------
 * Backlight
 * ------------------------------------------------------------------------------------------- */
/* Out of reset the backlight is on over an uninitialized panel until backlight_init(). Drive it low
 * before app_main(), and release the pad hold set by backlight_shutdown() across esp_restart(). */
ESP_SYSTEM_INIT_FN(jc8012_backlight_hold_off, CORE, BIT(0), 999)
{
    gpio_set_level((gpio_num_t)JC8012_LCD_BL_GPIO, 0);
    gpio_set_direction((gpio_num_t)JC8012_LCD_BL_GPIO, GPIO_MODE_OUTPUT);
    gpio_hold_dis((gpio_num_t)JC8012_LCD_BL_GPIO);
    return ESP_OK;
}

/* esp_restart() handler: backlight off before the DSI link stops. Not run on panic/WDT reset. */
static void backlight_shutdown(void)
{
    ledc_stop(JC8012_BL_MODE, JC8012_BL_CHANNEL, 0); // idle level: low
    gpio_hold_en((gpio_num_t)JC8012_LCD_BL_GPIO);
}

static esp_err_t backlight_init(void)
{
    ledc_timer_config_t timer = {};
    timer.speed_mode = JC8012_BL_MODE;
    timer.duty_resolution = JC8012_BL_RESOLUTION;
    timer.timer_num = JC8012_BL_TIMER;
    timer.freq_hz = JC8012_BL_FREQ_HZ;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer config failed");

    ledc_channel_config_t channel = {};
    channel.gpio_num = JC8012_LCD_BL_GPIO;
    channel.speed_mode = JC8012_BL_MODE;
    channel.channel = JC8012_BL_CHANNEL;
    channel.intr_type = LEDC_INTR_DISABLE;
    channel.timer_sel = JC8012_BL_TIMER;
    channel.duty = 0; // Off until the panel shows a frame
    channel.hpoint = 0;
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel config failed");
    ESP_LOGI(TAG, "backlight: %u Hz PWM, %u steps", (unsigned)ledc_get_freq(JC8012_BL_MODE, JC8012_BL_TIMER),
             (unsigned)(JC8012_BL_MAX_DUTY + 1));

    static bool s_shutdown_registered;
    if (!s_shutdown_registered && esp_register_shutdown_handler(backlight_shutdown) == ESP_OK) {
        s_shutdown_registered = true;
    }
    s_jc.backlight_ready = true;
    return ESP_OK;
}

static void backlight_deinit(void)
{
    if (s_jc.backlight_ready) {
        ledc_stop(JC8012_BL_MODE, JC8012_BL_CHANNEL, 0);
        s_jc.backlight_ready = false;
    }
}

esp_err_t jc8012_lcd_set_brightness(uint8_t percent)
{
    ESP_RETURN_ON_FALSE(s_jc.backlight_ready, ESP_ERR_INVALID_STATE, TAG, "backlight not initialized");
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (JC8012_BL_MAX_DUTY * percent) / 100;
    ESP_RETURN_ON_ERROR(ledc_set_duty(JC8012_BL_MODE, JC8012_BL_CHANNEL, duty), TAG, "set duty failed");
    ESP_RETURN_ON_ERROR(ledc_update_duty(JC8012_BL_MODE, JC8012_BL_CHANNEL), TAG, "update duty failed");
    return ESP_OK;
}

/* ---------------------------------------------------------------------------------------------
 * Panel
 * ------------------------------------------------------------------------------------------- */
static esp_err_t panel_init(void)
{
    s_jc.trans_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_jc.trans_done, ESP_ERR_NO_MEM, TAG, "no mem for semaphore");

    // 1. Power the DSI PHY (internal LDO channel 3).
    esp_ldo_channel_config_t ldo_config = {};
    ldo_config.chan_id = JC8012_DSI_PHY_LDO_CHAN;
    ldo_config.voltage_mv = JC8012_DSI_PHY_LDO_VOLTAGE_MV;
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_config, &s_jc.ldo_dsi_phy), TAG, "acquire DSI PHY LDO failed");

    // 2. DSI bus.
    esp_lcd_dsi_bus_config_t bus_config = {};
    bus_config.bus_id = 0;
    bus_config.num_data_lanes = JC8012_DSI_LANE_NUM;
    bus_config.phy_clk_src = JC8012_DSI_PHY_CLK_SRC; // chip revision dependent
    bus_config.lane_bit_rate_mbps = JC8012_DSI_LANE_BIT_RATE_MBPS;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_config, &s_jc.dsi_bus), TAG, "create DSI bus failed");

    // 3. DBI command channel to the JD9365 (8-bit cmd / 8-bit param).
    esp_lcd_dbi_io_config_t dbi_config = {};
    dbi_config.virtual_channel = 0;
    dbi_config.lcd_cmd_bits = 8;
    dbi_config.lcd_param_bits = 8;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(s_jc.dsi_bus, &dbi_config, &s_jc.dbi_io), TAG,
                        "create DBI IO failed");

    // 4. Panel description. The JD9365 driver creates the DPI panel itself from vendor_config (do not
    //    call esp_lcd_new_panel_dpi()); init_cmds = NULL uses its built-in init table; 16 bpp sends
    //    COLMOD 0x55 (RGB565). The configs are only read during creation, so locals are fine.
    esp_lcd_dpi_panel_config_t dpi_config = JD9365_800_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB565);
    // Two frame buffers (2 x 2 MB PSRAM): lv_port draws into the hidden one and swaps at frame
    // restart, so no tearing.
    dpi_config.num_fbs = 2;

    jd9365_vendor_config_t vendor_config = {};
    vendor_config.init_cmds = NULL;
    vendor_config.init_cmds_size = 0;
    vendor_config.mipi_config.dsi_bus = s_jc.dsi_bus;
    vendor_config.mipi_config.dpi_config = &dpi_config;
    vendor_config.mipi_config.lane_num = JC8012_DSI_LANE_NUM; // must match bus_config.num_data_lanes

    esp_lcd_panel_dev_config_t panel_dev_config = {};
    panel_dev_config.reset_gpio_num = JC8012_LCD_RST_GPIO;
    panel_dev_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_dev_config.bits_per_pixel = 16;
    panel_dev_config.flags.reset_active_high = 0;
    panel_dev_config.vendor_config = &vendor_config; // required: driver rejects NULL vendor_config

    // 5. Create the panel; the handle is the DPI panel with JD9365 ops.
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9365(s_jc.dbi_io, &panel_dev_config, &s_jc.panel), TAG,
                        "create JD9365 panel failed");

    // 6. Reset (RST pulse, or SWRESET + 120 ms).
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_jc.panel), TAG, "panel reset failed");

    // 7. Init table, sleep-out, then start the DPI video stream.
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_jc.panel), TAG, "panel init failed");

    // 8. Copy-done callback for jc8012_lcd_draw_bitmap() (lv_port replaces it while running).
    esp_lcd_dpi_panel_event_callbacks_t cbs = {};
    cbs.on_color_trans_done = on_color_trans_done;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_jc.panel, &cbs, s_jc.trans_done), TAG,
                        "attach transfer-done callback failed");

    s_jc.width = JC8012_LCD_H_RES;
    s_jc.height = JC8012_LCD_V_RES;
    ESP_LOGI(TAG, "JD9365 %ux%u up: %d lanes @ %d Mbps, RST GPIO %d", s_jc.width, s_jc.height,
             JC8012_DSI_LANE_NUM, JC8012_DSI_LANE_BIT_RATE_MBPS, JC8012_LCD_RST_GPIO);
    return ESP_OK;
}

/* Undo panel_init() in reverse order; safe on a partly initialized driver. */
static void panel_deinit(void)
{
    if (s_jc.panel) {
        esp_lcd_panel_del(s_jc.panel); // Also frees the RST GPIO and frame buffers
        s_jc.panel = NULL;
    }
    if (s_jc.dbi_io) {
        esp_lcd_panel_io_del(s_jc.dbi_io);
        s_jc.dbi_io = NULL;
    }
    if (s_jc.dsi_bus) {
        esp_lcd_del_dsi_bus(s_jc.dsi_bus);
        s_jc.dsi_bus = NULL;
    }
    if (s_jc.ldo_dsi_phy) {
        esp_ldo_release_channel(s_jc.ldo_dsi_phy);
        s_jc.ldo_dsi_phy = NULL;
    }
    if (s_jc.trans_done) {
        vSemaphoreDelete(s_jc.trans_done);
        s_jc.trans_done = NULL;
    }
    s_jc.width = 0;
    s_jc.height = 0;
}

/* DPI has no swap_xy, so only the native orientation is supported. */
esp_err_t jc8012_lcd_set_rotation(jc8012_rotation_t rotation)
{
    ESP_RETURN_ON_FALSE(rotation <= JC8012_ROTATION_270, ESP_ERR_INVALID_ARG, TAG, "invalid rotation");
    ESP_RETURN_ON_FALSE(s_jc.panel, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    ESP_RETURN_ON_FALSE(rotation == JC8012_ROTATION_0, ESP_ERR_NOT_SUPPORTED, TAG,
                        "rotation %d not supported on MIPI DPI, only 0", (int)rotation * 90);
    s_jc.rotation = rotation;
    return ESP_OK;
}

jc8012_rotation_t jc8012_lcd_get_rotation(void) { return s_jc.rotation; }
uint16_t jc8012_lcd_get_width(void) { return s_jc.width; }
uint16_t jc8012_lcd_get_height(void) { return s_jc.height; }
esp_lcd_panel_handle_t jc8012_lcd_get_panel(void) { return s_jc.panel; }
esp_lcd_panel_io_handle_t jc8012_lcd_get_panel_io(void) { return s_jc.dbi_io; }

esp_err_t jc8012_lcd_draw_bitmap(int x_start, int y_start, int x_end, int y_end,
                                 const void *color_data, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(s_jc.panel, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    ESP_RETURN_ON_FALSE(color_data, ESP_ERR_INVALID_ARG, TAG, "color_data is NULL");
    ESP_RETURN_ON_FALSE(x_start >= 0 && y_start >= 0 && x_start < x_end && y_start < y_end &&
                            x_end <= s_jc.width && y_end <= s_jc.height,
                        ESP_ERR_INVALID_ARG, TAG, "area (%d,%d)-(%d,%d) outside %ux%u",
                        x_start, y_start, x_end, y_end, s_jc.width, s_jc.height);

    // Re-attach the completion callback; lv_port may have replaced it
    esp_lcd_dpi_panel_event_callbacks_t cbs = {};
    cbs.on_color_trans_done = on_color_trans_done;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_jc.panel, &cbs, s_jc.trans_done),
                        TAG, "attach transfer-done callback failed");
    xSemaphoreTake(s_jc.trans_done, 0); // Drop a stale completion, if any

    ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(s_jc.panel, x_start, y_start, x_end, y_end, color_data),
                        TAG, "draw bitmap failed");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_jc.trans_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "draw bitmap: copy did not finish in %u ms", (unsigned)timeout_ms);
    return ESP_OK;
}

/* Chunk buffer for fills/patterns: internal DMA RAM if available, else PSRAM (DMA2D reads both). */
static uint16_t *alloc_chunk(size_t pixels)
{
    uint16_t *buf = (uint16_t *)heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        buf = (uint16_t *)heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return buf;
}

esp_err_t jc8012_lcd_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    ESP_RETURN_ON_FALSE(s_jc.panel, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");

    // Clip to the screen
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > s_jc.width ? s_jc.width : x + w;
    int y1 = y + h > s_jc.height ? s_jc.height : y + h;
    if (x0 >= x1 || y0 >= y1) {
        return ESP_OK; // Nothing visible
    }

    const int cw = x1 - x0;
    int chunk_lines = JC8012_FILL_CHUNK_LINES;
    if (chunk_lines > y1 - y0) chunk_lines = y1 - y0;
    const size_t pixels = (size_t)cw * chunk_lines;

    uint16_t *buf = alloc_chunk(pixels);
    ESP_RETURN_ON_FALSE(buf, ESP_ERR_NO_MEM, TAG, "no mem for fill buffer");
    for (size_t i = 0; i < pixels; i++) {
        buf[i] = color;
    }

    esp_err_t ret = ESP_OK;
    for (int row = y0; row < y1 && ret == ESP_OK; row += chunk_lines) {
        int rows = (row + chunk_lines <= y1) ? chunk_lines : (y1 - row);
        ret = jc8012_lcd_draw_bitmap(x0, row, x1, row + rows, buf, JC8012_DRAW_TIMEOUT_MS);
    }
    heap_caps_free(buf);
    return ret;
}

esp_err_t jc8012_lcd_fill_screen(uint16_t color)
{
    return jc8012_lcd_fill_rect(0, 0, s_jc.width, s_jc.height, color);
}

esp_err_t jc8012_lcd_draw_test_pattern(void)
{
    ESP_RETURN_ON_FALSE(s_jc.panel, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");

    static const uint16_t colors[] = {
        0xF800, // Red
        0x07E0, // Green
        0x001F, // Blue
        0xFFE0, // Yellow
        0x07FF, // Cyan
        0xF81F, // Magenta
        0xFFFF, // White
        0x0000, // Black
    };
    const int w = s_jc.width;
    const int h = s_jc.height;

    uint16_t *buf = alloc_chunk((size_t)w * JC8012_FILL_CHUNK_LINES);
    ESP_RETURN_ON_FALSE(buf, ESP_ERR_NO_MEM, TAG, "no mem for pattern buffer");

    esp_err_t ret = ESP_OK;
    for (int y = 0; y < h && ret == ESP_OK; y += JC8012_FILL_CHUNK_LINES) {
        int lines = (y + JC8012_FILL_CHUNK_LINES <= h) ? JC8012_FILL_CHUNK_LINES : (h - y);
        for (int row = 0; row < lines; row++) {
            int abs_y = y + row;
            for (int x = 0; x < w; x++) {
                uint16_t c;
                if (abs_y < h / 2) {
                    c = colors[(x * 8) / w]; // Top half: 8 vertical color bars
                } else {
                    c = (((x / 20) + (abs_y / 20)) % 2 == 0) ? 0xFFFF : 0x2104; // Checkerboard
                }
                buf[row * w + x] = c;
            }
        }
        ret = jc8012_lcd_draw_bitmap(0, y, w, y + lines, buf, JC8012_DRAW_TIMEOUT_MS);
    }
    heap_caps_free(buf);
    return ret;
}

esp_err_t jc8012_lcd_run_self_test(uint32_t cycles, uint32_t step_ms)
{
    ESP_RETURN_ON_ERROR(jc8012_lcd_draw_test_pattern(), TAG, "test pattern failed");
    for (uint32_t i = 0; i < cycles; i++) {
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        ESP_RETURN_ON_ERROR(jc8012_lcd_fill_screen(0xF800), TAG, "red fill failed"); // Verifies R/B order
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        ESP_RETURN_ON_ERROR(jc8012_lcd_fill_screen(0x07E0), TAG, "green fill failed");
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        ESP_RETURN_ON_ERROR(jc8012_lcd_fill_screen(0x001F), TAG, "blue fill failed");
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        ESP_RETURN_ON_ERROR(jc8012_lcd_draw_test_pattern(), TAG, "test pattern failed");
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        ESP_RETURN_ON_ERROR(jc8012_lcd_fill_screen(0x0000), TAG, "black fill failed");
    }
    return ESP_OK;
}

/* ---------------------------------------------------------------------------------------------
 * Touch (GSL3680 on I2C)
 * ------------------------------------------------------------------------------------------- */
static esp_err_t touch_init(void)
{
    // 1. I2C master bus
    i2c_master_bus_config_t bus_config = {};
    bus_config.i2c_port = (i2c_port_num_t)JC8012_TOUCH_I2C_PORT;
    bus_config.sda_io_num = (gpio_num_t)JC8012_TOUCH_SDA_GPIO;
    bus_config.scl_io_num = (gpio_num_t)JC8012_TOUCH_SCL_GPIO;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = true; // Harmless next to external pull-ups
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &s_jc.i2c_bus), TAG, "create I2C bus failed");

    // 2. Reset pulse so the controller answers, then probe it before creating the driver.
    gpio_config_t rst_cfg = {};
    rst_cfg.mode = GPIO_MODE_OUTPUT;
    rst_cfg.pin_bit_mask = BIT64(JC8012_TOUCH_RST_GPIO);
    ESP_RETURN_ON_ERROR(gpio_config(&rst_cfg), TAG, "touch RST GPIO config failed");
    gpio_set_level((gpio_num_t)JC8012_TOUCH_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level((gpio_num_t)JC8012_TOUCH_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_err_t ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < JC8012_TOUCH_PROBE_TRIES && ret != ESP_OK; i++) {
        if (i) {
            vTaskDelay(pdMS_TO_TICKS(JC8012_TOUCH_PROBE_GAP_MS));
        }
        ret = i2c_master_probe(s_jc.i2c_bus, ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS, JC8012_I2C_TIMEOUT_MS);
    }
    ESP_RETURN_ON_FALSE(ret == ESP_OK, ESP_ERR_NOT_FOUND, TAG,
                        "touch controller not found at 0x%02X (SDA %d, SCL %d): %s",
                        ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS, JC8012_TOUCH_SDA_GPIO, JC8012_TOUCH_SCL_GPIO,
                        esp_err_to_name(ret));

    // 3. Panel IO: 8-bit register address, no parameter phase, no control byte
    esp_lcd_panel_io_i2c_config_t io_config = {};
    io_config.dev_addr = ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS;
    io_config.control_phase_bytes = 1;
    io_config.dc_bit_offset = 0;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 0;
    io_config.flags.disable_control_phase = 1;
    io_config.scl_speed_hz = JC8012_TOUCH_I2C_CLOCK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_jc.i2c_bus, &io_config, &s_jc.tp_io), TAG,
                        "create touch panel IO failed");

    // 4. GSL3680 driver (loads the controller firmware, ~1 s). Board correction is done in
    //    touch_process_raw(), leaving the esp_lcd_touch swap/mirror flags free for rotation.
    esp_lcd_touch_config_t tp_config = {};
    tp_config.x_max = JC8012_LCD_H_RES - 1;
    tp_config.y_max = JC8012_LCD_V_RES - 1;
    tp_config.rst_gpio_num = (gpio_num_t)JC8012_TOUCH_RST_GPIO;
    tp_config.int_gpio_num = GPIO_NUM_NC; // Polled
    tp_config.levels.reset = 0;
    tp_config.levels.interrupt = 0;
    tp_config.process_coordinates = touch_process_raw;
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_gsl3680(s_jc.tp_io, &tp_config, &s_jc.touch), TAG,
                        "create GSL3680 touch driver failed");

    ESP_LOGI(TAG, "touch: GSL3680 @0x%02X (SDA %d, SCL %d, RST %d), raw mirror x%d y%d swap%d",
             ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS, JC8012_TOUCH_SDA_GPIO, JC8012_TOUCH_SCL_GPIO,
             JC8012_TOUCH_RST_GPIO, JC8012_TOUCH_RAW_MIRROR_X, JC8012_TOUCH_RAW_MIRROR_Y, JC8012_TOUCH_RAW_SWAP_XY);
    return ESP_OK;
}

static void touch_deinit(void)
{
    if (s_jc.touch) {
        esp_lcd_touch_del(s_jc.touch); // also releases the RST GPIO
        s_jc.touch = NULL;
    } else {
        gpio_reset_pin((gpio_num_t)JC8012_TOUCH_RST_GPIO); // set up by touch_init() before the driver
    }
    if (s_jc.tp_io) {
        esp_lcd_panel_io_del(s_jc.tp_io);
        s_jc.tp_io = NULL;
    }
    if (s_jc.i2c_bus) {
        i2c_del_master_bus(s_jc.i2c_bus);
        s_jc.i2c_bus = NULL;
    }
}

esp_err_t jc8012_touch_read(jc8012_touch_point_t *points, uint8_t max_points, uint8_t *count)
{
    ESP_RETURN_ON_FALSE(points && count && max_points, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    *count = 0;
    ESP_RETURN_ON_FALSE(s_jc.touch, ESP_ERR_INVALID_STATE, TAG, "touch not initialized");
    ESP_RETURN_ON_ERROR(esp_lcd_touch_read_data(s_jc.touch), TAG, "touch read failed");

    uint16_t x[JC8012_TOUCH_MAX_POINTS];
    uint16_t y[JC8012_TOUCH_MAX_POINTS];
    uint16_t strength[JC8012_TOUCH_MAX_POINTS];
    uint8_t n = 0;
    uint8_t cap = max_points < JC8012_TOUCH_MAX_POINTS ? max_points : JC8012_TOUCH_MAX_POINTS;
    if (esp_lcd_touch_get_coordinates(s_jc.touch, x, y, strength, &n, cap)) {
        for (uint8_t i = 0; i < n; i++) {
            points[i].x = x[i];
            points[i].y = y[i];
            points[i].strength = strength[i];
            points[i].raw_x = s_jc.raw_x[i];
            points[i].raw_y = s_jc.raw_y[i];
        }
        *count = n;
    }
    return ESP_OK;
}

bool jc8012_touch_get_last_raw(uint16_t *raw_x, uint16_t *raw_y)
{
    if (!s_jc.touch || !raw_x || !raw_y) {
        return false;
    }
    *raw_x = s_jc.raw_x[0];
    *raw_y = s_jc.raw_y[0];
    return true;
}

esp_lcd_touch_handle_t jc8012_touch_get_handle(void) { return s_jc.touch; }

gpio_num_t jc8012_touch_get_int_gpio(void) { return (gpio_num_t)JC8012_TOUCH_INT_GPIO; }

esp_err_t jc8012_touch_init(void)
{
    ESP_RETURN_ON_FALSE(s_jc.panel && !s_jc.touch && !s_jc.i2c_bus, ESP_ERR_INVALID_STATE, TAG,
                        "touch init: panel not up or touch already on");
    const esp_err_t ret = touch_init();
    if (ret != ESP_OK) {
        touch_deinit();
        ESP_LOGW(TAG, "touch init failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* ---------------------------------------------------------------------------------------------
 * Init / deinit
 * ------------------------------------------------------------------------------------------- */
esp_err_t jc8012_lcd_deinit(void)
{
    if (s_jc.backlight_ready) {
        jc8012_lcd_set_brightness(0);
    }
    touch_deinit();
    if (s_jc.panel) {
        esp_lcd_panel_disp_on_off(s_jc.panel, false);
    }
    panel_deinit();
    backlight_deinit();
    s_jc.rotation = JC8012_ROTATION_0;
    return ESP_OK;
}

static esp_err_t lcd_init_steps(const jc8012_lcd_config_t *config)
{
    // Backlight first, held off, so the uninitialized panel is never visible
    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "backlight init failed");
    ESP_RETURN_ON_ERROR(panel_init(), TAG, "panel init failed");

    if (config->enable_touch) {
        esp_err_t ret = touch_init();
        if (ret != ESP_OK) {
            touch_deinit();
            ESP_RETURN_ON_FALSE(config->touch_optional, ret, TAG, "touch init failed: %s", esp_err_to_name(ret));
            ESP_LOGW(TAG, "touch init failed (%s), continuing without touch", esp_err_to_name(ret));
        }
    }

    ESP_RETURN_ON_ERROR(jc8012_lcd_set_rotation(config->rotation), TAG, "set rotation failed");
    // Clear the frame buffer before the backlight comes on
    ESP_RETURN_ON_ERROR(jc8012_lcd_fill_screen(0x0000), TAG, "clear screen failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_jc.panel, true), TAG, "display on failed"); // DISPON 0x29
    ESP_RETURN_ON_ERROR(jc8012_lcd_set_brightness(config->brightness), TAG, "set brightness failed");
    return ESP_OK;
}

esp_err_t jc8012_lcd_init(const jc8012_lcd_config_t *config)
{
    ESP_RETURN_ON_FALSE(config, ESP_ERR_INVALID_ARG, TAG, "config is NULL");
    ESP_RETURN_ON_FALSE(config->rotation <= JC8012_ROTATION_270, ESP_ERR_INVALID_ARG, TAG, "invalid rotation");
    ESP_RETURN_ON_FALSE(config->rotation == JC8012_ROTATION_0, ESP_ERR_NOT_SUPPORTED, TAG,
                        "rotation %d not supported on MIPI DPI, only 0", (int)config->rotation * 90);
    ESP_RETURN_ON_FALSE(!s_jc.panel, ESP_ERR_INVALID_STATE, TAG, "already initialized");

    esp_err_t ret = lcd_init_steps(config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(ret));
        jc8012_lcd_deinit(); // Undo everything created so far, so init can be retried
        return ret;
    }
    ESP_LOGI(TAG, "ready: %ux%u, rotation %d, touch %s", s_jc.width, s_jc.height, (int)s_jc.rotation * 90,
             s_jc.touch ? "on" : "off");
    return ESP_OK;
}

#endif // SOC_MIPI_DSI_SUPPORTED
