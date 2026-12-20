/**
 * esp_lcd_touch_gsl3680.c
 * esp_lcd_touch driver for the Silead GSL3680. Init sequence, register usage and firmware come
 * from the JC8012P4A1 board vendor's driver.
 **/
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gsl3680.h"
#include "esp_lcd_touch_gsl3680_fw.h"
#include "gsl_point_id.h"

static const char *TAG = "gsl3680";

/* Registers */
#define GSL3680_REG_DATA        (0x80) // touch frame: [0] finger count, [1..3] flags, then 4 bytes per point
#define GSL3680_REG_STATUS      (0xB0) // reads 0x5A5A5A5A once the firmware runs
#define GSL3680_REG_PAGE        (0xF0) // page select (1 byte)
#define GSL3680_REG_CLEAR       (0x88)
#define GSL3680_REG_RESET       (0xE0) // 0x88 = hold core in reset, 0x00 = run
#define GSL3680_REG_POWER       (0xE4)
#define GSL3680_REG_BC          (0xBC)

#define GSL3680_FRAME_BYTES     (4 + 4 * ESP_LCD_TOUCH_GSL3680_MAX_POINTS) // 24
#define GSL3680_STATUS_TRIES    (5)
#define GSL3680_STATUS_GAP_MS   (30)

/* Algorithm configuration supplied by the vendor for this panel (passed to gsl_DataInit()).
 * Not const: gsl_DataInit() takes a non-const pointer. Word 0x3200500 = 800 x 1280 resolution. */
static unsigned int gsl_config_data_id[] = {
    0xccb69a,
    0x200,
    0, 0,
    0,
    0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0x1cc86fd6,

    0x40000d00, 0xa, 0xe001a, 0xe001a, 0x3200500, 0, 0x5100, 0x8e00,
    0, 0x320014, 0, 0x14, 0, 0, 0, 0,
    0x8, 0x4000, 0x1000, 0x10170002, 0x10110000, 0, 0, 0x4040404,
    0x1b6db688, 0x64, 0xb3000f, 0xad0019, 0xa60023, 0xa0002d, 0xb3000f, 0xad0019,
    0xa60023, 0xa0002d, 0xb3000f, 0xad0019, 0xa60023, 0xa0002d, 0xb3000f, 0xad0019,
    0xa60023, 0xa0002d, 0x804000, 0x90040, 0x90001, 0, 0, 0,
    0, 0, 0, 0x14012c, 0xa003c, 0xa0078, 0x400, 0x1081,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0, // key_map
    0x3200384, 0x64, 0x503e8, // 0
    0, 0, 0, // 1
    0, 0, 0, // 2
    0, 0, 0, // 3
    0, 0, 0, // 4
    0, 0, 0, // 5
    0, 0, 0, // 6
    0, 0, 0, // 7

    0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0x220,
    0, 0, 0, 0, 0, 0, 0, 0,
    0x10203, 0x4050607, 0x8090a0b, 0xc0d0e0f, 0x10111213, 0x14151617, 0x18191a1b, 0x1c1d1e1f,
    0x20212223, 0x24252627, 0x28292a2b, 0x2c2d2e2f, 0x30313233, 0x34353637, 0x38393a3b, 0x3c3d3e3f,
    0x10203, 0x4050607, 0x8090a0b, 0xc0d0e0f, 0x10111213, 0x14151617, 0x18191a1b, 0x1c1d1e1f,
    0x20212223, 0x24252627, 0x28292a2b, 0x2c2d2e2f, 0x30313233, 0x34353637, 0x38393a3b, 0x3c3d3e3f,

    0x10203, 0x4050607, 0x8090a0b, 0xc0d0e0f, 0x10111213, 0x14151617, 0x18191a1b, 0x1c1d1e1f,
    0x20212223, 0x24252627, 0x28292a2b, 0x2c2d2e2f, 0x30313233, 0x34353637, 0x38393a3b, 0x3c3d3e3f,

    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0x10203, 0x4050607, 0x8090a0b, 0xc0d0e0f, 0x10111213, 0x14151617, 0x18191a1b, 0x1c1d1e1f,
    0x20212223, 0x24252627, 0x28292a2b, 0x2c2d2e2f, 0x30313233, 0x34353637, 0x38393a3b, 0x3c3d3e3f,

    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0,

    0x3,
    0x101, 0, 0x100, 0,
    0x20, 0x10, 0x8, 0x4,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0x4, 0, 0, 0, 0, 0, 0, 0,
    0x3800680, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0,
};

