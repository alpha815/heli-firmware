/**
 * lv_port.cpp
 * LVGL display/touch port for the MIPI-DSI panel: draw buffers, PPA rotation, double-buffered flush.
 * Owns the LVGL task and its recursive mutex.
 **/
#include <Arduino.h>
#include <string.h>
#include <esp_attr.h>
#include <esp_check.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_mipi_dsi.h>
#include <driver/ppa.h>
#include <esp_cache.h>
#include <freertos/semphr.h>
#include <soc/soc_caps.h>
#if !SOC_MIPI_DSI_SUPPORTED || !SOC_PPA_SUPPORTED
#error "lv_port drives a MIPI-DSI panel and rotates with the PPA: ESP32-P4 only"
#endif
#include <lvgl.h>
#include <lvgl_private.h> // lv_global, the frame's invalid areas, lv_area_diff
#include "lv_port.h"
#if LVGL_PORT_PROFILE
#include "lv_draw_prof.h"
#endif

static const char *TAG = "lv_port";

static constexpr int FB_ALIGN_BYTES = 32; // draw buffer alignment
static constexpr lv_color_format_t CF = LV_COLOR_FORMAT_RGB565;
static constexpr int BPP = 2; // bytes per pixel
/* Panel x alignment (px) so every row the PPA writes starts on 8 bytes (see PPA stalls below). */
static constexpr int PPA_X_ALIGN = 8 / BPP;

/* Double buffering: max panel areas tracked per frame (beyond that, their bounding box). */
#define LVGL_PORT_SYNC_RECTS 24
/* Frames redrawing at least 1/N of the screen are double buffered; smaller ones are written into
 * the shown buffer (may tear within their own area for one refresh). */
#define LVGL_PORT_SWAP_SHARE 3
#define LVGL_PORT_SWAP_TIMEOUT_MS 100 // wait for the scan-out to take a swap (~17 ms per frame)
/* The driver reads the frame buffer index a few us before the restart callback runs, so a restart
 * this soon after a swap request may still have used the old index. */
#define LVGL_PORT_SWAP_MARGIN_US 100

/* LVGL task / lock */
static SemaphoreHandle_t lvgl_mux = nullptr;
static TaskHandle_t lvgl_task_handle = nullptr;
static volatile bool s_task_stop = false;
static SemaphoreHandle_t s_task_exit_sem = nullptr;

/* Display / flush state. At most one flush is in flight (LVGL waits in flush_wait_cb). */
static struct
{
    esp_lcd_panel_handle_t panel = nullptr;
    bool (*touch_read)(uint16_t *x, uint16_t *y, bool *pressed) = nullptr;
    bool dpi_cb_registered = false; // the DPI panel's callbacks are ours
    lv_display_t *disp = nullptr;
    lv_indev_t *indev = nullptr;
    void *buf1 = nullptr;
    void *buf2 = nullptr;
    int hor_res = 0; // LVGL resolution (rotated)
    int ver_res = 0;
    int panel_w = 0; // native panel resolution
    int panel_h = 0;
    bool rotated = false; // 90 deg: PPA rotates every flush; else draw_bitmap copies it
    ppa_client_handle_t ppa = nullptr; // SRM client
    ppa_srm_rotation_angle_t ppa_angle = PPA_SRM_ROTATION_ANGLE_270; // turns the picture clockwise
    uint8_t *ppa_fbs[2] = {};          // DPI frame buffers ([1] null: single buffered)
    size_t ppa_fb_size = 0;
    /* Double buffering: a frame is rotated into the hidden buffer and shown at the next scan-out
     * frame restart, so no tearing. See flush_ppa(). */
    int back = 0;                      // buffer the PPA writes (hidden one when double)
    bool frame_open = false;           // first chunk of a frame sent, last not yet
    bool swap_pending = false;         // swap requested, not yet observed
    uint32_t swap_seen = 0;            // restart count at the swap request
    uint32_t swap_us = 0;              // time of the swap request
    volatile uint32_t restarts = 0;    // scan-out restarts, set in ISR
    volatile uint32_t restart_us = 0;  // time of the last restart, ISR (wraps every ~71 min)
    SemaphoreHandle_t restart_sem = nullptr;
    bool frame_swap = false;           // this (large) frame goes to the hidden buffer and swaps
    /* miss: panel areas where hidden and shown buffers differ; cur: areas of the swapped frame
     * being written (they become the difference after its swap) */
    lv_area_t miss[LVGL_PORT_SYNC_RECTS], cur[LVGL_PORT_SYNC_RECTS];
    int nmiss = 0, ncur = 0;
    struct // last PPA job started, reported on a stall
    {
        const char *what;
        lv_area_t pa; // panel area written
        int angle;    // degrees, as passed to the PPA
        int64_t t0_us;
    } job = {};
    SemaphoreHandle_t done_sem = nullptr;
    volatile bool busy = false; // async transfer pending
    bool lv_inited = false;
} s_port;

#if LVGL_PORT_PROFILE
/* Render/flush statistics, logged every LVGL_PORT_PROFILE_PERIOD_MS. */
static struct
{
    int64_t frame_start_us = 0;
    uint32_t frame_px = 0; // pixels flushed in the current frame
    uint32_t frames = 0;
    uint32_t full_frames = 0; // frames that covered (nearly) the whole screen
    int64_t full_sum_us = 0;
    int64_t full_max_us = 0;
    int64_t dma_wait_us = 0; // LVGL blocked on an async transfer
    int64_t swap_wait_us = 0; // waiting for the scan-out to take a swap
    int64_t sync_us = 0;      // copying the last frame's areas into the hidden buffer
    uint64_t sync_px = 0;
    uint32_t swaps = 0;
    uint32_t in_place = 0;    // small frames written into the shown buffer
    uint32_t flush_async = 0;
    uint32_t flush_cpu = 0;
    uint32_t async_fail = 0;
    int64_t last_log_us = 0;
} s_prof;
#define PROF(x) x
#else
#define PROF(x)
#endif

static uint32_t lvgl_tick_cb(void)
{
    return millis();
}

/* ---------------------------------------------------------------------------
 * Flush
 * ------------------------------------------------------------------------- */

/* Async transfer finished (ISR). */
static bool IRAM_ATTR flush_done_from_isr()
{
    BaseType_t hp_task_woken = pdFALSE;
    s_port.busy = false;
    xSemaphoreGiveFromISR(s_port.done_sem, &hp_task_woken);
    return hp_task_woken == pdTRUE;
}

