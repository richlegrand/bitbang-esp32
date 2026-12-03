/*
 * See io_capture.h.
 *
 * The register setup for the capture follows Espressif's esp32-camera
 * (target/esp32/ll_cam.c, target/esp32s3/ll_cam.c; Apache-2.0), with the
 * syncs held active from the GPIO matrix's constant inputs so a capture
 * runs without stopping. The S3's camera side starts a frame on a VSYNC
 * edge, so its VSYNC is pulsed once after each start (found by trying: held
 * either way and in either sync mode, it captured nothing until pulsed).
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/mcpwm_prelude.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_private/periph_ctrl.h"
#include "soc/gpio_pins.h"
#include "soc/gpio_sig_map.h"

#if CONFIG_IDF_TARGET_ESP32
#include "soc/i2s_struct.h"
#include "soc/lldesc.h"
#elif CONFIG_IDF_TARGET_ESP32S3
#include "soc/lcd_cam_struct.h"
#include "hal/dma_types.h"
#include "esp_private/gdma.h"
#else
#error "io_capture: the ESP32 or the ESP32-S3"
#endif

#include "io_capture.h"

static const char *TAG = "io_capture";

/* The ring is cut into buffers of N samples, each a DMA descriptor's, and
 * an interrupt comes at the end of each: N about BUF_US of samples, so the
 * newest reach the page within that, and a power of two. At most NDESC_MAX
 * of them (12 bytes a descriptor, 6 KB), so at a slow period the ring is
 * only part of what there is: 512 buffers of 8 at 1 ms, 4096 samples. At
 * most BUF_BYTES_MAX a buffer (a descriptor holds 4095). */
#define NDESC_MAX      512
#define BUF_US         2500
#define BUF_MIN        8
#define BUF_BYTES_MAX  2048
#define RING_MIN       4096            /* samples: two screens, with room */

#define CLOCK_HZ 10000000              /* the MCPWM timer's: a period in 0.1 us */

static io_capture_filled_t s_filled;
static int s_clock = -1;
static uint8_t *s_ring;
static size_t s_ring_bytes;
static volatile bool s_running;
static uint32_t s_n;                    /* samples a buffer */
static uint32_t s_ndesc;                /* buffers in the ring */
static int64_t s_buf_us;                /* a buffer's time */
static uint32_t s_period_us;            /* the clock's period while running */
static int s_last;                      /* the buffer last filled */
static int64_t s_last_at;
static volatile uint32_t s_bufs, s_laps;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static mcpwm_timer_handle_t s_timer;
static mcpwm_cmpr_handle_t s_cmp;
static mcpwm_gen_handle_t s_gen;

/* Buffer idx is full: every buffer since the last one counted, in order. An
 * interrupt held off can find several. Held off longer than the ring
 * lasts, the count of them is lost with it. */
static void IRAM_ATTR filled(int idx)
{
    portENTER_CRITICAL_ISR(&s_mux);
    if (!s_running || idx < 0 || idx >= (int) s_ndesc) {
        portEXIT_CRITICAL_ISR(&s_mux);
        return;
    }
    int64_t now = esp_timer_get_time();
    uint32_t adv = (uint32_t) ((idx - s_last + (int) s_ndesc) % (int) s_ndesc);
    bool lapped = now - s_last_at > (int64_t) (s_ndesc - 1) * s_buf_us;
    if (adv == 0) {
        if (!lapped) {
            portEXIT_CRITICAL_ISR(&s_mux);
            return;                     /* this one was counted already */
        }
        adv = s_ndesc;
    }
    s_last = idx;
    s_last_at = now;
    s_bufs += adv;
    if (lapped) {
        s_laps++;
    }
    uint32_t samples = adv * s_n, next = ((uint32_t) idx + 1) % s_ndesc * s_n;
    portEXIT_CRITICAL_ISR(&s_mux);
    s_filled(samples, next, now, lapped);
}