/* ---------------------------------------------------------------------------------------------
 * I2C helpers
 * ------------------------------------------------------------------------------------------- */
static esp_err_t gsl_read(esp_lcd_touch_handle_t tp, uint8_t reg, uint8_t *data, size_t len)
{
    return esp_lcd_panel_io_rx_param(tp->io, reg, data, len);
}

static esp_err_t gsl_write(esp_lcd_touch_handle_t tp, uint8_t reg, const uint8_t *data, size_t len)
{
    return esp_lcd_panel_io_tx_param(tp->io, reg, data, len);
}

static esp_err_t gsl_write_byte(esp_lcd_touch_handle_t tp, uint8_t reg, uint8_t val)
{
    return gsl_write(tp, reg, &val, 1);
}

/* ---------------------------------------------------------------------------------------------
 * Controller bring-up (vendor sequence)
 * ------------------------------------------------------------------------------------------- */

/* Hardware reset pulse (if wired), then hold the core in reset with its power path set up. */
static esp_err_t gsl_reset(esp_lcd_touch_handle_t tp)
{
    if (tp->config.rst_gpio_num != GPIO_NUM_NC) {
        ESP_RETURN_ON_ERROR(gpio_set_level(tp->config.rst_gpio_num, tp->config.levels.reset), TAG, "RST set failed");
        vTaskDelay(pdMS_TO_TICKS(20));
        ESP_RETURN_ON_ERROR(gpio_set_level(tp->config.rst_gpio_num, !tp->config.levels.reset), TAG, "RST set failed");
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_RESET, 0x88), TAG, "reset write failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_POWER, 0x04), TAG, "power write failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    const uint8_t zero[4] = {0};
    ESP_RETURN_ON_ERROR(gsl_write(tp, GSL3680_REG_BC, zero, 4), TAG, "0xBC write failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

static esp_err_t gsl_clear_reg(esp_lcd_touch_handle_t tp)
{
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_RESET, 0x88), TAG, "clear: reset write failed");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_CLEAR, 0x01), TAG, "clear: 0x88 write failed");
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_POWER, 0x04), TAG, "clear: power write failed");
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_RESET, 0x00), TAG, "clear: run write failed");
    vTaskDelay(pdMS_TO_TICKS(20));
    return ESP_OK;
}

