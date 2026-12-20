/**
 * lv_draw_prof.h
 * LVGL render-time profiler per draw-task type (LVGL_PORT_PROFILE builds). Wraps the SW draw unit's
 * dispatch_cb and times each task with the CPU cycle counter; frame time minus task time is
 * reported as "walk" (tree walk, callbacks, dispatch overhead). Driven by lv_port's profiler.
 **/
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Wrap the SW draw unit; call after lv_init(). Safe to call again after a deinit/init cycle.
void lv_draw_prof_install(void);
// Call on LV_EVENT_RENDER_START.
void lv_draw_prof_frame_begin(void);
// Call on LV_EVENT_RENDER_READY; full = frame covered (nearly) the whole screen.
void lv_draw_prof_frame_end(bool full, int64_t frame_us);
// Log the period's breakdown (full frames per frame, partial frames summed) and reset.
void lv_draw_prof_log(const char *tag);

#ifdef __cplusplus
}
#endif
