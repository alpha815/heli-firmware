/**
 * lv_draw_prof.c
 * LVGL render-time profiler per draw-task type (LVGL_PORT_PROFILE builds only).
 **/
#if defined(LVGL_PORT_PROFILE) && LVGL_PORT_PROFILE   /* set in platformio.ini (lv_port.h is C++ only) */

#include "lv_draw_prof.h"
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_draw_unit_t.dispatch_cb, the draw unit list */
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include <string.h>

#define DRAW_UNIT_ID_SW 1   /* lv_draw_sw.c (private there) */

typedef enum {
    K_FILL,      /* fill, square corners, one colour */
    K_FILL_R,    /* fill with rounded corners */
    K_GRAD,      /* fill with a gradient */
    K_BORDER,
    K_SHADOW,
    K_LABEL,     /* labels and letters */
    K_IMG565,    /* image, RGB565, no transform / recolour: straight copy */
    K_IMG,       /* image, other format, no transform / recolour: alpha blend */
    K_IMG_RC,    /* image with recolour */
    K_IMG_TF,    /* image with rotation / scale / skew */
    K_LAYER,     /* layer blend (style_opa, transforms, blend modes) */
    K_LINE,
    K_ARC,
    K_TRI,
    K_MASK,      /* mask rectangle / bitmap */
    K_OTHER,
    K_COUNT
} kind_t;

static const char *const NAME[K_COUNT] = {
    "fill", "fill_r", "grad", "border", "shadow", "label", "img565", "img", "img_rc", "img_tf",
    "layer", "line", "arc", "tri", "mask", "other",
};

typedef struct {
    uint64_t cyc[K_COUNT];
    uint32_t n[K_COUNT];
} bucket_t;

typedef struct {
    bucket_t b;
    uint32_t frames;
    int64_t frame_us;    /* sum of frame render times */
} acc_t;

static int32_t (*s_orig)(lv_draw_unit_t *, lv_layer_t *);
static bucket_t s_cur;               /* frame being rendered */
static acc_t s_full, s_part;         /* current period: full-screen / partial frames */

static kind_t classify(const lv_draw_task_t *t)
{
    const void *d = lv_draw_task_get_draw_dsc(t);
    switch (lv_draw_task_get_type(t)) {
    case LV_DRAW_TASK_TYPE_FILL: {
        const lv_draw_fill_dsc_t *f = d;
        if (f->grad.dir != LV_GRAD_DIR_NONE) return K_GRAD;
        return f->radius ? K_FILL_R : K_FILL;
    }
    case LV_DRAW_TASK_TYPE_BORDER: return K_BORDER;
    case LV_DRAW_TASK_TYPE_BOX_SHADOW: return K_SHADOW;
    case LV_DRAW_TASK_TYPE_LETTER:
    case LV_DRAW_TASK_TYPE_LABEL: return K_LABEL;
    case LV_DRAW_TASK_TYPE_IMAGE: {
        const lv_draw_image_dsc_t *im = d;
        if (im->rotation || im->scale_x != LV_SCALE_NONE || im->scale_y != LV_SCALE_NONE || im->skew_x || im->skew_y)
            return K_IMG_TF;
        if (im->recolor_opa > LV_OPA_MIN) return K_IMG_RC;
        return im->header.cf == LV_COLOR_FORMAT_RGB565 ? K_IMG565 : K_IMG;
    }
    case LV_DRAW_TASK_TYPE_LAYER: return K_LAYER;
    case LV_DRAW_TASK_TYPE_LINE: return K_LINE;
    case LV_DRAW_TASK_TYPE_ARC: return K_ARC;
    case LV_DRAW_TASK_TYPE_TRIANGLE: return K_TRI;
    case LV_DRAW_TASK_TYPE_MASK_RECTANGLE:
    case LV_DRAW_TASK_TYPE_MASK_BITMAP: return K_MASK;
    default: return K_OTHER;
    }
}