/* -- the ESP32: I2S0 in camera mode -- */
#if CONFIG_IDF_TARGET_ESP32
static lldesc_t *s_desc;

static void IRAM_ATTR i2s_isr(void *arg)
{
    typeof(I2S0.int_st) st = I2S0.int_st;
    I2S0.int_clr.val = st.val;
    if (st.in_suc_eof) {
        filled((lldesc_t *) I2S0.in_eof_des_addr - s_desc);
    }
}

static esp_err_t hw_init(void)
{
    s_desc = heap_caps_calloc(NDESC_MAX, sizeof(lldesc_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_desc == NULL) {
        return ESP_ERR_NO_MEM;
    }
    periph_module_enable(PERIPH_I2S0_MODULE);
    I2S0.conf.rx_slave_mod = 1;
    I2S0.conf.rx_right_first = 0;
    I2S0.conf.rx_msb_right = 0;
    I2S0.conf.rx_msb_shift = 0;
    I2S0.conf.rx_mono = 0;
    I2S0.conf.rx_short_sync = 0;
    I2S0.conf2.lcd_en = 1;
    I2S0.conf2.camera_en = 1;
    I2S0.clkm_conf.clkm_div_a = 0;
    I2S0.clkm_conf.clkm_div_b = 0;
    I2S0.clkm_conf.clkm_div_num = 2;
    I2S0.fifo_conf.dscr_en = 1;
    I2S0.fifo_conf.rx_fifo_mod = 1;          /* two samples a word */
    I2S0.fifo_conf.rx_fifo_mod_force_en = 1;
    I2S0.conf_chan.rx_chan_mod = 1;
    I2S0.sample_rate_conf.rx_bits_mod = 0;
    I2S0.timing.val = 0;
    I2S0.timing.rx_dsync_sw = 1;
    esp_rom_gpio_connect_in_signal(s_clock, I2S0I_WS_IN_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, I2S0I_V_SYNC_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, I2S0I_H_SYNC_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, I2S0I_H_ENABLE_IDX, false);
    return esp_intr_alloc(ETS_I2S0_INTR_SOURCE, ESP_INTR_FLAG_IRAM, i2s_isr, NULL, NULL);
}

static void hw_data(int line, int gpio)
{
    esp_rom_gpio_connect_in_signal(gpio < 0 ? GPIO_MATRIX_CONST_ZERO_INPUT : gpio,
                                   I2S0I_DATA_IN0_IDX + line, false);
}

static void hw_start(uint32_t period_us)
{
    (void) period_us;
    uint32_t bytes = s_n * IO_CAPTURE_BYTES_PER_SAMPLE;
    for (uint32_t i = 0; i < s_ndesc; i++) {
        s_desc[i] = (lldesc_t) {
            .size = bytes, .length = bytes, .owner = 1, .eof = 0,
            .buf = s_ring + i * bytes, .qe.stqe_next = &s_desc[(i + 1) % s_ndesc],
        };
    }
    I2S0.conf.rx_start = 0;
    I2S0.conf.rx_reset = 1;  I2S0.conf.rx_reset = 0;
    I2S0.conf.rx_fifo_reset = 1;  I2S0.conf.rx_fifo_reset = 0;
    I2S0.lc_conf.in_rst = 1;  I2S0.lc_conf.in_rst = 0;
    I2S0.lc_conf.ahbm_fifo_rst = 1;  I2S0.lc_conf.ahbm_fifo_rst = 0;
    I2S0.lc_conf.ahbm_rst = 1;  I2S0.lc_conf.ahbm_rst = 0;
    I2S0.rx_eof_num = bytes / 4;
    I2S0.in_link.addr = ((uint32_t) &s_desc[0]) & 0xfffff;
    I2S0.int_clr.val = ~0u;
    I2S0.int_ena.in_suc_eof = 1;
    I2S0.in_link.start = 1;
    I2S0.conf.rx_start = 1;
}

static void hw_stop(void)
{
    I2S0.conf.rx_start = 0;
    I2S0.int_ena.in_suc_eof = 0;
    I2S0.int_clr.val = ~0u;
    I2S0.in_link.stop = 1;
}

/* -- the S3: LCD_CAM's camera side -- */
#else
static dma_descriptor_t *s_desc;
static gdma_channel_handle_t s_dma;

static bool IRAM_ATTR on_eof(gdma_channel_handle_t ch, gdma_event_data_t *e, void *arg)
{
    filled((dma_descriptor_t *) e->rx_eof_desc_addr - s_desc);
    return false;
}

static esp_err_t hw_init(void)
{
    s_desc = heap_caps_calloc(NDESC_MAX, sizeof(dma_descriptor_t),
                              MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_desc == NULL) {
        return ESP_ERR_NO_MEM;
    }
    periph_module_enable(PERIPH_LCD_CAM_MODULE);
    LCD_CAM.cam_ctrl.val = 0;
    LCD_CAM.cam_ctrl.cam_clkm_div_num = 8;   /* the module's own clock: 20 MHz */
    LCD_CAM.cam_ctrl.cam_clk_sel = 3;        /* from the 160 MHz PLL */
    LCD_CAM.cam_ctrl.cam_vsync_filter_thres = 4;
    LCD_CAM.cam_ctrl.cam_vs_eof_en = 0;      /* EOF by byte count, not VSYNC */
    LCD_CAM.cam_ctrl1.val = 0;
    LCD_CAM.cam_ctrl1.cam_vsync_filter_en = 1;
    LCD_CAM.cam_ctrl1.cam_2byte_en = 0;
    LCD_CAM.cam_ctrl1.cam_vh_de_mode_en = 0;
    LCD_CAM.cam_rgb_yuv.val = 0;
    esp_rom_gpio_connect_in_signal(s_clock, CAM_PCLK_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, CAM_V_SYNC_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, CAM_H_SYNC_IDX, false);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, CAM_H_ENABLE_IDX, false);

    gdma_channel_alloc_config_t ac = { .direction = GDMA_CHANNEL_DIRECTION_RX };
    esp_err_t err = gdma_new_ahb_channel(&ac, &s_dma);
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(gdma_connect(s_dma, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_CAM, 0)));
    gdma_strategy_config_t sc = { .owner_check = false, .auto_update_desc = false };
    ESP_ERROR_CHECK(gdma_apply_strategy(s_dma, &sc));
    gdma_rx_event_callbacks_t cb = { .on_recv_eof = on_eof };
    return gdma_register_rx_event_callbacks(s_dma, &cb, NULL);
}

