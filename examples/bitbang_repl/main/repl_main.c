/*
 * A REPL you can reach from anywhere: esp_console's command line, typed into
 * from the browser or from the serial port at the bench, both at once.
 *
 * Almost everything here is stock ESP-IDF -- esp_console's command table and
 * its help, linenoise for the line, esp_console_run to dispatch -- because the
 * BitBang part is underneath stdin and stdout rather than in this file. The
 * console component reopens stdout onto a device that keeps a copy for viewers
 * (it always does), and bitbang_console_input_enable reopens stdin onto the
 * same device, which serves keystrokes from viewers and from the bench in one
 * queue. Code that reads stdin and writes stdout cannot tell.
 *
 * device-console.md, "The input path", has the design.
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "linenoise/linenoise.h"
#include "nvs_flash.h"
#include "bitbang.h"
#include "bitbang_console.h"
#include "bitbang_settings.h"

static const char *TAG = "repl";

#define PROMPT "bitbang> "

/* -- commands -- */

static int cmd_free(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    printf("internal  %7u free, %7u at worst\n",
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    printf("psram     %7u free, %7u at worst\n",
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static int cmd_uptime(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    int64_t s = esp_timer_get_time() / 1000000;
    printf("up %lldd %02lld:%02lld:%02lld\n", s / 86400, (s / 3600) % 24,
           (s / 60) % 60, s % 60);
    return 0;
}

static int cmd_version(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    const esp_app_desc_t *d = esp_app_get_description();
    char sha[17];
    for (int i = 0; i < 8; i++) {
        snprintf(sha + i * 2, 3, "%02x", d->app_elf_sha256[i]);
    }
    printf("%s %s, built %s %s, ELF %s, IDF %s\n", d->project_name, d->version,
           d->date, d->time, sha, d->idf_ver);
    return 0;
}

/* The device's log level -- the console's toolbar dropdown, which this page has
 * no toolbar for. Through the setting rather than esp_log_level_set, so the
 * pinned tags stay pinned and the setting reports the level actually in force. */
static int cmd_log(int argc, char **argv)
{
    if (argc < 2) {
        cJSON *v = bitbang_settings_get("console.log_level");
        printf("log level %s; set with: log none|error|warn|info|debug|verbose\n",
               cJSON_IsString(v) ? cJSON_GetStringValue(v) : "?");
        cJSON_Delete(v);
        return 0;
    }
    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    cJSON *v = cJSON_CreateString(argv[1]);
    esp_err_t e = bitbang_settings_set("console.log_level", v, err, sizeof(err));
    cJSON_Delete(v);
    if (e != ESP_OK) {
        printf("log: %s\n", err[0] ? err : esp_err_to_name(e));
        return 1;
    }
    return 0;
}

/* Where this device is, and the code that pairs a CLI with it. Logged when the
 * device connects too, but at INFO, which this REPL keeps quiet. */
static int cmd_url(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    printf("https://%s/%s#%s\n", CONFIG_BITBANG_SERVER, bitbang_uid(),
           bitbang_access_code());
    const char *code = bitbang_protocol_pairing_code();
    if (code && code[0]) {
        printf("pairing code %s\n", code);
    }
    return 0;
}

static int cmd_echo(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        printf("%s%s", argv[i], i + 1 < argc ? " " : "");
    }
    printf("\n");
    return 0;
}

/* Fine in an example. Remember who can type, though: anyone with this device's
 * access code. A command that erases or reconfigures something belongs behind
 * more than that. */
static int cmd_restart(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    printf("restarting\n");
    fflush(stdout);
    esp_restart();
    return 0;
}

static void register_commands(void)
{
    const esp_console_cmd_t cmds[] = {
        { .command = "free",    .help = "Free heap, now and at worst", .func = cmd_free },
        { .command = "uptime",  .help = "Time since boot",             .func = cmd_uptime },
        { .command = "version", .help = "What is running",             .func = cmd_version },
        { .command = "log",     .help = "Show or set the log level",   .func = cmd_log },
        { .command = "url",     .help = "This device's URL and pairing code", .func = cmd_url },
        { .command = "echo",    .help = "Print the arguments",         .func = cmd_echo },
        { .command = "restart", .help = "Restart the device",          .func = cmd_restart },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    }
    ESP_ERROR_CHECK(esp_console_register_help_command());
}

/* -- the loop --
 *
 * Its own, rather than esp_console_new_repl_usb_serial_jtag. That constructor
 * probes the terminal (linenoiseProbe) by writing a query and waiting briefly
 * for the answer. With input merged, a terminal at the bench answers -- often
 * after the wait has ended, so the reply lands in the input queue and the first
 * command starts with "[0n". It also installs the serial driver, which nothing
 * here needs. Without it, the same stock pieces in a few lines.
 *
 * linenoise's full mode: history on the arrows, editing anywhere in the line,
 * Ctrl-L to clear, and esp_console's tab completion and hints, wired the way
 * esp_console's own REPL wires them. It redraws its line with cursor
 * movement, which the browser panel renders, and it asks the terminal how wide
 * it is at the start of every line -- which the console answers itself, since
 * every viewer sees one stream and no single one of them can (see
 * bitbang_console.c, "answering for the terminal"). */
#define HISTORY_LINES 50

static void repl_task(void *arg)
{
    (void) arg;
    linenoiseSetMultiLine(0);
    linenoiseHistorySetMaxLen(HISTORY_LINES);
    linenoiseSetCompletionCallback(&esp_console_get_completion);
    linenoiseSetHintsCallback((linenoiseHintsCallback *) &esp_console_get_hint);

    /* No leading newline: with the startup quiet this is the first thing in
     * the console's backlog, and the page would open on a blank line. The
     * serial port has the one after the URL. */
    printf("Type 'help' for the commands; up and down for history, Tab to complete.\n");
    for (;;) {
        char *line = linenoise(PROMPT);
        if (line == NULL) {
            continue;           /* Ctrl-C, or a read that failed: a fresh prompt */
        }
        if (line[0] != '\0') {
            linenoiseHistoryAdd(line);
            int ret;
            esp_err_t err = esp_console_run(line, &ret);
            if (err == ESP_ERR_NOT_FOUND) {
                printf("%s: no such command; try 'help'\n", line);
            } else if (err == ESP_OK && ret != 0) {
                printf("exited with %d\n", ret);
            } else if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {
                printf("%s\n", esp_err_to_name(err));
            }
        }
        linenoiseFree(line);
    }
}

/* -- the page --
 *
 * The device's one page is its console, full window, so the URL opens onto the
 * REPL. web/index.html, embedded in the image. */
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start,
                           index_html_end - index_html_start - 1);
}

