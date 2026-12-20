/**
 * esp_lcd_touch_gsl3680.h
 * esp_lcd_touch driver for the Silead GSL3680 touch controller (I2C 0x40), based on the
 * JC8012P4A1 board vendor's driver. Uses the standard esp_lcd_touch data path, so swap/mirror
 * flags and process_coordinates apply. Single instance (the point-ID algorithm is static).
 **/
#pragma once

#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS (0x40)

// Max points per read (24-byte frame: 4-byte header + 5 x 4-byte points).
#define ESP_LCD_TOUCH_GSL3680_MAX_POINTS (5)

// Create the driver: reset, load RAM firmware (~4600 I2C writes, ~1 s), start. Blocking.
// config x_max/y_max = native resolution - 1; int_gpio_num may be GPIO_NUM_NC. *out_touch NULL on failure.
esp_err_t esp_lcd_touch_new_i2c_gsl3680(esp_lcd_panel_io_handle_t io, const esp_lcd_touch_config_t *config,
                                        esp_lcd_touch_handle_t *out_touch);

// I2C panel IO config: 8-bit register address, no parameter phase, no D/C byte. Set .scl_speed_hz.
#define ESP_LCD_TOUCH_IO_I2C_GSL3680_CONFIG()                 \
    {                                                         \
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_GSL3680_ADDRESS,     \
        .control_phase_bytes = 1,                             \
        .dc_bit_offset = 0,                                   \
        .lcd_cmd_bits = 8,                                    \
        .flags = {                                            \
            .disable_control_phase = 1,                       \
        },                                                    \
    }

#ifdef __cplusplus
}
#endif