static void hw_data(int line, int gpio)
{
    esp_rom_gpio_connect_in_signal(gpio < 0 ? GPIO_MATRIX_CONST_ZERO_INPUT : gpio,
                                   CAM_DATA_IN0_IDX + line, false);
}

static void hw_start(uint32_t period_us)
{
    uint32_t bytes = s_n * IO_CAPTURE_BYTES_PER_SAMPLE;
    for (uint32_t i = 0; i < s_ndesc; i++) {
        s_desc[i].dw0.size = bytes;
        s_desc[i].dw0.length = 0;
        s_desc[i].dw0.suc_eof = 0;
        s_desc[i].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
        s_desc[i].buffer = s_ring + i * bytes;
        s_desc[i].next = &s_desc[(i + 1) % s_ndesc];
    }
    LCD_CAM.cam_ctrl1.cam_start = 0;
    LCD_CAM.cam_ctrl1.cam_rec_data_bytelen = bytes - 1;
    LCD_CAM.cam_ctrl1.cam_reset = 1;  LCD_CAM.cam_ctrl1.cam_reset = 0;
    LCD_CAM.cam_ctrl1.cam_afifo_reset = 1;  LCD_CAM.cam_ctrl1.cam_afifo_reset = 0;
    gdma_reset(s_dma);
    gdma_start(s_dma, (intptr_t) &s_desc[0]);
    LCD_CAM.cam_ctrl.cam_update = 1;
    LCD_CAM.cam_ctrl1.cam_start = 1;
    /* A frame starts on a VSYNC edge. The camera side samples VSYNC on its
     * pixel clock -- here the sample clock -- through a filter
     * (cam_vsync_filter_thres, 4), so the pulse has to last several sample
     * periods, not microseconds: with a fixed 50 us pulse an S3-EYE at 558
     * us a sample never got a byte to the DMA. Two periods for the start to
     * take, eight low; at most 10 ms. */
    esp_rom_delay_us(2 * period_us + 10);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ZERO_INPUT, CAM_V_SYNC_IDX, false);
    esp_rom_delay_us(8 * period_us + 50);
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, CAM_V_SYNC_IDX, false);
}

