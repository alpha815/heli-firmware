/**
 * touch_task.cpp
 * Touch reader task: INT-driven reads with poll fallback, sample queue for the LVGL indev callback.
 * INT edge is chosen from the line's idle level; while pressed it also polls so a missed edge
 * cannot leave a finger stuck down.
 **/
#include "touch_task.h"

#include <esp_log.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

/* ---------------------------------------------------------------------------------------------
 * Tunables
 * ------------------------------------------------------------------------------------------- */
#ifndef TOUCH_TASK_CORE
#define TOUCH_TASK_CORE            0    // LVGL renders on core 1
#endif
#ifndef TOUCH_TASK_PRIORITY
#define TOUCH_TASK_PRIORITY        4    // above LVGL (2): reads are short
#endif
#define TOUCH_TASK_STACK           6144 // GSL filter keeps a few frames on the stack
#define TOUCH_TASK_PRESSED_POLL_MS 20   // finger down: read at least this often (missed release)
#define TOUCH_TASK_IDLE_POLL_MS    250  // idle with INT: check that INT works
#define TOUCH_TASK_POLL_MS         10   // polling mode (no INT, or INT not working)
#define TOUCH_TASK_MISS_LIMIT      3    // consecutive touches seen without INT before polling
#define TOUCH_TASK_ERR_RELEASE     5    // consecutive failed reads while down = release
#define TOUCH_TASK_QUEUE           8

static const char *TAG = "touch";

typedef struct {
    uint16_t x, y;
    bool pressed;
    bool edge; // press or release (never merged into)
} sample_t;

static struct {
    esp_lcd_touch_handle_t tp;
    gpio_num_t int_gpio;
    TaskHandle_t task;
    SemaphoreHandle_t exit_sem;
    volatile bool stop;
    volatile bool irq_mode; // woken by INT (else polling)

    sample_t q[TOUCH_TASK_QUEUE];
    uint8_t head, count;
    sample_t last; // newest sample published
    sample_t out;  // last sample returned to the reader
} S;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED; // guards q / head / count / last / out

/* ---------------------------------------------------------------------------------------------
 * Samples
 * ------------------------------------------------------------------------------------------- */

static void publish(uint16_t x, uint16_t y, bool pressed)
{
    portENTER_CRITICAL(&s_lock);
    if (pressed == S.last.pressed && (!pressed || (x == S.last.x && y == S.last.y))) {
        portEXIT_CRITICAL(&s_lock);
        return; // nothing new
    }
    sample_t s = {x, y, pressed, pressed != S.last.pressed};
    if (!pressed) { // a release keeps the last position
        s.x = S.last.x;
        s.y = S.last.y;
    }
    S.last = s;
    sample_t *tail = S.count ? &S.q[(S.head + S.count - 1) % TOUCH_TASK_QUEUE] : nullptr;
    if (tail && !s.edge && !tail->edge) {
        *tail = s; // merge consecutive moves: keep the newest position
    } else if (S.count == TOUCH_TASK_QUEUE) {
        *tail = s; // queue full: keep the newest
    } else {
        S.q[(S.head + S.count) % TOUCH_TASK_QUEUE] = s;
        S.count++;
    }
    portEXIT_CRITICAL(&s_lock);
}

bool touch_task_read(uint16_t *x, uint16_t *y, bool *pressed)
{
    portENTER_CRITICAL(&s_lock);
    if (S.count) {
        S.out = S.q[S.head];
        S.head = (S.head + 1) % TOUCH_TASK_QUEUE;
        S.count--;
    }
    const bool more = S.count > 0;
    *x = S.out.x;
    *y = S.out.y;
    *pressed = S.out.pressed;
    portEXIT_CRITICAL(&s_lock);
    return more;
}

/* ---------------------------------------------------------------------------------------------
 * Task
 * ------------------------------------------------------------------------------------------- */