/* DPI copy of the draw buffer into the frame buffer finished (ISR). */
static bool IRAM_ATTR dpi_color_done_cb(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                                        void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    return flush_done_from_isr();
}

/* Scan-out restart (every frame, ~60 Hz, ISR): a swap requested before this point is now shown. */
static bool IRAM_ATTR dpi_restart_cb(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                                     void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_port.restart_us = (uint32_t)esp_timer_get_time();
    s_port.restarts = s_port.restarts + 1;
    if (s_port.swap_pending && s_port.restart_sem)
    {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(s_port.restart_sem, &woken);
        return woken == pdTRUE;
    }
    return false;
}

/* ---------------------------------------------------------------------------
 * Rotation 90 (picture turned clockwise on the panel; pw = native panel width)
 *   logical (x, y) -> panel (pw-1-y, x)
 * ------------------------------------------------------------------------- */

/* Native panel point -> logical point (inverse of the mapping above). */
static void panel_to_logical(int px, int py, int32_t *x, int32_t *y)
{
    *x = s_port.rotated ? py : px;
    *y = s_port.rotated ? s_port.panel_w - 1 - px : py;
}

/* Logical area -> the panel area it covers. */
static void logical_to_panel_area(const lv_area_t *in, lv_area_t *out)
{
    if (!s_port.rotated)
    {
        *out = *in;
        return;
    }
    out->x1 = s_port.panel_w - 1 - in->y2;
    out->x2 = s_port.panel_w - 1 - in->y1;
    out->y1 = in->x1;
    out->y2 = in->x2;
}

/* PPA completion ISR. user_data is null for the blocking direction probe. */
static bool IRAM_ATTR ppa_done_cb(ppa_client_handle_t client, ppa_event_data_t *event, void *user_data)
{
    (void)client;
    (void)event;
    return user_data ? flush_done_from_isr() : false;
}

static bool wait_flush_done(uint32_t timeout_ms);

/* PPA stalls: the 2D-DMA can miss the end of a job's last small transfer unit (DIG-734, worked
 * around in ppa_srm.c), so the job never completes and the client cannot take another. Rows not
 * starting on 8 bytes trigger it (esp-idf #19096), and the driver workaround misses a last unit of
 * exactly the FIFO depth (esp-idf #19462). The port therefore
 *  - keeps every PPA row 8-byte aligned (lvgl_rounder_cb, PPA_X_ALIGN),
 *  - splits jobs whose last unit is exactly the FIFO depth (ppa_tail_at_fifo_depth),
 *  - restarts the device if a job is still lost (ppa_wedged), reporting it on next boot. */

/* True if a w x h block rotated 90/270 splits into several units with the last one exactly the
 * 2D-DMA FIFO depth (12 x 128 bits). Mirrors ppa_srm.c (scale 1, RGB565). */
static bool ppa_tail_at_fifo_depth(int w, int h)
{
    const int bw = h; // output block
    const int bh = w;
    const int unit_w = 64; // RGB565
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
    const int mb = 16; // macro block, as the driver sets it
#else
    const int mb = 32;
#endif
    if (bw <= unit_w && bh <= mb)
    {
        return false; // one unit
    }
    const int wl = bw % unit_w ? bw % unit_w : unit_w;
    const int hl = bh % mb ? bh % mb : mb;
    return wl * hl * BPP * 8 == 12 * 128;
}

#define PPA_FAULT_MAGIC 0x50504157u // "PPAW"
static __NOINIT_ATTR struct
{
    uint32_t magic;
    char what[12];
    int16_t x, y, w, h, angle;
    uint32_t age_ms;
    uint32_t uptime_s;
} s_ppa_fault;

[[noreturn]] static void ppa_wedged()
{
    const int64_t now = esp_timer_get_time();
    const lv_area_t &a = s_port.job.pa;
    strlcpy(s_ppa_fault.what, s_port.job.what ? s_port.job.what : "?", sizeof(s_ppa_fault.what));
    s_ppa_fault.x = (int16_t)a.x1;
    s_ppa_fault.y = (int16_t)a.y1;
    s_ppa_fault.w = (int16_t)lv_area_get_width(&a);
    s_ppa_fault.h = (int16_t)lv_area_get_height(&a);
    s_ppa_fault.angle = (int16_t)s_port.job.angle;
    s_ppa_fault.age_ms = (uint32_t)((now - s_port.job.t0_us) / 1000);
    s_ppa_fault.uptime_s = (uint32_t)(now / 1000000);
    s_ppa_fault.magic = PPA_FAULT_MAGIC;
    ESP_LOGE(TAG, "PPA stalled: %s %dx%d at panel (%d,%d), angle %d, not done after %lu ms: restarting",
             s_ppa_fault.what, s_ppa_fault.w, s_ppa_fault.h, s_ppa_fault.x, s_ppa_fault.y, s_ppa_fault.angle,
             (unsigned long)s_ppa_fault.age_ms);
    vTaskDelay(pdMS_TO_TICKS(100)); // let the log out
    esp_restart();
}

/* At init: report a stall that caused the last restart. */
static void ppa_report_fault()
{
    if (s_ppa_fault.magic == PPA_FAULT_MAGIC && esp_reset_reason() == ESP_RST_SW)
    {
        s_ppa_fault.what[sizeof(s_ppa_fault.what) - 1] = 0;
        ESP_LOGE(TAG, "Restarted after a PPA stall: %s %dx%d at panel (%d,%d), angle %d, %lu ms, %lu s after boot",
                 s_ppa_fault.what, s_ppa_fault.w, s_ppa_fault.h, s_ppa_fault.x, s_ppa_fault.y, s_ppa_fault.angle,
                 (unsigned long)s_ppa_fault.age_ms, (unsigned long)s_ppa_fault.uptime_s);
    }
    s_ppa_fault.magic = 0;
}

/* Start a PPA job (panel area pa); ppa_done_cb clears busy when it is done. */
static esp_err_t ppa_start(ppa_srm_oper_config_t *op, const char *what, const lv_area_t *pa)
{
    op->mode = PPA_TRANS_MODE_NON_BLOCKING;
    op->user_data = &s_port;
    s_port.job.what = what;
    s_port.job.pa = *pa;
    s_port.job.angle = (int)op->rotation_angle * 90;
    s_port.job.t0_us = esp_timer_get_time();
    s_port.busy = true; // before starting: the done ISR may fire before the call returns
    esp_err_t err = ppa_do_scale_rotate_mirror(s_port.ppa, op);
    if (err != ESP_OK)
    {
        s_port.busy = false;
    }
    return err;
}