static void hw_stop(void)
{
    LCD_CAM.cam_ctrl1.cam_start = 0;
    LCD_CAM.cam_ctrl.cam_update = 1;
    gdma_stop(s_dma);
}
#endif

/* -- the clock -- */

static esp_err_t clock_init(void)
{
    mcpwm_timer_config_t tc = {
        .group_id = 0, .clk_src = MCPWM_TIMER_CLK_SRC_DEFAULT,
        .resolution_hz = CLOCK_HZ, .count_mode = MCPWM_TIMER_COUNT_MODE_UP,
        .period_ticks = CLOCK_HZ / 1000000 * 20,
    };
    esp_err_t err = mcpwm_new_timer(&tc, &s_timer);
    if (err != ESP_OK) {
        return err;
    }
    mcpwm_oper_handle_t op;
    mcpwm_operator_config_t oc = { .group_id = 0 };
    ESP_ERROR_CHECK(mcpwm_new_operator(&oc, &op));
    ESP_ERROR_CHECK(mcpwm_operator_connect_timer(op, s_timer));
    mcpwm_comparator_config_t cc = { .flags.update_cmp_on_tez = true };
    ESP_ERROR_CHECK(mcpwm_new_comparator(op, &cc, &s_cmp));
    /* Read back in from its own pad, as the capture's clock. */
    mcpwm_generator_config_t gc = { .gen_gpio_num = s_clock, .flags.io_loop_back = true };
    ESP_ERROR_CHECK(mcpwm_new_generator(op, &gc, &s_gen));
    ESP_ERROR_CHECK(mcpwm_generator_set_action_on_timer_event(s_gen,
        MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, MCPWM_TIMER_EVENT_EMPTY,
                                     MCPWM_GEN_ACTION_HIGH)));
    ESP_ERROR_CHECK(mcpwm_generator_set_action_on_compare_event(s_gen,
        MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, s_cmp, MCPWM_GEN_ACTION_LOW)));
    ESP_ERROR_CHECK(mcpwm_generator_set_force_level(s_gen, 0, true));
    ESP_ERROR_CHECK(mcpwm_timer_enable(s_timer));
    gpio_input_enable(s_clock);
    /* The weakest drive: enough for the pad's own input, and only a few
     * milliamps into a button to ground. */
    gpio_set_drive_capability(s_clock, GPIO_DRIVE_CAP_0);
    return ESP_OK;
}

/* -- the interface -- */

/* The interrupt on core 1, away from Wi-Fi's: it is allocated on the core
 * that asks. */
static void init_task(void *arg)
{
    esp_err_t err = hw_init();
    if (err == ESP_OK) {
        err = clock_init();
    }
    xTaskNotify((TaskHandle_t) arg, (uint32_t) err, eSetValueWithOverwrite);
    vTaskDelete(NULL);
}