/* With LV_USE_OS 0 the SW dispatch runs lv_draw_get_available_task(layer, NULL, SW) synchronously:
 * classify that task, then time the call. */
static int32_t prof_dispatch(lv_draw_unit_t *u, lv_layer_t *layer)
{
    lv_draw_task_t *t = lv_draw_get_available_task(layer, NULL, DRAW_UNIT_ID_SW);
    if (!t) return s_orig(u, layer);
    const kind_t k = classify(t);
    const esp_cpu_cycle_count_t c0 = esp_cpu_get_cycle_count();
    const int32_t r = s_orig(u, layer);
    s_cur.cyc[k] += (uint32_t)(esp_cpu_get_cycle_count() - c0);
    s_cur.n[k]++;
    return r;
}

void lv_draw_prof_install(void)
{
    for (lv_draw_unit_t *u = LV_GLOBAL_DEFAULT()->draw_info.unit_head; u; u = u->next) {
        if (!u->name || strncmp(u->name, "SW", 2) != 0) continue;
        if (u->dispatch_cb == prof_dispatch) return;
        s_orig = u->dispatch_cb;
        u->dispatch_cb = prof_dispatch;
        return;
    }
    ESP_LOGW("lv_draw_prof", "no SW draw unit: draw profiling off");
}

void lv_draw_prof_frame_begin(void)
{
    memset(&s_cur, 0, sizeof(s_cur));   /* drop work done between frames */
}

void lv_draw_prof_frame_end(bool full, int64_t frame_us)
{
    acc_t *a = full ? &s_full : &s_part;
    for (int k = 0; k < K_COUNT; k++) {
        a->b.cyc[k] += s_cur.cyc[k];
        a->b.n[k] += s_cur.n[k];
    }
    a->frames++;
    a->frame_us += frame_us;
    memset(&s_cur, 0, sizeof(s_cur));
}

/* Log "kind ms/count" for each kind used; per frame when div > 1 */
static void log_acc(const char *tag, const char *what, const acc_t *a, uint32_t div)
{
    if (!a->frames) return;
    const uint32_t tpu = esp_rom_get_cpu_ticks_per_us();
    char line[384];
    int o = 0;
    uint64_t task_cyc = 0;
    uint32_t tasks = 0;
    for (int k = 0; k < K_COUNT; k++) { task_cyc += a->b.cyc[k]; tasks += a->b.n[k]; }
    const uint32_t task_us = (uint32_t)(task_cyc / tpu / div);
    const int64_t frame_us = a->frame_us / div;
    const int64_t walk_us = frame_us > task_us ? frame_us - task_us : 0;
    for (int k = 0; k < K_COUNT && o < (int)sizeof(line) - 32; k++) {
        if (!a->b.n[k]) continue;
        const uint32_t us = (uint32_t)(a->b.cyc[k] / tpu / div);
        o += snprintf(line + o, sizeof(line) - o, " %s %lu.%lu/%lu", NAME[k], (unsigned long)(us / 1000),
                      (unsigned long)(us % 1000 / 100), (unsigned long)((a->b.n[k] + div / 2) / div));
    }
    ESP_LOGI(tag, "draw %s: %lu fr, frame %lld ms = tasks %lu ms (%lu) + walk %lld ms |%s", what,
             (unsigned long)a->frames, frame_us / 1000, (unsigned long)(task_us / 1000),
             (unsigned long)((tasks + div / 2) / div), walk_us / 1000, line);
}

void lv_draw_prof_log(const char *tag)
{
    log_acc(tag, "full/frame", &s_full, s_full.frames ? s_full.frames : 1);
    log_acc(tag, "partial (sum)", &s_part, 1);
    memset(&s_full, 0, sizeof(s_full));
    memset(&s_part, 0, sizeof(s_part));
}

#endif /* LVGL_PORT_PROFILE */