/* Write the RAM firmware: page selects (0xF0) are 1 byte, everything else 4 bytes little-endian. */
static esp_err_t gsl_load_fw(esp_lcd_touch_handle_t tp)
{
    const size_t n = sizeof(GSL3680_FW) / sizeof(GSL3680_FW[0]);
    for (size_t i = 0; i < n; i++) {
        const uint32_t v = GSL3680_FW[i].val;
        const uint8_t buf[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        const uint8_t reg = GSL3680_FW[i].offset;
        ESP_RETURN_ON_ERROR(gsl_write(tp, reg, buf, (reg == GSL3680_REG_PAGE) ? 1 : 4), TAG,
                            "firmware write %u/%u failed", (unsigned)i, (unsigned)n);
    }
    ESP_LOGI(TAG, "firmware loaded (%u entries)", (unsigned)n);
    return ESP_OK;
}

/* Release the core and (re)initialize the point-ID algorithm. */
static esp_err_t gsl_startup(esp_lcd_touch_handle_t tp)
{
    ESP_RETURN_ON_ERROR(gsl_write_byte(tp, GSL3680_REG_RESET, 0x00), TAG, "startup write failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    gsl_DataInit(gsl_config_data_id);
    return ESP_OK;
}

/* 0xB0 reads 5A 5A 5A 5A when the firmware is running. */
static bool gsl_firmware_running(esp_lcd_touch_handle_t tp)
{
    uint8_t buf[4] = {0};
    for (int i = 0; i < GSL3680_STATUS_TRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(GSL3680_STATUS_GAP_MS));
        if (gsl_read(tp, GSL3680_REG_STATUS, buf, 4) == ESP_OK &&
            buf[0] == 0x5a && buf[1] == 0x5a && buf[2] == 0x5a && buf[3] == 0x5a) {
            return true;
        }
    }
    ESP_LOGW(TAG, "status 0xB0 = %02x %02x %02x %02x (expected 5a 5a 5a 5a)", buf[3], buf[2], buf[1], buf[0]);
    return false;
}

/* ---------------------------------------------------------------------------------------------
 * esp_lcd_touch callbacks
 * ------------------------------------------------------------------------------------------- */
static esp_err_t gsl3680_read_data(esp_lcd_touch_handle_t tp)
{
    uint8_t d[GSL3680_FRAME_BYTES];
    ESP_RETURN_ON_ERROR(gsl_read(tp, GSL3680_REG_DATA, d, sizeof(d)), TAG, "read touch frame failed");

    // Raw frame -> algorithm input. Point i at d[4 + 4i]: y (16 bit), x (12 bit) + id (high nibble).
    struct gsl_touch_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    int raw_n = d[0];
    if (raw_n > ESP_LCD_TOUCH_GSL3680_MAX_POINTS) {
        raw_n = ESP_LCD_TOUCH_GSL3680_MAX_POINTS;
    }
    for (int i = 0; i < raw_n; i++) {
        const uint8_t *p = &d[4 + 4 * i];
        cinfo.y[i] = (p[1] << 8) | p[0];
        cinfo.x[i] = ((p[3] & 0x0f) << 8) | p[2];
        cinfo.id[i] = (p[3] & 0xf0) >> 4;
    }
    // The algorithm takes the whole header dword (count + flags) as finger_num
    cinfo.finger_num = (d[3] << 24) | (d[2] << 16) | (d[1] << 8) | d[0];

    // Point-ID tracking + filtering; must run on every poll (stateful), touched or not
    gsl_alg_id_main(&cinfo);

    // Frequency-hopping mask requested by the algorithm -> page 0x0A, register 0x08
    unsigned int mask = gsl_mask_tiaoping();
    if (mask > 0 && mask < 0xffffffff) {
        const uint8_t page[4] = {0x0a, 0, 0, 0};
        const uint8_t val[4] = {(uint8_t)mask, (uint8_t)(mask >> 8), (uint8_t)(mask >> 16), (uint8_t)(mask >> 24)};
        gsl_write(tp, GSL3680_REG_PAGE, page, 4);
        gsl_write(tp, 0x08, val, 4);
    }

    // Store the filtered points for get_xy()
    int n = cinfo.finger_num;
    if (n < 0) n = 0;
    if (n > CONFIG_ESP_LCD_TOUCH_MAX_POINTS) n = CONFIG_ESP_LCD_TOUCH_MAX_POINTS;
    if (n > 10) n = 10; // size of gsl_touch_info arrays

    portENTER_CRITICAL(&tp->data.lock);
    tp->data.points = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        tp->data.coords[i].x = (uint16_t)cinfo.x[i];
        tp->data.coords[i].y = (uint16_t)cinfo.y[i];
        tp->data.coords[i].strength = 0; // not reported by the GSL3680
    }
    portEXIT_CRITICAL(&tp->data.lock);
    return ESP_OK;
}

static bool gsl3680_get_xy(esp_lcd_touch_handle_t tp, uint16_t *x, uint16_t *y, uint16_t *strength,
                           uint8_t *point_num, uint8_t max_point_num)
{
    portENTER_CRITICAL(&tp->data.lock);
    *point_num = (tp->data.points > max_point_num) ? max_point_num : tp->data.points;
    for (uint8_t i = 0; i < *point_num; i++) {
        x[i] = tp->data.coords[i].x;
        y[i] = tp->data.coords[i].y;
        if (strength) {
            strength[i] = tp->data.coords[i].strength;
        }
    }
    tp->data.points = 0; // consumed
    portEXIT_CRITICAL(&tp->data.lock);
    return (*point_num > 0);
}

