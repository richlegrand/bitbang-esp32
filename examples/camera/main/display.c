/*
 * The board's screen (display.h). One panel driver so far, the ST7789 on the
 * ESP32-S3-EYE, through ESP-IDF's esp_lcd. A board with another driver adds a
 * case in panel_new.
 *
 * The state calls record what to show and wake a task, which draws it: they
 * come from bitBang's callbacks, which shouldn't wait on an SPI bus, and from
 * several tasks at once. A burst of them draws once, the latest.
 *
 * The screen is drawn in bands of rows, each from a small buffer in internal
 * RAM (SPI DMA can't read PSRAM on every chip), waiting for each band's
 * transfer to finish before the buffer is filled again: esp_lcd queues the
 * transfer and returns, so reusing the buffer early would send half of the
 * next band.
 *
 * Internal RAM is what a camera session runs short of, so the screen holds
 * none between drawings: the band buffer is allocated for each one, a few
 * times an hour, and the task's stack is in PSRAM. Only the TCB, the
 * semaphore and the driver's handles stay internal.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "bitbang.h"
#include "display.h"
#include "font8x8.h"

static const char *TAG = "display";

#define BAND_ROWS 8                     /* 3.8 KB of buffer on a 240-wide screen */
#define TEXT_SCALE 2                    /* the 8x8 font at 16x16 */
#define TEXT_H (8 * TEXT_SCALE)
#define TEXT_EDGE 4                     /* between a line of text and the screen's edge */
#define TEXT_GAP 4                      /* ... and the QR code */
#define TASK_STACK 4096
#define COUNT_POLL_MS 500               /* for the connection count */
#define QUIET 2                         /* the QR code's white border, in modules */

/* RGB565, written big-endian, which is the order the ST7789 takes them in. */
#define WHITE 0xffff
#define BLACK 0x0000

typedef enum { SHOW_CONNECTING, SHOW_WIFI, SHOW_LINK } show_t;

/* What to show, written by the state calls and read by the task. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static show_t s_show = SHOW_CONNECTING;
static char s_wifi[224];                /* the Wi-Fi QR code's text */
static char s_ssid[33];

static esp_lcd_panel_handle_t s_panel;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_done;
static uint16_t s_w, s_h;

/* -- what's drawn: a QR code, and a line of text above and below it --
 *
 * White text on black. The QR code is black on a white tile of its own, its
 * border QUIET modules wide: inverted would match the screen, but not every
 * scanner reads an inverted code. */

typedef struct {
    uint8_t *qr;                        /* n*n modules, or NULL for none */
    int n, px, ox, oy;
    int tx0, ty0, tx1, ty1;             /* the white tile, end exclusive */
    const char *top, *bottom;           /* NULL for none */
    int top_y, bottom_y;
} scene_t;

/* Whether pixel (x, y) is lit by `s`, a line of text centered across the
 * screen with its top at y0. Too long for the screen, it is cut short. */
static bool text_px(const char *s, int y0, int x, int y)
{
    if (s == NULL || y < y0 || y >= y0 + TEXT_H) {
        return false;
    }
    int len = (int) strlen(s), fit = s_w / (8 * TEXT_SCALE);
    if (len > fit) {
        len = fit;
    }
    int x0 = (s_w - len * 8 * TEXT_SCALE) / 2;
    if (x < x0 || x >= x0 + len * 8 * TEXT_SCALE) {
        return false;
    }
    unsigned char c = (unsigned char) s[(x - x0) / (8 * TEXT_SCALE)];
    if (c < FONT8X8_FIRST || c > FONT8X8_LAST) {
        c = '?';
    }
    int gx = ((x - x0) / TEXT_SCALE) % 8, gy = (y - y0) / TEXT_SCALE;
    return (FONT8X8[c - FONT8X8_FIRST][gy] >> gx) & 1;
}

