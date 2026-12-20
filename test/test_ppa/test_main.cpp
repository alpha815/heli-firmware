/**
 * test_main.cpp (test_ppa)
 * Device stress test for the PPA scale-rotate-mirror engine with the geometries lv_port.cpp uses:
 * every LVGL chunk size rotated into the 800x1280 RGB565 frame buffer, plus unrotated copies.
 * Each operation has a completion timeout, so a missing interrupt is reported, not a hang.
 * Run: pio test -e esp32-p4-evboard -f test_ppa (replaces the app; reflash it afterwards).
 **/

#include <Arduino.h>
#include <driver/ppa.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/semphr.h>
#include <unity.h>

static const int PW = 800, PH = 1280; // panel (native, portrait)
static const int LW = 1280, LH = 800; // LVGL (rotated 90)
static const int CHUNK_LINES = 50;    // lv_port: 80 native lines' bytes = 50 rotated lines
static const int TIMEOUT_MS = 500;

static ppa_client_handle_t s_ppa;
static SemaphoreHandle_t s_done;
static uint8_t *s_in;       // a draw buffer (internal DMA RAM, as lv_port allocates it)
static uint8_t *s_fb[2];    // two frame buffers (PSRAM)
static size_t s_fb_size;
static bool s_wedged;       // an operation never finished: the client is unusable now
static uint32_t s_ops, s_fails;

static bool IRAM_ATTR done_cb(ppa_client_handle_t c, ppa_event_data_t *e, void *user)
{
  (void)c;
  (void)e;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR((SemaphoreHandle_t)user, &woken);
  return woken == pdTRUE;
}

/* Run one operation; false if it never finished (the test stops then). */
static bool run(ppa_srm_oper_config_t *op, const char *what, int a, int b, int c, int d)
{
  op->mode = PPA_TRANS_MODE_NON_BLOCKING;
  op->user_data = s_done;
  op->scale_x = 1.0f;
  op->scale_y = 1.0f;
  xSemaphoreTake(s_done, 0);
  const int64_t t0 = esp_timer_get_time();
  esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa, op);
  s_ops++;
  if (err != ESP_OK)
  {
    s_fails++;
    printf("FAIL %s (%d,%d %dx%d): %s\n", what, a, b, c, d, esp_err_to_name(err));
    return true;
  }
  if (xSemaphoreTake(s_done, pdMS_TO_TICKS(TIMEOUT_MS)) != pdTRUE)
  {
    s_wedged = true;
    printf("HANG %s in %dx%d block %dx%d at out (%d,%d) angle %d: no completion in %d ms (op %lu)\n",
           what, (int)op->in.pic_w, (int)op->in.pic_h, (int)op->in.block_w, (int)op->in.block_h,
           (int)op->out.block_offset_x, (int)op->out.block_offset_y, (int)op->rotation_angle * 90, TIMEOUT_MS,
           (unsigned long)s_ops);
    return false;
  }
  const int64_t us = esp_timer_get_time() - t0;
  if (us > 50000)
  {
    printf("SLOW %s (%d,%d %dx%d): %lld us\n", what, a, b, c, d, us);
  }
  return true;
}