/* Run a PPA job to completion. Non-blocking mode plus timeout, so a lost job restarts the device
 * (ppa_wedged) instead of hanging the LVGL task. */
static esp_err_t ppa_run(ppa_srm_oper_config_t *op, const char *what, const lv_area_t *pa)
{
    esp_err_t err = ppa_start(op, what, pa);
    if (err == ESP_OK && !wait_flush_done(LVGL_PORT_FLUSH_TIMEOUT_MS))
    {
        ppa_wedged();
    }
    return err;
}

enum class PpaFlush : uint8_t
{
    ASYNC, // queued: ppa_done_cb releases the buffer
    DONE,  // finished before returning: the caller releases it
    FAIL,
};

static bool ppa_double() { return s_port.ppa_fbs[1] != nullptr; }

/* Wait until the last requested swap has happened, so the buffer the PPA writes next is hidden. */
static void swap_wait()
{
    if (!s_port.swap_pending)
    {
        return;
    }
    PROF(const int64_t t0 = esp_timer_get_time());
    int64_t waited_us = 0;
    while (s_port.swap_pending)
    {
        const uint32_t n = s_port.restarts;
        const uint32_t at = s_port.restart_us;
        if (n != s_port.swap_seen)
        {
            if ((int32_t)(at - s_port.swap_us) > LVGL_PORT_SWAP_MARGIN_US)
            {
                s_port.swap_pending = false; // this restart read the new index
                break;
            }
            s_port.swap_seen = n; // too close to the request: wait for the next restart
        }
        const int64_t w0 = esp_timer_get_time();
        xSemaphoreTake(s_port.restart_sem, pdMS_TO_TICKS(20));
        waited_us += esp_timer_get_time() - w0;
        if (waited_us >= (int64_t)LVGL_PORT_SWAP_TIMEOUT_MS * 1000)
        {
            ESP_LOGW(TAG, "No DSI frame restart for %d ms: swap assumed", LVGL_PORT_SWAP_TIMEOUT_MS);
            s_port.swap_pending = false;
        }
    }
    PROF(s_prof.swap_wait_us += esp_timer_get_time() - t0);
}

/* Show the buffer just written from the next frame restart. Passing a pointer into a frame buffer
 * makes the DPI driver switch to it without copying; it only syncs the cache of the one line given
 * (the PPA wrote via DMA). */
static void swap_request()
{
    esp_lcd_panel_draw_bitmap(s_port.panel, 0, 0, s_port.panel_w, 1, s_port.ppa_fbs[s_port.back]);
    s_port.swap_us = (uint32_t)esp_timer_get_time(); // index already changed
    s_port.swap_seen = s_port.restarts;
    s_port.swap_pending = true;
    s_port.back ^= 1;
    PROF(s_prof.swaps++);
}

/* Copy one panel area between frame buffers, unrotated (blocking). */
static esp_err_t ppa_copy(const lv_area_t *r, uint8_t *from, uint8_t *to)
{
    ppa_srm_oper_config_t op = {};
    op.in.buffer = from;
    op.in.pic_w = s_port.panel_w;
    op.in.pic_h = s_port.panel_h;
    op.in.block_w = lv_area_get_width(r);
    op.in.block_h = lv_area_get_height(r);
    op.in.block_offset_x = r->x1;
    op.in.block_offset_y = r->y1;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = to;
    op.out.buffer_size = s_port.ppa_fb_size;
    op.out.pic_w = s_port.panel_w;
    op.out.pic_h = s_port.panel_h;
    op.out.block_offset_x = r->x1;
    op.out.block_offset_y = r->y1;
    op.out.srm_cm = op.in.srm_cm;
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    op.scale_x = 1.0f;
    op.scale_y = 1.0f;
    return ppa_run(&op, "copy", r);
}

/* Add a panel area to a list; past the limit the list becomes its bounding box. */
static void add_rect(lv_area_t *list, int *n, const lv_area_t *pa)
{
    if (*n < LVGL_PORT_SYNC_RECTS)
    {
        list[(*n)++] = *pa;
        return;
    }
    lv_area_t b = *pa;
    for (int i = 0; i < *n; i++)
    {
        b.x1 = LV_MIN(b.x1, list[i].x1);
        b.y1 = LV_MIN(b.y1, list[i].y1);
        b.x2 = LV_MAX(b.x2, list[i].x2);
        b.y2 = LV_MAX(b.y2, list[i].y2);
    }
    list[0] = b;
    *n = 1;
}

/* This frame's invalid areas in panel coordinates (all known at the first chunk); returns pixels. */
static uint32_t frame_areas(lv_display_t *disp, lv_area_t *out, int *n)
{
    uint32_t px = 0;
    *n = 0;
    for (uint32_t i = 0; i < disp->inv_p && *n < LV_INV_BUF_SIZE; i++)
    {
        if (!disp->inv_area_joined[i])
        {
            logical_to_panel_area(&disp->inv_areas[i], &out[*n]);
            px += lv_area_get_size(&out[(*n)++]);
        }
    }
    return px;
}

/* Copy the areas where the hidden buffer is behind the shown one, minus what this frame redraws. */
#define SYNC_WORK 32
static void sync_hidden(const lv_area_t *fr, int nfr)
{
    PROF(const int64_t t0 = esp_timer_get_time());
    static lv_area_t work[SYNC_WORK], next[SYNC_WORK];
    uint8_t *shown = s_port.ppa_fbs[s_port.back ^ 1];
    uint8_t *hidden = s_port.ppa_fbs[s_port.back];
    for (int r = 0; r < s_port.nmiss; r++)
    {
        int nw = 1;
        work[0] = s_port.miss[r];
        for (int c = 0; c < nfr && nw > 0; c++)
        {
            int nn = 0;
            for (int k = 0; k < nw; k++)
            {
                lv_area_t piece[4];
                const int8_t n = lv_area_diff(piece, &work[k], &fr[c]);
                /* Split only if the pieces fit while reserving a slot per remaining rect, so nn
                 * stays within SYNC_WORK. Copying a rect whole is merely redundant. */
                if (n < 0 || nn + n + (nw - k - 1) > SYNC_WORK) // untouched, or no room: whole
                {
                    next[nn++] = work[k];
                    continue;
                }
                for (int j = 0; j < n; j++)
                {
                    next[nn++] = piece[j];
                }
            }
            memcpy(work, next, sizeof(work[0]) * nn);
            nw = nn;
        }
        for (int k = 0; k < nw; k++)
        {
            esp_err_t err = ppa_copy(&work[k], shown, hidden);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "PPA buffer sync failed: %s", esp_err_to_name(err));
                break;
            }
            PROF(s_prof.sync_px += lv_area_get_size(&work[k]));
        }
    }
    s_port.nmiss = 0;
    PROF(s_prof.sync_us += esp_timer_get_time() - t0);
}