static void draw(const scene_t *sc)
{
    uint16_t *band = heap_caps_malloc((size_t) s_w * BAND_ROWS * sizeof(uint16_t),
                                      MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (band == NULL) {
        /* The next state change tries again; the screen keeps the last. */
        ESP_LOGW(TAG, "no internal RAM to draw with");
        return;
    }
    for (int y0 = 0; y0 < s_h; y0 += BAND_ROWS) {
        int rows = s_h - y0 < BAND_ROWS ? s_h - y0 : BAND_ROWS;
        for (int r = 0; r < rows; r++) {
            int y = y0 + r;
            uint16_t *line = band + (size_t) r * s_w;
            for (int x = 0; x < s_w; x++) {
                if (sc->qr != NULL && x >= sc->tx0 && x < sc->tx1
                        && y >= sc->ty0 && y < sc->ty1) {
                    /* The tile: white, with the code's dark modules black. */
                    bool dark = false;
                    if (x >= sc->ox && y >= sc->oy) {
                        int mx = (x - sc->ox) / sc->px, my = (y - sc->oy) / sc->px;
                        dark = mx < sc->n && my < sc->n && sc->qr[my * sc->n + mx];
                    }
                    line[x] = dark ? BLACK : WHITE;
                } else {
                    bool lit = text_px(sc->top, sc->top_y, x, y)
                               || text_px(sc->bottom, sc->bottom_y, x, y);
                    line[x] = lit ? WHITE : BLACK;
                }
            }
        }
        esp_lcd_panel_draw_bitmap(s_panel, 0, y0, s_w, y0 + rows, band);
        xSemaphoreTake(s_done, portMAX_DELAY);
    }
    free(band);
}

/* A line of text at the top of the screen and one at the bottom, the same
 * place on every screen, and `text` as a QR code on its tile centered
 * between them, as large as fits. NULL for any of the three leaves it out. */
static void show(const char *text, const char *top, const char *bottom)
{
    scene_t sc = { .top = top, .bottom = bottom,
                   .top_y = TEXT_EDGE, .bottom_y = s_h - TEXT_EDGE - TEXT_H };
    if (text != NULL) {
        sc.qr = bitbang_qr_encode(text, &sc.n);
    }
    if (sc.qr != NULL) {
        int room = s_h - 2 * (TEXT_EDGE + TEXT_H + TEXT_GAP);
        int side = s_w < room ? s_w : room;
        sc.px = side / (sc.n + 2 * QUIET);
        if (sc.px < 1) {
            sc.px = 1;
        }
        int q = sc.n * sc.px, m = QUIET * sc.px;
        sc.ox = (s_w - q) / 2;
        sc.oy = (s_h - q) / 2;
        sc.tx0 = sc.ox - m;
        sc.ty0 = sc.oy - m;
        sc.tx1 = sc.ox + q + m;
        sc.ty1 = sc.oy + q + m;
    }
    draw(&sc);
    free(sc.qr);
}

/* -- the task -- */

static void display_task(void *arg)
{
    (void) arg;
    show_t shown = (show_t) -1;
    int was_count = 0;
    bool was_shared = false;
    char wifi[sizeof(s_wifi)], ssid[sizeof(s_ssid)], url[160];
    for (;;) {
        bool woken = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(COUNT_POLL_MS)) > 0;

        portENTER_CRITICAL(&s_lock);
        show_t now = s_show;
        memcpy(wifi, s_wifi, sizeof(wifi));
        memcpy(ssid, s_ssid, sizeof(ssid));
        portEXIT_CRITICAL(&s_lock);

        /* Polled with the count: the owner can switch the share link off
         * and on from the Device tab, and it's empty while off. */
        int count = now == SHOW_LINK ? bitbang_connections() : 0;
        bool shared = now == SHOW_LINK && bitbang_url(url, sizeof(url)) > 0;
        if (!woken && now == shown && count == was_count && shared == was_shared) {
            continue;
        }
        shown = now;
        was_count = count;
        was_shared = shared;

        switch (now) {
        case SHOW_WIFI:
            show(wifi, "Scan to set up", ssid);
            break;
        case SHOW_LINK: {
            char status[24];
            snprintf(status, sizeof(status), "%d connected", count);
            /* Never the owner link instead: a screen is for anyone nearby. */
            show(shared ? url : NULL, shared ? "Scan to watch" : "Share link off",
                 count > 0 ? status : NULL);
            break;
        }
        case SHOW_CONNECTING:
        default:
            show(NULL, "Connecting...", NULL);
            break;
        }
    }
}

