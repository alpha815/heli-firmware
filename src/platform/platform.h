/**
 * platform.h
 * Firmware implementation of the GUI's platform_hooks.h: init entry point.
 **/
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Call once in setup(), before lvgl_port_init() / ui_init(): loads saved settings and applies
// the saved time zone so all mktime() / localtime_r() calls agree.
void platform_init(void);

#ifdef __cplusplus
}
#endif