/* Rotate one rendered area into a DPI frame buffer. Double buffered, the first chunk of a frame
 * waits for the last swap, then:
 *  - large frame: sync the hidden buffer, rotate all chunks into it, wait for the last, swap.
 *  - small frame: rotate straight into the shown buffer and record the areas the hidden one lacks.
 * Single buffered: straight into the one buffer. */
static PpaFlush flush_ppa(const lv_area_t *area, uint8_t *px_map, bool last)
{
    const int w = lv_area_get_width(area);
    const int h = lv_area_get_height(area);
    lv_area_t pa;
    logical_to_panel_area(area, &pa);

    const bool dbl = ppa_double();
    if (dbl && !s_port.frame_open)
    {
        s_port.frame_open = true;
        swap_wait();
        static lv_area_t fr[LV_INV_BUF_SIZE];
        int nfr = 0;
        const uint32_t px = frame_areas(s_port.disp, fr, &nfr);
        s_port.frame_swap = px * LVGL_PORT_SWAP_SHARE >= (uint32_t)s_port.panel_w * s_port.panel_h;
        if (s_port.frame_swap)
        {
            sync_hidden(fr, nfr);
        }
        PROF(if (!s_port.frame_swap) s_prof.in_place++);
    }
    const bool swap = dbl && s_port.frame_swap;
    if (dbl)
    {
        if (swap)
        {
            add_rect(s_port.cur, &s_port.ncur, &pa);
        }
        else
        {
            add_rect(s_port.miss, &s_port.nmiss, &pa); // hidden buffer now lacks it
        }
    }

    /* rows [r0, r0 + n) of the rendered area, rotated into the frame buffer */
    uint8_t *const out = s_port.ppa_fbs[dbl && !swap ? s_port.back ^ 1 : s_port.back];
    auto rows_op = [&](int r0, int n, ppa_srm_oper_config_t *op, lv_area_t *rpa)
    {
        lv_area_t ra = *area;
        ra.y1 = area->y1 + r0;
        ra.y2 = ra.y1 + n - 1;
        logical_to_panel_area(&ra, rpa);
        *op = {};
        op->in.buffer = px_map;
        op->in.pic_w = w;
        op->in.pic_h = h;
        op->in.block_w = w;
        op->in.block_h = n;
        op->in.block_offset_y = r0;
        op->in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        op->out.buffer = out;
        op->out.buffer_size = s_port.ppa_fb_size;
        op->out.pic_w = s_port.panel_w;
        op->out.pic_h = s_port.panel_h;
        op->out.block_offset_x = rpa->x1;
        op->out.block_offset_y = rpa->y1;
        op->out.srm_cm = op->in.srm_cm;
        op->rotation_angle = s_port.ppa_angle;
        op->scale_x = 1.0f;
        op->scale_y = 1.0f;
    };

    /* Last unit at FIFO depth: send the first `head` rows as a separate blocking job (one job per
     * client), chosen in aligned steps so neither part hits the case. */
    int head = 0;
    if (ppa_tail_at_fifo_depth(w, h))
    {
        for (int k = h - PPA_X_ALIGN; k > 0; k -= PPA_X_ALIGN)
        {
            if (!ppa_tail_at_fifo_depth(w, k) && !ppa_tail_at_fifo_depth(w, h - k))
            {
                head = k;
                break;
            }
        }
    }
    ppa_srm_oper_config_t op;
    lv_area_t rpa;
    esp_err_t err = ESP_OK;
    if (head)
    {
        rows_op(0, head, &op, &rpa);
        err = ppa_run(&op, "rotate", &rpa);
    }
    const bool finish = swap && last; // the swap needs this chunk in the buffer
    if (err == ESP_OK)
    {
        rows_op(head, h - head, &op, &rpa);
        err = finish ? ppa_run(&op, "rotate", &rpa) : ppa_start(&op, "rotate", &rpa);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PPA rotate (%d,%d %dx%d) failed: %s", (int)area->x1, (int)area->y1, w, h,
                 esp_err_to_name(err));
    }
    if (last)
    {
        s_port.frame_open = false;
    }
    if (finish)
    {
        /* after the swap the newly hidden buffer lacks exactly this frame */
        memcpy(s_port.miss, s_port.cur, sizeof(s_port.cur[0]) * s_port.ncur);
        s_port.nmiss = s_port.ncur;
        s_port.ncur = 0;
        swap_request();
        return err == ESP_OK ? PpaFlush::DONE : PpaFlush::FAIL;
    }
    return err == ESP_OK ? PpaFlush::ASYNC : PpaFlush::FAIL;
}

/* Probe the direction of PPA_SRM_ROTATION_ANGLE_90 by rotating a 4x2 picture: the top-left pixel
 * lands bottom-left for counter-clockwise, top-right for clockwise. */
static bool ppa_probe_ccw()
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    const size_t bytes = 64; // one cache line, enough for 8 pixels
    uint8_t *in = static_cast<uint8_t *>(heap_caps_aligned_calloc(64, 1, bytes, caps));
    uint8_t *out = static_cast<uint8_t *>(heap_caps_aligned_calloc(64, 1, bytes, caps));
    bool ccw = true;
    if (in && out)
    {
        in[0] = 0xA5; // marks pixel (0,0) of the 4x2 input
        ppa_srm_oper_config_t op = {};
        op.in.buffer = in;
        op.in.pic_w = 4;
        op.in.pic_h = 2;
        op.in.block_w = 4;
        op.in.block_h = 2;
        op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        op.out.buffer = out;
        op.out.buffer_size = bytes;
        op.out.pic_w = 2; // the 2x4 result
        op.out.pic_h = 4;
        op.out.srm_cm = op.in.srm_cm;
        op.rotation_angle = PPA_SRM_ROTATION_ANGLE_90;
        op.scale_x = 1.0f;
        op.scale_y = 1.0f;
        op.mode = PPA_TRANS_MODE_BLOCKING;
        op.user_data = nullptr;
        esp_err_t err = ppa_do_scale_rotate_mirror(s_port.ppa, &op);
        if (err == ESP_OK)
        {
            esp_cache_msync(out, bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            const bool bottom_left = out[(3 * 2 + 0) * BPP] == 0xA5;
            const bool top_right = out[(0 * 2 + 1) * BPP] == 0xA5;
            if (top_right && !bottom_left)
            {
                ccw = false;
                ESP_LOGW(TAG, "PPA ANGLE_90 turns clockwise here (documented counter-clockwise)");
            }
            else if (!bottom_left)
            {
                ESP_LOGW(TAG, "PPA direction probe inconclusive, assuming counter-clockwise");
            }
        }
        else
        {
            ESP_LOGW(TAG, "PPA direction probe failed (%s), assuming counter-clockwise", esp_err_to_name(err));
        }
    }
    heap_caps_free(in);
    heap_caps_free(out);
    return ccw;
}