static httpd_handle_t page_server_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 1;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    const httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
    return server;
}

static void on_state(bitbang_protocol_state_t state, void *user)
{
    (void) user;
    if (state == BITBANG_PROTO_CONNECTED) {
        ESP_LOGI(TAG, "reachable at https://%s/%s#%s", CONFIG_BITBANG_SERVER,
                 bitbang_uid(), bitbang_access_code());
        const char *code = bitbang_protocol_pairing_code();
        if (code && code[0]) {
            ESP_LOGI(TAG, "pairing code %s", code);
        }
    } else if (state == BITBANG_PROTO_DISCONNECTED) {
        ESP_LOGW(TAG, "signaling: disconnected");
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();   /* console on */
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));
    httpd_handle_t page = page_server_start();

    /* Every frame the device receives logs a line at INFO, which in a REPL is
     * a log line per keystroke, printed into the line being typed; and the
     * transport reports its health on a timer, which lands in the middle of a
     * command just as well. Pinned so that choosing a log level on the
     * console's toolbar cannot bring them back. */
    bitbang_settings_log_pin("bitbang_signaling_if", ESP_LOG_WARN);
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);
    bitbang_settings_log_pin("bitbang_httpd", ESP_LOG_WARN);
    bitbang_settings_log_pin("bb_direct", ESP_LOG_WARN);
    bitbang_settings_log_pin("sctp", ESP_LOG_WARN);            /* every 10 s */
    bitbang_settings_log_pin("bitbang_verify", ESP_LOG_WARN);  /* while busy */

    /* Where to find it, for whoever is at the serial port. printf and not a
     * log line, because this build logs errors only (sdkconfig.defaults), and
     * printed before bitbang_start, where the console starts capturing, so it
     * goes to the serial port and not into the page's backlog. The identity is
     * ready once bitbang_init has run. `url` prints it again, with the pairing
     * code. */
    printf("\nBitBang REPL at https://%s/%s#%s\n\n", CONFIG_BITBANG_SERVER,
           bitbang_uid(), bitbang_access_code());

    ESP_ERROR_CHECK(bitbang_start(page));   /* the console starts capturing here */

    /* After bitbang_start, which brings the console up, and before anything
     * reads stdin. The firmware's agreement that viewers may type -- nothing
     * else can give it. */
    ESP_ERROR_CHECK(bitbang_console_input_enable());

    esp_console_config_t console_cfg = ESP_CONSOLE_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_init(&console_cfg));
    register_commands();
    xTaskCreate(repl_task, "repl", 4096, NULL, tskIDLE_PRIORITY + 2, NULL);
}