esp_err_t io_capture_init(int clock_gpio, uint8_t *ring, size_t ring_bytes,
                          io_capture_filled_t filled)
{
    s_clock = clock_gpio;
    s_ring = ring;
    s_ring_bytes = ring_bytes;
    s_filled = filled;
    if (xTaskCreatePinnedToCore(init_task, "io_capture", 3072, xTaskGetCurrentTaskHandle(),
                                5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    uint32_t err;
    xTaskNotifyWait(0, 0, &err, portMAX_DELAY);
    if ((esp_err_t) err == ESP_OK) {
        ESP_LOGI(TAG, "clock on GPIO %d; a ring of up to %u samples",
                 s_clock, (unsigned) (ring_bytes / IO_CAPTURE_BYTES_PER_SAMPLE));
    }
    return (esp_err_t) err;
}

void io_capture_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    hw_stop();
    /* STOP_EMPTY stops at the next zero, up to a period from now. Wait it
     * out: a new, shorter period set while the count is still past it
     * leaves the timer counting up to its 16-bit wrap -- several ms of no
     * clock -- and the start's VSYNC pulse, which LCD_CAM sees only on
     * clock edges, falls in that gap and the capture never begins (seen on
     * an S3-EYE going from 558 us a sample to 6). */
    mcpwm_timer_start_stop(s_timer, MCPWM_TIMER_STOP_EMPTY);
    esp_rom_delay_us(s_period_us + 2);
    mcpwm_generator_set_force_level(s_gen, 0, true);
    for (int k = 0; k < IO_CAPTURE_PINS; k++) {
        hw_data(k, -1);
    }
}

esp_err_t io_capture_start(uint32_t period_us, const int *gpios, int n,
                           uint32_t *ring_samples)
{
    if (s_ring == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (n < 1 || n > IO_CAPTURE_PINS || period_us < IO_CAPTURE_PERIOD_MIN ||
        period_us > IO_CAPTURE_PERIOD_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    io_capture_stop();
    /* A buffer: the power of two nearest below BUF_US of samples. */
    uint32_t want = BUF_US / period_us, buf = BUF_MIN;
    while (buf * 2 <= want && buf * 2 * IO_CAPTURE_BYTES_PER_SAMPLE <= BUF_BYTES_MAX) {
        buf *= 2;
    }
    uint32_t most = (uint32_t) (s_ring_bytes / IO_CAPTURE_BYTES_PER_SAMPLE);
    uint32_t nd = most / buf;
    if (nd > NDESC_MAX) {
        nd = NDESC_MAX;
    }
    if (buf * nd < RING_MIN) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (int k = 0; k < IO_CAPTURE_PINS; k++) {
        hw_data(k, k < n ? gpios[k] : -1);
    }
    uint32_t ticks = period_us * (CLOCK_HZ / 1000000);
    mcpwm_timer_set_period(s_timer, ticks);
    mcpwm_comparator_set_compare_value(s_cmp, ticks / 2);
    portENTER_CRITICAL(&s_mux);
    s_n = buf;
    s_ndesc = nd;
    s_buf_us = (int64_t) buf * period_us;
    s_period_us = period_us;
    s_last = (int) nd - 1;              /* so buffer 0 is the first new one */
    s_last_at = esp_timer_get_time();
    s_running = true;
    portEXIT_CRITICAL(&s_mux);
    *ring_samples = buf * nd;
    mcpwm_generator_set_force_level(s_gen, -1, true);
    mcpwm_timer_start_stop(s_timer, MCPWM_TIMER_START_NO_STOP);
    hw_start(period_us);
    ESP_LOGI(TAG, "%d pins every %u us: %u buffers of %u samples, %u in the ring",
             n, (unsigned) period_us, (unsigned) nd, (unsigned) buf, (unsigned) (buf * nd));
    return ESP_OK;
}

void io_capture_load(io_capture_load_t *ld)
{
    portENTER_CRITICAL(&s_mux);
    ld->buffers = s_bufs;
    ld->laps = s_laps;
    s_bufs = s_laps = 0;
    portEXIT_CRITICAL(&s_mux);
}