/* Register the SRM client and get the DPI frame buffer(s) it writes into. */
static esp_err_t ppa_init()
{
    void *fb0 = nullptr, *fb1 = nullptr;
    /* num_fbs = 2: double buffered; 1: written in place */
    if (esp_lcd_dpi_panel_get_frame_buffer(s_port.panel, 2, &fb0, &fb1) != ESP_OK || !fb1)
    {
        fb1 = nullptr;
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_port.panel, 1, &fb0), TAG, "no DPI frame buffer");
    }
    ESP_RETURN_ON_FALSE(fb0, ESP_ERR_INVALID_STATE, TAG, "no DPI frame buffer");
    s_port.ppa_fbs[0] = static_cast<uint8_t *>(fb0);
    s_port.ppa_fbs[1] = static_cast<uint8_t *>(fb1);
    s_port.ppa_fb_size = (size_t)s_port.panel_w * s_port.panel_h * BPP;
    s_port.back = fb1 ? 1 : 0; // DPI driver starts on buffer 0
    if (fb1)
    {
        s_port.restart_sem = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_port.restart_sem, ESP_ERR_NO_MEM, TAG, "no memory");
    }

    ppa_client_config_t cfg = {};
    cfg.oper_type = PPA_OPERATION_SRM;
    cfg.max_pending_trans_num = 1; // one flush in flight at a time
    ESP_RETURN_ON_ERROR(ppa_register_client(&cfg, &s_port.ppa), TAG, "PPA client registration failed");
    ppa_event_callbacks_t cbs = {};
    cbs.on_trans_done = ppa_done_cb;
    esp_err_t err = ppa_client_register_event_callbacks(s_port.ppa, &cbs);
    if (err != ESP_OK)
    {
        ppa_unregister_client(s_port.ppa);
        s_port.ppa = nullptr;
        ESP_LOGE(TAG, "PPA callback registration failed: %s", esp_err_to_name(err));
        return err;
    }
    /* CCW 270 = CW 90, if the probe confirms CCW */
    s_port.ppa_angle = ppa_probe_ccw() ? PPA_SRM_ROTATION_ANGLE_270 : PPA_SRM_ROTATION_ANGLE_90;
    if (s_port.panel_w % PPA_X_ALIGN)
    {
        ESP_LOGW(TAG, "Panel width %d is not a multiple of %d px: PPA rows not all 8-byte aligned",
                 s_port.panel_w, PPA_X_ALIGN);
    }
    return ESP_OK;
}

/* Rotation 0: draw_bitmap() DMA-copies the area, dpi_color_done_cb releases it. Rotated: flush_ppa. */
static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const int w = lv_area_get_width(area);
    const int h = lv_area_get_height(area);
    PROF(s_prof.frame_px += (uint32_t)w * h);

    if (s_port.rotated)
    {
        switch (flush_ppa(area, px_map, lv_display_flush_is_last(disp)))
        {
        case PpaFlush::ASYNC:
            PROF(s_prof.flush_async++);
            return; // completion via ppa_done_cb -> lvgl_flush_wait_cb()
        case PpaFlush::DONE:
            PROF(s_prof.flush_cpu++);
            break;
        default:
            PROF(s_prof.async_fail++);
            break;
        }
        lv_display_flush_ready(disp);
        return;
    }

    /* Mark busy before starting: the done ISR may fire before draw_bitmap() returns. */
    s_port.busy = true;
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_port.panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);
    if (err == ESP_OK)
    {
        PROF(s_prof.flush_async++);
        return;
    }
    s_port.busy = false;
    PROF(s_prof.async_fail++);
    ESP_LOGE(TAG, "draw_bitmap(%d,%d %dx%d) failed: %s", (int)area->x1, (int)area->y1, w, h, esp_err_to_name(err));
    lv_display_flush_ready(disp);
}

/* Block until the in-flight async transfer (if any) is done. Returns false on timeout. */
static bool wait_flush_done(uint32_t timeout_ms)
{
    uint32_t waited_ms = 0;
    while (s_port.busy)
    {
        /* Re-check the flag on each wake-up: the semaphore may hold a stale give. */
        if (xSemaphoreTake(s_port.done_sem, pdMS_TO_TICKS(100)) != pdTRUE)
        {
            waited_ms += 100;
            if (waited_ms >= timeout_ms && s_port.busy)
            {
                return false;
            }
        }
    }
    return true;
}

/* LVGL needs the in-flight buffer back: block on the semaphore instead of LVGL's busy-spin. */
static void lvgl_flush_wait_cb(lv_display_t *disp)
{
    (void)disp;
    PROF(int64_t t0 = esp_timer_get_time());
    if (!wait_flush_done(LVGL_PORT_FLUSH_TIMEOUT_MS))
    {
        if (s_port.rotated)
        {
            ppa_wedged(); // the flush was a PPA job
        }
        ESP_LOGE(TAG, "DPI flush timed out");
        s_port.busy = false;
    }
    PROF(s_prof.dma_wait_us += esp_timer_get_time() - t0);
}

/* Rotated: snap invalidated areas to PPA_X_ALIGN along logical y (= panel x), so every PPA row
 * starts on 8 bytes; LVGL also cuts its chunks to this rounding (see PPA stalls above). */
static void lvgl_rounder_cb(lv_event_t *e)
{
    lv_area_t *area = lv_event_get_invalidated_area(e);
    area->y1 &= ~(PPA_X_ALIGN - 1);
    area->y2 = LV_MIN(area->y2 | (PPA_X_ALIGN - 1), s_port.ver_res - 1);
}

/* ---------------------------------------------------------------------------
 * Flush completion wiring
 * ------------------------------------------------------------------------- */