static void setup_ppa(void)
{
  s_done = xSemaphoreCreateBinary();
  const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
  s_in = (uint8_t *)heap_caps_aligned_calloc(64, 1, (size_t)LW * CHUNK_LINES * 2, caps);
  s_fb_size = (size_t)PW * PH * 2;
  for (int i = 0; i < 2; i++)
  {
    s_fb[i] = (uint8_t *)heap_caps_aligned_calloc(64, 1, s_fb_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  TEST_ASSERT_NOT_NULL(s_done);
  TEST_ASSERT_NOT_NULL(s_in);
  TEST_ASSERT_NOT_NULL(s_fb[0]);
  TEST_ASSERT_NOT_NULL(s_fb[1]);
  for (size_t i = 0; i < (size_t)LW * CHUNK_LINES * 2; i++)
  {
    s_in[i] = (uint8_t)(i * 31 + 7);
  }
  ppa_client_config_t cfg = {};
  cfg.oper_type = PPA_OPERATION_SRM;
  cfg.max_pending_trans_num = 1; // as lv_port
  TEST_ASSERT_EQUAL(ESP_OK, ppa_register_client(&cfg, &s_ppa));
  ppa_event_callbacks_t cbs = {};
  cbs.on_trans_done = done_cb;
  TEST_ASSERT_EQUAL(ESP_OK, ppa_client_register_event_callbacks(s_ppa, &cbs));
}

/* An LVGL chunk w x h at logical (x, y), rotated into the frame buffer as flush_ppa() does. */
static bool rotate_chunk(ppa_srm_rotation_angle_t angle, int x, int y, int w, int h)
{
  ppa_srm_oper_config_t op = {};
  op.in.buffer = s_in;
  op.in.pic_w = w;
  op.in.pic_h = h;
  op.in.block_w = w;
  op.in.block_h = h;
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = s_fb[0];
  op.out.buffer_size = s_fb_size;
  op.out.pic_w = PW;
  op.out.pic_h = PH;
  op.out.block_offset_x = PW - 1 - (y + h - 1); // logical_to_panel_area(), rotation 90
  op.out.block_offset_y = x;
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = angle;
  return run(&op, "rotate", x, y, w, h);
}

/* A panel rect copied between the frame buffers unrotated, as ppa_copy() does. */
static bool copy_rect(int x, int y, int w, int h)
{
  ppa_srm_oper_config_t op = {};
  op.in.buffer = s_fb[1];
  op.in.pic_w = PW;
  op.in.pic_h = PH;
  op.in.block_w = w;
  op.in.block_h = h;
  op.in.block_offset_x = x;
  op.in.block_offset_y = y;
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = s_fb[0];
  op.out.buffer_size = s_fb_size;
  op.out.pic_w = PW;
  op.out.pic_h = PH;
  op.out.block_offset_x = x;
  op.out.block_offset_y = y;
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
  return run(&op, "copy", x, y, w, h);
}

static void sweep_rotate(ppa_srm_rotation_angle_t angle)
{
  TEST_ASSERT_FALSE_MESSAGE(s_wedged, "PPA wedged by an earlier test");
  const uint32_t ops0 = s_ops, fails0 = s_fails;
  const int64_t t0 = esp_timer_get_time();
  uint32_t seed = 12345u + angle;
  for (int h = 1; h <= CHUNK_LINES; h++)
  {
    for (int w = 1; w <= LW; w++)
    {
      seed = seed * 1103515245u + 12345u;
      const int x = (int)((seed >> 8) % (uint32_t)(LW - w + 1));
      seed = seed * 1103515245u + 12345u;
      const int y = (int)((seed >> 8) % (uint32_t)(LH - h + 1));
      if (!rotate_chunk(angle, x, y, w, h))
      {
        TEST_FAIL_MESSAGE("PPA rotate never finished (see HANG line)");
      }
    }
    if (h % 10 == 0)
    {
      printf("  angle %d: h 1..%d done, %lu ops, %lld ms\n", (int)angle * 90, h, (unsigned long)(s_ops - ops0),
             (esp_timer_get_time() - t0) / 1000);
    }
  }
  printf("angle %d: %lu ops, %lu failed, %lld ms\n", (int)angle * 90, (unsigned long)(s_ops - ops0),
         (unsigned long)(s_fails - fails0), (esp_timer_get_time() - t0) / 1000);
  TEST_ASSERT_EQUAL_UINT32(fails0, s_fails);
}

static void test_rotate_90(void) { sweep_rotate(PPA_SRM_ROTATION_ANGLE_90); }
static void test_rotate_270(void) { sweep_rotate(PPA_SRM_ROTATION_ANGLE_270); }

static void test_copy(void)
{
  TEST_ASSERT_FALSE_MESSAGE(s_wedged, "PPA wedged by an earlier test");
  static const int HS[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 50, 63, 64, 65, 100, 333, 800, 1280};
  const uint32_t ops0 = s_ops, fails0 = s_fails;
  const int64_t t0 = esp_timer_get_time();
  uint32_t seed = 777u;
  for (int hi = 0; hi < (int)(sizeof(HS) / sizeof(HS[0])); hi++)
  {
    const int h = HS[hi];
    for (int w = 1; w <= PW; w++)
    {
      seed = seed * 1103515245u + 12345u;
      const int x = (int)((seed >> 8) % (uint32_t)(PW - w + 1));
      seed = seed * 1103515245u + 12345u;
      const int y = (int)((seed >> 8) % (uint32_t)(PH - h + 1));
      if (!copy_rect(x, y, w, h))
      {
        TEST_FAIL_MESSAGE("PPA copy never finished (see HANG line)");
      }
    }
  }
  printf("copy: %lu ops, %lu failed, %lld ms\n", (unsigned long)(s_ops - ops0), (unsigned long)(s_fails - fails0),
         (esp_timer_get_time() - t0) / 1000);
  TEST_ASSERT_EQUAL_UINT32(fails0, s_fails);
}

void setup()
{
  delay(2000); // let the test runner open the port
  UNITY_BEGIN();
  RUN_TEST(setup_ppa);
  RUN_TEST(test_rotate_90);
  RUN_TEST(test_rotate_270);
  RUN_TEST(test_copy);
  UNITY_END();
}

void loop() { delay(1000); }