static void IRAM_ATTR int_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (S.task) {
        vTaskNotifyGiveFromISR(S.task, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static void to_polling(const char *why)
{
    S.irq_mode = false;
    if (S.int_gpio != GPIO_NUM_NC) {
        gpio_intr_disable(S.int_gpio);
    }
    ESP_LOGW(TAG, "INT on GPIO %d %s: polling every %d ms instead", S.int_gpio, why, TOUCH_TASK_POLL_MS);
}

static void touch_task(void *arg)
{
    (void)arg;
    bool down = false;
    uint16_t x = 0, y = 0;
    uint8_t misses = 0, errs = 0;

    while (!S.stop) {
        const uint32_t wait = down ? TOUCH_TASK_PRESSED_POLL_MS
                                   : (S.irq_mode ? TOUCH_TASK_IDLE_POLL_MS : TOUCH_TASK_POLL_MS);
        const bool by_irq = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait)) > 0;
        if (S.stop) {
            break;
        }

        uint8_t n = 0;
        const esp_err_t err = esp_lcd_touch_read_data(S.tp);
        const bool now_down = err == ESP_OK && esp_lcd_touch_get_coordinates(S.tp, &x, &y, nullptr, &n, 1) && n > 0;

        if (err != ESP_OK) {
            if (down && ++errs >= TOUCH_TASK_ERR_RELEASE) { // don't leave a finger down on a dead bus
                down = false;
                publish(0, 0, false);
            }
            continue;
        }
        errs = 0;

        if (S.irq_mode) {
            if (by_irq) {
                misses = 0;
            } else if (now_down && !down && ++misses >= TOUCH_TASK_MISS_LIMIT) {
                to_polling("missed touches");
            }
        }
        down = now_down;
        publish(x, y, down);
    }

    xSemaphoreGive(S.exit_sem);
    vTaskDelete(nullptr);
}

/* ---------------------------------------------------------------------------------------------
 * Start / stop
 * ------------------------------------------------------------------------------------------- */

static esp_err_t int_init(gpio_num_t pin)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = BIT64(pin);
    cfg.mode = GPIO_MODE_INPUT;
    cfg.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    esp_rom_delay_us(50);
    const int idle = gpio_get_level(pin); // idle level; the controller pulses away from it
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { // already installed is fine
        return err;
    }
    err = gpio_set_intr_type(pin, idle ? GPIO_INTR_NEGEDGE : GPIO_INTR_POSEDGE);
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(pin, int_isr, nullptr);
    }
    if (err == ESP_OK) {
        err = gpio_intr_enable(pin);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "INT on GPIO %d: idle %s, %s edge", pin, idle ? "high" : "low", idle ? "falling" : "rising");
    }
    return err;
}

esp_err_t touch_task_start(esp_lcd_touch_handle_t tp, gpio_num_t int_gpio)
{
    if (!tp) {
        return ESP_ERR_INVALID_ARG;
    }
    if (S.task) {
        return ESP_ERR_INVALID_STATE;
    }
    S.tp = tp;
    S.stop = false;
    portENTER_CRITICAL(&s_lock); // the reader may already be running (touch started late)
    S.head = S.count = 0;
    S.last = S.out = {};
    portEXIT_CRITICAL(&s_lock);
    S.int_gpio = int_gpio;
    S.irq_mode = false;
    S.exit_sem = xSemaphoreCreateBinary();
    if (!S.exit_sem) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t gpio_err = ESP_OK;
    if (int_gpio != GPIO_NUM_NC) {
        gpio_err = int_init(int_gpio);
        S.irq_mode = gpio_err == ESP_OK;
    }

    // An edge before the task handle is set is simply not counted.
    if (xTaskCreatePinnedToCore(touch_task, "touch", TOUCH_TASK_STACK, nullptr, TOUCH_TASK_PRIORITY, &S.task,
                                TOUCH_TASK_CORE) != pdPASS) {
        S.task = nullptr;
        touch_task_stop(); // releases the pin and the semaphore
        return ESP_ERR_NO_MEM;
    }
    if (int_gpio == GPIO_NUM_NC) {
        ESP_LOGI(TAG, "no INT pin: polling every %d ms", TOUCH_TASK_POLL_MS);
    } else if (gpio_err != ESP_OK) {
        to_polling(esp_err_to_name(gpio_err));
    }
    return ESP_OK; // INT setup failure only means polling
}

void touch_task_stop(void)
{
    if (S.task) {
        S.stop = true;
        xTaskNotifyGive(S.task);
        xSemaphoreTake(S.exit_sem, portMAX_DELAY);
        S.task = nullptr;
    }
    if (S.int_gpio != GPIO_NUM_NC) {
        gpio_isr_handler_remove(S.int_gpio);
        gpio_reset_pin(S.int_gpio);
        S.int_gpio = GPIO_NUM_NC;
    }
    S.irq_mode = false;
    if (S.exit_sem) {
        vSemaphoreDelete(S.exit_sem);
        S.exit_sem = nullptr;
    }
}