static esp_err_t attach_dpi_done_cb()
{
    esp_lcd_dpi_panel_event_callbacks_t cbs = {};
    cbs.on_color_trans_done = dpi_color_done_cb;
    cbs.on_frame_buf_complete = dpi_restart_cb; // double buffering: swap observed
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_port.panel, &cbs, nullptr),
                        TAG, "register DPI panel callback failed");
    s_port.dpi_cb_registered = true;
    return ESP_OK;
}

static void detach_done_cbs()
{
    if (s_port.dpi_cb_registered)
    {
        esp_lcd_dpi_panel_event_callbacks_t cbs = {};
        esp_lcd_dpi_panel_register_event_callbacks(s_port.panel, &cbs, nullptr);
        s_port.dpi_cb_registered = false;
    }
}

#if LVGL_PORT_PROFILE
static void prof_event_cb(lv_event_t *e)
{
    const int64_t now = esp_timer_get_time();

    if (lv_event_get_code(e) == LV_EVENT_RENDER_START)
    {
        s_prof.frame_start_us = now;
        s_prof.frame_px = 0;
        lv_draw_prof_frame_begin();
        return;
    }

    /* LV_EVENT_RENDER_READY: all chunks handed to flush (the last may still be in DMA). */
    const int64_t dt = now - s_prof.frame_start_us;
    s_prof.frames++;
    const bool full = s_prof.frame_px >= (uint32_t)s_port.hor_res * s_port.ver_res * 9 / 10;
    lv_draw_prof_frame_end(full, dt);
    if (full)
    {
        s_prof.full_frames++;
        s_prof.full_sum_us += dt;
        if (dt > s_prof.full_max_us)
        {
            s_prof.full_max_us = dt;
        }
    }

    if (now - s_prof.last_log_us >= (int64_t)LVGL_PORT_PROFILE_PERIOD_MS * 1000)
    {
        ESP_LOGI(TAG, "prof: %lu frames, full: %lu avg %lld ms max %lld ms | flush async %lu cpu %lu fail %lu | "
                      "dma wait %lld ms | swaps %lu in place %lu, vsync wait %lld ms, sync %lld ms %llu kpx | "
                      "int free %u min %u",
                 (unsigned long)s_prof.frames, (unsigned long)s_prof.full_frames,
                 s_prof.full_frames ? s_prof.full_sum_us / s_prof.full_frames / 1000 : 0LL,
                 s_prof.full_max_us / 1000,
                 (unsigned long)s_prof.flush_async, (unsigned long)s_prof.flush_cpu,
                 (unsigned long)s_prof.async_fail,
                 s_prof.dma_wait_us / 1000, (unsigned long)s_prof.swaps, (unsigned long)s_prof.in_place,
                 s_prof.swap_wait_us / 1000, s_prof.sync_us / 1000, (unsigned long long)(s_prof.sync_px / 1000),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
        lv_draw_prof_log(TAG);
        const int64_t last = now;
        s_prof = {};
        s_prof.last_log_us = last;
    }
}
#endif

/* ---------------------------------------------------------------------------
 * Draw buffers
 * ------------------------------------------------------------------------- */

/* Allocate two draw buffers in internal DMA SRAM (much faster to render into), shrinking the line
 * count until both fit, each <= max_bytes (0 = no limit), with LVGL_PORT_INTERNAL_RESERVE left
 * free. Falls back to PSRAM. Returns the line count, 0 on failure. */
static int alloc_draw_bufs(size_t *buf_size, bool *internal, size_t max_bytes)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    const size_t line_bytes = (size_t)s_port.hor_res * BPP;
    int max_lines = LV_MIN(LVGL_PORT_BUF_LINES_MAX, s_port.ver_res);
    if (max_bytes)
    {
        max_lines = LV_MAX(1, LV_MIN(max_lines, (int)(max_bytes / line_bytes)));
    }
    const int min_lines = LV_MIN(LVGL_PORT_BUF_LINES_MIN, max_lines);

    for (int lines = max_lines; lines >= min_lines; lines -= 4)
    {
        const size_t size = line_bytes * lines;
        if (heap_caps_get_free_size(caps) < 2 * size + LVGL_PORT_INTERNAL_RESERVE)
        {
            continue;
        }
        s_port.buf1 = heap_caps_aligned_alloc(FB_ALIGN_BYTES, size, caps);
        s_port.buf2 = heap_caps_aligned_alloc(FB_ALIGN_BYTES, size, caps);
        if (s_port.buf1 && s_port.buf2)
        {
            *buf_size = size;
            *internal = true;
            return lines;
        }
        heap_caps_free(s_port.buf1);
        heap_caps_free(s_port.buf2);
        s_port.buf1 = s_port.buf2 = nullptr;
    }

    ESP_LOGW(TAG, "Internal RAM too small for draw buffers, using PSRAM (slow)");
    const size_t size = line_bytes * max_lines;
    s_port.buf1 = heap_caps_aligned_alloc(FB_ALIGN_BYTES, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_port.buf2 = heap_caps_aligned_alloc(FB_ALIGN_BYTES, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_port.buf1 && s_port.buf2)
    {
        *buf_size = size;
        *internal = false;
        return max_lines;
    }
    heap_caps_free(s_port.buf1);
    heap_caps_free(s_port.buf2);
    s_port.buf1 = s_port.buf2 = nullptr;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Touch
 * ------------------------------------------------------------------------- */

static void lvgl_touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    uint16_t x = 0;
    uint16_t y = 0;
    bool pressed = false;

    /* Latest sample from touch_task (no bus access here), native coordinates -> logical. */
    data->continue_reading = s_port.touch_read(&x, &y, &pressed);
    panel_to_logical(LV_MIN(x, s_port.panel_w - 1), LV_MIN(y, s_port.panel_h - 1), &data->point.x, &data->point.y);
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* ---------------------------------------------------------------------------
 * Log
 * ------------------------------------------------------------------------- */

#if LV_USE_LOG
/* Route LVGL's internal log (LV_LOG_xxx) through ESP_LOGx. */
static void lvgl_log_cb(lv_log_level_t level, const char *buf)
{
    static const char *LV_TAG = "lvgl";
    int len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
    {
        len--; // ESP_LOGx adds its own line ending
    }

    switch (level)
    {
    case LV_LOG_LEVEL_ERROR:
        ESP_LOGE(LV_TAG, "%.*s", len, buf);
        break;
    case LV_LOG_LEVEL_WARN:
        ESP_LOGW(LV_TAG, "%.*s", len, buf);
        break;
    case LV_LOG_LEVEL_TRACE:
        ESP_LOGV(LV_TAG, "%.*s", len, buf);
        break;
    default: // INFO, USER
        ESP_LOGI(LV_TAG, "%.*s", len, buf);
        break;
    }
}
#endif

/* ---------------------------------------------------------------------------
 * Task + lock
 * ------------------------------------------------------------------------- */

static void lvgl_port_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "LVGL task started on core %d", xPortGetCoreID());

    while (!s_task_stop)
    {
        uint32_t delay_ms = LVGL_PORT_TASK_MAX_DELAY_MS;

        if (lvgl_port_lock())
        {
            delay_ms = lv_timer_handler();
            lvgl_port_unlock();
        }

        /* Clamp (covers LV_NO_TIMER_READY) and always yield so others get the mutex and the
         * task WDT is fed. */
        if (delay_ms > LVGL_PORT_TASK_MAX_DELAY_MS)
        {
            delay_ms = LVGL_PORT_TASK_MAX_DELAY_MS;
        }
        else if (delay_ms < LVGL_PORT_TASK_MIN_DELAY_MS)
        {
            delay_ms = LVGL_PORT_TASK_MIN_DELAY_MS;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }

    ESP_LOGI(TAG, "LVGL task stopped");
    xSemaphoreGive(s_task_exit_sem);
    vTaskDelete(nullptr);
}

bool lvgl_port_lock(int timeout_ms)
{
    if (!lvgl_mux)
    {
        ESP_LOGE(TAG, "lvgl_port_lock() called while the port is not initialized");
        return false;
    }
    const TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(lvgl_mux, ticks) == pdTRUE;
}

void lvgl_port_unlock()
{
    if (lvgl_mux)
    {
        xSemaphoreGiveRecursive(lvgl_mux);
    }
}

bool lvgl_port_wait_shown(uint32_t timeout_ms)
{
    /* Same test as swap_wait(), read-only. */
    const int64_t t0 = esp_timer_get_time();
    while (s_port.swap_pending)
    {
        if (s_port.restarts != s_port.swap_seen &&
            (int32_t)(s_port.restart_us - s_port.swap_us) > LVGL_PORT_SWAP_MARGIN_US)
        {
            break;
        }
        if (esp_timer_get_time() - t0 >= (int64_t)timeout_ms * 1000)
        {
            return false;
        }
        vTaskDelay(1);
    }
    return true; // no swap pending: flushes went into the shown buffer
}

lv_display_t *lvgl_port_get_display()
{
    return s_port.disp;
}

lv_indev_t *lvgl_port_get_indev()
{
    return s_port.indev;
}

/* ---------------------------------------------------------------------------
 * Init / deinit
 * ------------------------------------------------------------------------- */

/* Release everything except the task (already stopped or never started). Safe on a partly
 * initialized port; used by init failure and deinit. */
static void port_release()
{
    /* No transfer may still read a draw buffer when it is freed. */
    if (s_port.done_sem && !wait_flush_done(LVGL_PORT_DEINIT_TIMEOUT_MS))
    {
        ESP_LOGW(TAG, "In-flight flush did not finish, continuing teardown");
    }

    /* Detach ISR callbacks before their state goes away. */
    detach_done_cbs();
    if (s_port.ppa)
    {
        ppa_unregister_client(s_port.ppa);
    }
    if (s_port.restart_sem)
    {
        vSemaphoreDelete(s_port.restart_sem);
    }

    /* Deletes displays, objects, input devices, timers and LVGL's allocations; the draw buffers
     * are not owned by LVGL. */
    if (s_port.lv_inited)
    {
        lv_deinit();
#if LV_USE_OS != LV_OS_NONE && !LV_ENABLE_GLOBAL_CUSTOM
        /* LVGL 9.6: lv_deinit() does not delete lv_general_mutex, leaking one per init cycle. */
        lv_mutex_delete(&LV_GLOBAL_DEFAULT()->lv_general_mutex);
#endif
    }

    heap_caps_free(s_port.buf1);
    heap_caps_free(s_port.buf2);

    if (s_port.done_sem)
    {
        vSemaphoreDelete(s_port.done_sem);
    }

    s_port = {};
#if LVGL_PORT_PROFILE
    s_prof = {};
#endif

    if (lvgl_mux)
    {
        SemaphoreHandle_t mux = lvgl_mux;
        lvgl_mux = nullptr; // later lvgl_port_lock() calls fail cleanly
        /* Release it fully before deleting (priority inheritance). */
        while (xSemaphoreGetMutexHolder(mux) == xTaskGetCurrentTaskHandle())
        {
            xSemaphoreGiveRecursive(mux);
        }
        vSemaphoreDelete(mux);
    }
    if (s_task_exit_sem)
    {
        vSemaphoreDelete(s_task_exit_sem);
        s_task_exit_sem = nullptr;
    }
    lvgl_task_handle = nullptr;
    s_task_stop = false;
}

static esp_err_t init_fail(esp_err_t err, const char *msg)
{
    ESP_LOGE(TAG, "%s: %s", msg, esp_err_to_name(err));
    port_release();
    return err;
}

esp_err_t lvgl_port_init(const lvgl_port_config_t *config)
{
    ESP_RETURN_ON_FALSE(config && config->panel, ESP_ERR_INVALID_ARG, TAG, "No panel given");
    ESP_RETURN_ON_FALSE(config->hor_res > 0 && config->ver_res > 0, ESP_ERR_INVALID_ARG, TAG,
                        "Resolution not set");
    ESP_RETURN_ON_FALSE(config->rotation == LVGL_PORT_ROTATION_0 || config->rotation == LVGL_PORT_ROTATION_90,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid rotation");
    ESP_RETURN_ON_FALSE(!lvgl_task_handle, ESP_ERR_INVALID_STATE, TAG, "Port already initialized");
    ppa_report_fault();
    /* Recursive: LVGL callbacks already run under the lock and may lock again. */
    lvgl_mux = xSemaphoreCreateRecursiveMutex();
    s_task_exit_sem = xSemaphoreCreateBinary();
    s_port.done_sem = xSemaphoreCreateBinary();
    if (!lvgl_mux || !s_task_exit_sem || !s_port.done_sem)
    {
        return init_fail(ESP_ERR_NO_MEM, "Semaphore create failed");
    }

    /* --- Panel properties --- */
    s_port.panel = config->panel;
    s_port.touch_read = config->touch_read;
    s_port.panel_w = config->hor_res;
    s_port.panel_h = config->ver_res;
    s_port.rotated = config->rotation == LVGL_PORT_ROTATION_90;
    s_port.hor_res = s_port.rotated ? config->ver_res : config->hor_res;
    s_port.ver_res = s_port.rotated ? config->hor_res : config->ver_res;

    /* --- LVGL core --- */
#if LV_USE_LOG
    lv_log_register_print_cb(lvgl_log_cb); // before lv_init() to capture its logs
#endif
    lv_init();
    s_port.lv_inited = true;
    lv_tick_set_cb(lvgl_tick_cb);
#if LVGL_PORT_PROFILE
    lv_draw_prof_install(); // per-draw-task-type timing
#endif

    s_port.disp = lv_display_create(s_port.hor_res, s_port.ver_res);
    if (!s_port.disp)
    {
        return init_fail(ESP_ERR_NO_MEM, "lv_display_create failed");
    }
    lv_display_set_color_format(s_port.disp, CF);
    lv_display_set_flush_cb(s_port.disp, lvgl_flush_cb);

    /* --- Draw buffers --- */
    size_t max_bytes = 0;
    if (s_port.rotated)
    {
        /* Rotated lines are longer: keep the byte budget of BUF_LINES_MAX native lines. */
        max_bytes = (size_t)LVGL_PORT_BUF_LINES_MAX * s_port.panel_w * BPP;
    }
    size_t buf_size = 0;
    bool buf_internal = false;
    const int buf_lines = alloc_draw_bufs(&buf_size, &buf_internal, max_bytes);
    if (buf_lines == 0)
    {
        return init_fail(ESP_ERR_NO_MEM, "Draw buffer allocation failed");
    }
    lv_display_set_buffers(s_port.disp, s_port.buf1, s_port.buf2, buf_size, LV_DISPLAY_RENDER_MODE_PARTIAL);

    /* --- Flush completion + PPA --- */
    /* DPI copy and PPA read the buffer after flush returns; their ISRs release it. */
    esp_err_t err = attach_dpi_done_cb();
    if (err != ESP_OK)
    {
        return init_fail(err, "Flush-done callback registration failed");
    }
    if (s_port.rotated)
    {
        err = ppa_init();
        if (err != ESP_OK)
        {
            return init_fail(err, "PPA init failed");
        }
        lv_display_add_event_cb(s_port.disp, lvgl_rounder_cb, LV_EVENT_INVALIDATE_AREA, nullptr);
    }
    lv_display_set_flush_wait_cb(s_port.disp, lvgl_flush_wait_cb);

#if LVGL_PORT_PROFILE
    lv_display_add_event_cb(s_port.disp, prof_event_cb, LV_EVENT_RENDER_START, nullptr);
    lv_display_add_event_cb(s_port.disp, prof_event_cb, LV_EVENT_RENDER_READY, nullptr);
#endif

    /* --- Touch --- */
    if (s_port.touch_read)
    {
        s_port.indev = lv_indev_create();
        if (!s_port.indev)
        {
            return init_fail(ESP_ERR_NO_MEM, "lv_indev_create failed");
        }
        lv_indev_set_type(s_port.indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(s_port.indev, lvgl_touch_read_cb);
        lv_indev_set_display(s_port.indev, s_port.disp);
    }

    /* --- LVGL task (last: from here on LVGL is only used under the mutex) --- */
    s_task_stop = false;
    BaseType_t ret = xTaskCreatePinnedToCore(lvgl_port_task, "lvgl", LVGL_PORT_TASK_STACK_SIZE, nullptr,
                                             LVGL_PORT_TASK_PRIORITY, &lvgl_task_handle, LVGL_PORT_TASK_CORE);
    if (ret != pdPASS)
    {
        lvgl_task_handle = nullptr;
        return init_fail(ESP_ERR_NO_MEM, "Task create failed");
    }

    ESP_LOGI(TAG, "LVGL v%d.%d.%d ready: %dx%d MIPI-DSI, RGB565, touch %s", LVGL_VERSION_MAJOR,
             LVGL_VERSION_MINOR, LVGL_VERSION_PATCH, s_port.hor_res, s_port.ver_res,
             s_port.touch_read ? "on" : "off");
    ESP_LOGI(TAG, "2x %u B draw buffers (%d lines, %s)", (unsigned)buf_size, buf_lines,
             buf_internal ? "internal" : "PSRAM");
    if (s_port.rotated)
    {
        ESP_LOGI(TAG, "Rotation 90 deg (PPA into the DPI frame buffer, %s), LVGL %dx%d on a %dx%d panel, %s",
                 s_port.ppa_angle == PPA_SRM_ROTATION_ANGLE_270 ? "ANGLE_270, ccw" : "ANGLE_90, cw",
                 s_port.hor_res, s_port.ver_res, s_port.panel_w, s_port.panel_h,
                 ppa_double() ? "double buffered (swap on vsync)" : "single buffer (may tear)");
    }
    ESP_LOGI(TAG, "Internal RAM free after LVGL init: %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

esp_err_t lvgl_port_deinit()
{
    if (!lvgl_task_handle)
    {
        ESP_LOGW(TAG, "Port not initialized");
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(xTaskGetCurrentTaskHandle() != lvgl_task_handle, ESP_ERR_INVALID_STATE, TAG,
                        "lvgl_port_deinit() must not be called from the LVGL task / an LVGL callback");
    ESP_RETURN_ON_FALSE(xSemaphoreGetMutexHolder(lvgl_mux) != xTaskGetCurrentTaskHandle(), ESP_ERR_INVALID_STATE,
                        TAG, "lvgl_port_deinit() must not be called while holding lvgl_port_lock()");

    /* 1. Stop the LVGL task after its current lv_timer_handler() cycle. */
    ESP_LOGI(TAG, "Stopping LVGL port");
    s_task_stop = true;
    if (xSemaphoreTake(s_task_exit_sem, pdMS_TO_TICKS(LVGL_PORT_DEINIT_TIMEOUT_MS)) != pdTRUE)
    {
        ESP_LOGE(TAG, "LVGL task did not stop within %d ms, port left running", LVGL_PORT_DEINIT_TIMEOUT_MS);
        s_task_stop = false;
        return ESP_ERR_TIMEOUT;
    }

    /* 2. Wait for other tasks to leave LVGL, tear down under the lock (port_release() deletes it). */
    if (!lvgl_port_lock(LVGL_PORT_DEINIT_TIMEOUT_MS))
    {
        ESP_LOGW(TAG, "Could not take the LVGL lock, tearing down anyway");
    }
    port_release();

    ESP_LOGI(TAG, "LVGL port stopped, internal RAM free: %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}