static void set_show(show_t what)
{
    portENTER_CRITICAL(&s_lock);
    s_show = what;
    portEXIT_CRITICAL(&s_lock);
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

/* -- the state calls -- */

/* `s` into `out` with the characters a Wi-Fi QR code reserves, \ ; , : and
 * ", escaped by a backslash. */
static void wifi_escape(char *out, size_t n, const char *s)
{
    size_t o = 0;
    for (; s != NULL && *s != '\0' && o + 2 < n; s++) {
        if (strchr("\\;,:\"", *s) != NULL) {
            out[o++] = '\\';
        }
        out[o++] = *s;
    }
    out[o] = '\0';
}

void display_wifi(const char *ap_ssid, const char *ap_password)
{
    char ssid[70], pass[130], text[sizeof(s_wifi)];
    wifi_escape(ssid, sizeof(ssid), ap_ssid);
    if (ap_password != NULL && ap_password[0] != '\0') {
        wifi_escape(pass, sizeof(pass), ap_password);
        snprintf(text, sizeof(text), "WIFI:T:WPA;S:%s;P:%s;;", ssid, pass);
    } else {
        snprintf(text, sizeof(text), "WIFI:T:nopass;S:%s;;", ssid);
    }
    portENTER_CRITICAL(&s_lock);
    memcpy(s_wifi, text, sizeof(s_wifi));
    strlcpy(s_ssid, ap_ssid ? ap_ssid : "", sizeof(s_ssid));
    portEXIT_CRITICAL(&s_lock);
    set_show(SHOW_WIFI);
}

void display_connecting(void)
{
    set_show(SHOW_CONNECTING);
}

void display_link(void)
{
    set_show(SHOW_LINK);
}

/* -- bring-up -- */

static bool band_sent(esp_lcd_panel_io_handle_t io,
                      esp_lcd_panel_io_event_data_t *edata, void *user)
{
    (void) io;
    (void) edata;
    (void) user;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woke);
    return woke == pdTRUE;
}

static esp_err_t panel_new(const camera_lcd_t *lcd, esp_lcd_panel_io_handle_t io)
{
    const esp_lcd_panel_dev_config_t dev = {
        .reset_gpio_num = lcd->rst,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    switch (lcd->kind) {
    case LCD_ST7789:
        return esp_lcd_new_panel_st7789(io, &dev, &s_panel);
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

esp_err_t display_init(const camera_board_t *board)
{
    /* Off in menuconfig, or no screen on this board: nothing below is
     * reachable, and the LCD driver isn't linked. */
#if !CONFIG_BITBANG_CAMERA_SCREEN
    (void) board;
    return ESP_ERR_NOT_SUPPORTED;
#endif
    const camera_lcd_t *lcd = &board->lcd;
    if (lcd->kind == LCD_NONE) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_task != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_w = lcd->width;
    s_h = lcd->height;

    s_done = xSemaphoreCreateBinary();
    if (s_done == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = lcd->sclk,
        .mosi_io_num = lcd->mosi,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = s_w * BAND_ROWS * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO),
                        TAG, "SPI bus");

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = lcd->dc,
        .cs_gpio_num = lcd->cs,
        .pclk_hz = lcd->pclk_hz,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 2,
        .on_color_trans_done = band_sent,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t) SPI3_HOST,
                                                 &io_cfg, &io), TAG, "panel IO");
    ESP_RETURN_ON_ERROR(panel_new(lcd, io), TAG, "panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "init");
    if (lcd->invert) {
        esp_lcd_panel_invert_color(s_panel, true);
    }

    /* Black before the light comes on, so the first thing seen isn't
     * whatever the panel's RAM held at power-up. */
    scene_t blank = { 0 };
    draw(&blank);
    esp_lcd_panel_disp_on_off(s_panel, true);
    if (lcd->backlight >= 0) {
        gpio_reset_pin((gpio_num_t) lcd->backlight);
        gpio_set_direction((gpio_num_t) lcd->backlight, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t) lcd->backlight, lcd->backlight_low ? 0 : 1);
    }

    /* Low priority: the screen can wait for the camera and the network. Its
     * stack in PSRAM (bitBang's bb_memory does the same): nothing it runs
     * touches flash with the cache off, and its DMA reads only the band
     * buffer, which is internal. */
    static StaticTask_t tcb;
    StackType_t *stack = heap_caps_malloc(TASK_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (stack == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_task = xTaskCreateStatic(display_task, "display", TASK_STACK, NULL, 2, stack, &tcb);
    ESP_LOGI(TAG, "%ux%u screen on %s", (unsigned) s_w, (unsigned) s_h, board->name);
    return ESP_OK;
}