static esp_err_t gsl3680_del(esp_lcd_touch_handle_t tp)
{
    if (tp->config.int_gpio_num != GPIO_NUM_NC) {
        if (tp->config.interrupt_callback) {
            gpio_isr_handler_remove(tp->config.int_gpio_num);
        }
        gpio_reset_pin(tp->config.int_gpio_num);
    }
    if (tp->config.rst_gpio_num != GPIO_NUM_NC) {
        gpio_reset_pin(tp->config.rst_gpio_num);
    }
    heap_caps_free(tp);
    return ESP_OK;
}

/* ---------------------------------------------------------------------------------------------
 * Public
 * ------------------------------------------------------------------------------------------- */
esp_err_t esp_lcd_touch_new_i2c_gsl3680(esp_lcd_panel_io_handle_t io, const esp_lcd_touch_config_t *config,
                                        esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(io && config && out_touch, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    *out_touch = NULL;

    esp_err_t ret = ESP_OK;
    esp_lcd_touch_handle_t tp = (esp_lcd_touch_handle_t)heap_caps_calloc(1, sizeof(esp_lcd_touch_t), MALLOC_CAP_DEFAULT);
    ESP_RETURN_ON_FALSE(tp, ESP_ERR_NO_MEM, TAG, "no mem for GSL3680");

    tp->io = io;
    tp->read_data = gsl3680_read_data;
    tp->get_xy = gsl3680_get_xy;
    tp->del = gsl3680_del;
    tp->data.lock.owner = portMUX_FREE_VAL;
    memcpy(&tp->config, config, sizeof(esp_lcd_touch_config_t));

    // Reset pin (output, released)
    if (tp->config.rst_gpio_num != GPIO_NUM_NC) {
        gpio_config_t rst_cfg = {};
        rst_cfg.mode = GPIO_MODE_OUTPUT;
        rst_cfg.pin_bit_mask = BIT64(tp->config.rst_gpio_num);
        ESP_GOTO_ON_ERROR(gpio_config(&rst_cfg), err, TAG, "RST GPIO config failed");
    }

    // Vendor bring-up: reset -> clear -> reset -> load firmware -> start -> reset -> start
    ESP_GOTO_ON_ERROR(gsl_reset(tp), err, TAG, "reset failed (controller not answering at 0x%02X?)",
                      ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS);
    ESP_GOTO_ON_ERROR(gsl_clear_reg(tp), err, TAG, "clear failed");
    ESP_GOTO_ON_ERROR(gsl_reset(tp), err, TAG, "reset failed");
    ESP_GOTO_ON_ERROR(gsl_load_fw(tp), err, TAG, "firmware load failed");
    ESP_GOTO_ON_ERROR(gsl_startup(tp), err, TAG, "startup failed");
    ESP_GOTO_ON_ERROR(gsl_reset(tp), err, TAG, "reset failed");
    ESP_GOTO_ON_ERROR(gsl_startup(tp), err, TAG, "startup failed");

    // Only a warning (as in the vendor driver), so a slow start does not disable touch
    if (gsl_firmware_running(tp)) {
        ESP_LOGI(TAG, "firmware running");
    }

    // Optional interrupt pin
    if (tp->config.int_gpio_num != GPIO_NUM_NC) {
        gpio_config_t int_cfg = {};
        int_cfg.mode = GPIO_MODE_INPUT;
        int_cfg.intr_type = tp->config.levels.interrupt ? GPIO_INTR_POSEDGE : GPIO_INTR_NEGEDGE;
        int_cfg.pin_bit_mask = BIT64(tp->config.int_gpio_num);
        ESP_GOTO_ON_ERROR(gpio_config(&int_cfg), err, TAG, "INT GPIO config failed");
        if (tp->config.interrupt_callback) {
            ESP_GOTO_ON_ERROR(esp_lcd_touch_register_interrupt_callback(tp, tp->config.interrupt_callback), err, TAG,
                              "INT callback register failed");
        }
    }

    *out_touch = tp;
    return ESP_OK;

err:
    gsl3680_del(tp);
    return ret;
}
