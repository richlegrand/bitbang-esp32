/*
 * Setup over the serial port: how the web installer, or anyone at a serial
 * monitor, gives a freshly installed device its Wi-Fi and its board profile
 * (bitbang-docs web-installer.md, *Provisioning protocol*).
 *
 * One JSON object per line. The page writes lines that start "bb> ", the
 * device answers with lines that start "bb< ", and everything else on the port
 * is the log as usual:
 *
 *   bb> {"cmd":"hello"}
 *   bb< {"ev":"hello","project":"camera","version":"0.5.0",...}
 *   bb> {"cmd":"scan"}
 *   bb< {"ev":"scan","nets":[{"ssid":"home","rssi":-48,"auth":"wpa2"}]}
 *   bb> {"cmd":"set","profile":{"camera.board":"xiao-s3"},
 *        "wifi":{"ssid":"home","pass":"..."}}
 *   bb< {"ev":"profile","applied":1,"failed":{}}
 *   bb< {"ev":"wifi","state":"joining","ssid":"home"}
 *   bb< {"ev":"wifi","state":"joined","ssid":"home"}       or "failed", "reason"
 *   bb< {"ev":"server","state":"registered","url":"https://bitba.ng/..."}
 *
 * The url in hello and server is the owner link (device-access.md, *One link
 * at a time*), and every bb< line goes to the serial port only, never into
 * the console's log.
 *
 * A third way in, beside the captive portal and the settings page's Device
 * tab, and no Wi-Fi of its own: scanning, trying a network, checking the
 * server from it, storing it and falling back are bb_wifi.c's, exactly as the
 * portal uses them, and the profile is ordinary settings. This file only
 * parses lines and prints events.
 *
 * Lines arrive through bitbang_console_serial_tap, which takes them out of the
 * serial input before anything else reads it -- a REPL included -- so the two
 * share the port without either seeing the other's lines.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_wifi_types.h"
#include "sdkconfig.h"

#include "bitbang.h"
#include "bitbang_console.h"
#include "bitbang_settings.h"
#include "bb_serial.h"
#include "bb_wifi.h"

static const char *TAG = "bb_serial";

/* "bb>", not "bb> ": the space is the page's habit, and JSON doesn't mind
 * whitespace before it, so a line typed without one works too. */
#define PREFIX "bb>"

static volatile bool s_registered;      /* reachable at bitbang_url() */
static volatile bool s_awaiting_url;    /* a set worked; say the URL when it's known */

/* One event line, written whole in one call so a log line can't land inside
 * it. To the serial port only, never into the console's log: the events carry
 * the owner link, and the setup protocol is the USB cable's business, not a
 * remote viewer's (device-access.md, *Printing the URLs*). */
static void emit(cJSON *o)
{
    char *text = cJSON_PrintUnformatted(o);
    if (text != NULL) {
        size_t n = strlen(text);
        char *line = malloc(n + 6);
        if (line != NULL) {
            memcpy(line, "bb< ", 4);
            memcpy(line + 4, text, n);
            line[n + 4] = '\n';
            bitbang_console_serial_only(line, n + 5);
            free(line);
        }
        cJSON_free(text);
    }
    cJSON_Delete(o);
}

static void emit_error(const char *reason)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "error");
    cJSON_AddStringToObject(o, "reason", reason);
    emit(o);
}

static const char *auth_name(uint8_t auth)
{
    switch (auth) {
    case WIFI_AUTH_OPEN:            return "open";
    case WIFI_AUTH_OWE:             return "open";   /* enhanced open: no password */
    case WIFI_AUTH_WEP:             return "wep";
    case WIFI_AUTH_WPA_PSK:
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:    return "wpa2";
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK:
    case WIFI_AUTH_WPA3_EXT_PSK:
    case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE: return "wpa3";
    case WIFI_AUTH_WPA_ENTERPRISE:
    case WIFI_AUTH_WPA2_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENT_192:    return "enterprise";
    default:                        return "other";
    }
}

static void do_hello(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "hello");
    cJSON_AddStringToObject(o, "project", app->project_name);
    cJSON_AddStringToObject(o, "version", app->version);
    cJSON_AddStringToObject(o, "idf", app->idf_ver);
    cJSON_AddNumberToObject(o, "proto", 1);
    cJSON_AddStringToObject(o, "state", bb_wifi_provisioning() ? "provisioning"
                                        : s_registered ? "registered" : "connecting");
    /* The owner link: whoever is on the USB cable is the owner, or could
     * reflash the board and become one. This is how an installer that
     * reconnects to a set-up board shows its owner the link again. */
    if (s_registered) {
        char url[160];
        if (bitbang_owner_url(url, sizeof(url)) > 0) {
            cJSON_AddStringToObject(o, "url", url);
        }
    }
    emit(o);
}

static void do_scan(void)
{
    /* From the heap for the moment it's needed: too big for the reader's
     * stack, and not worth holding static RAM for on every boot. */
    bb_wifi_net_t *nets = malloc(16 * sizeof(*nets));
    if (nets == NULL) {
        emit_error("no_memory");
        return;
    }
    int n = bb_wifi_scan(nets, 16);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "scan");
    cJSON *arr = cJSON_AddArrayToObject(o, "nets");
    for (int i = 0; i < n; i++) {
        cJSON *net = cJSON_CreateObject();
        cJSON_AddStringToObject(net, "ssid", nets[i].ssid);
        cJSON_AddNumberToObject(net, "rssi", nets[i].rssi);
        cJSON_AddStringToObject(net, "auth", auth_name(nets[i].auth));
        cJSON_AddItemToArray(arr, net);
    }
    free(nets);
    emit(o);
}

/* The profile: each key stored as the setting it is, whether or not that
 * setting is declared yet -- during provisioning the app's settings have not
 * registered, and when they do, a stored value is what they start from. */
static void apply_profile(const cJSON *profile)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "profile");
    cJSON *failed = cJSON_CreateObject();
    int applied = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, profile) {
        char err[BITBANG_SETTINGS_ERR_MAX] = "";
        if (bitbang_settings_preset(item->string, item, err, sizeof(err)) == ESP_OK) {
            applied++;
        } else {
            cJSON_AddStringToObject(failed, item->string, err[0] ? err : "refused");
            ESP_LOGW(TAG, "profile %s: %s", item->string, err);
        }
    }
    cJSON_AddNumberToObject(o, "applied", applied);
    cJSON_AddItemToObject(o, "failed", failed);
    emit(o);
}

/* Watches the try bb_wifi runs for us, and says how it ended. */
static void watch_task(void *arg)
{
    (void) arg;
    const bb_wifi_reason_t *why = NULL;
    const char *ssid = NULL;
    bb_try_t st;
    while ((st = bb_wifi_try_status(&why, &ssid)) == BB_TRY_RUNNING) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    cJSON *o = cJSON_CreateObject();
    if (st == BB_TRY_OK) {
        cJSON_AddStringToObject(o, "ev", "wifi");
        cJSON_AddStringToObject(o, "state", "joined");
        cJSON_AddStringToObject(o, "ssid", ssid ? ssid : "");
        s_awaiting_url = true;
        emit(o);
        /* As the portal does once its page has the answer: the access point
         * can close now rather than waiting out its linger. */
        bb_wifi_ok_seen();
    } else if (why != NULL && strcmp(why->code, "unreachable") == 0) {
        /* Joined, but bitba.ng can't be reached from that network: a step of
         * its own, because the page says something different about it. */
        cJSON_AddStringToObject(o, "ev", "server");
        cJSON_AddStringToObject(o, "state", "failed");
        cJSON_AddStringToObject(o, "reason", why->code);
        cJSON_AddStringToObject(o, "text", why->text);
        emit(o);
    } else {
        cJSON_AddStringToObject(o, "ev", "wifi");
        cJSON_AddStringToObject(o, "state", "failed");
        cJSON_AddStringToObject(o, "reason", why ? why->code : "failed");
        cJSON_AddStringToObject(o, "text", why ? why->text : "could not connect");
        emit(o);
    }
    vTaskDelete(NULL);
}

static void do_set(const cJSON *in)
{
    const cJSON *profile = cJSON_GetObjectItem(in, "profile");
    const cJSON *wifi = cJSON_GetObjectItem(in, "wifi");
    const cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(wifi, "pass");

    if (wifi != NULL && !bb_wifi_provisioning()) {
        /* Online already: changing networks is the Device tab's Apply, which
         * this doesn't drive yet. */
        emit_error("not_provisioning");
        return;
    }
    if (wifi != NULL && (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0' ||
                         strlen(ssid->valuestring) > BB_WIFI_SSID_MAX)) {
        emit_error("bad_ssid");
        return;
    }
    const char *pw = cJSON_IsString(pass) ? pass->valuestring : "";
    size_t pl = strlen(pw);
    if (wifi != NULL && pl != 0 && (pl < 8 || pl > BB_WIFI_PASS_MAX)) {
        emit_error("bad_password");
        return;
    }

    if (cJSON_IsObject(profile)) {
        apply_profile(profile);
    }
    if (wifi == NULL) {
        return;
    }

    esp_err_t err = bb_wifi_try(ssid->valuestring, pw);
    if (err != ESP_OK) {
        emit_error(err == ESP_ERR_INVALID_STATE ? "busy" : "no_memory");
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "wifi");
    cJSON_AddStringToObject(o, "state", "joining");
    cJSON_AddStringToObject(o, "ssid", ssid->valuestring);
    emit(o);
    if (xTaskCreate(watch_task, "bb_serial_watch", 3072, NULL, 5, NULL) != pdPASS) {
        emit_error("no_memory");
    }
}

/* A line from the serial port, "bb>" taken off. Runs on the console's reader
 * task, which reads nothing else meanwhile; a scan holds it for a couple of
 * seconds, which only delays typing. */
static void on_line(char *line, void *user)
{
    (void) user;
    cJSON *in = cJSON_Parse(line);
    const cJSON *cmd = cJSON_GetObjectItem(in, "cmd");
    if (!cJSON_IsString(cmd)) {
        emit_error(in == NULL ? "bad_json" : "no_cmd");
        cJSON_Delete(in);
        return;
    }
    /* The command, never the line: a set carries a password. */
    ESP_LOGI(TAG, "%s", cmd->valuestring);
    if (strcmp(cmd->valuestring, "hello") == 0) {
        do_hello();
    } else if (strcmp(cmd->valuestring, "scan") == 0) {
        do_scan();
    } else if (strcmp(cmd->valuestring, "set") == 0) {
        do_set(in);
    } else {
        emit_error("unknown_cmd");
    }
    cJSON_Delete(in);
}

void bb_serial_start(void)
{
#if CONFIG_BITBANG_SERIAL_SETUP
    esp_err_t err = bitbang_console_serial_tap(PREFIX, on_line, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no setup over serial: %s", esp_err_to_name(err));
    }
#endif
}

void bb_serial_registered(void)
{
#if CONFIG_BITBANG_SERIAL_SETUP
    s_registered = true;
    if (!s_awaiting_url) {
        return;
    }
    s_awaiting_url = false;
    char url[160];
    if (bitbang_owner_url(url, sizeof(url)) == 0) {
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ev", "server");
    cJSON_AddStringToObject(o, "state", "registered");
    cJSON_AddStringToObject(o, "url", url);
    emit(o);
#endif
}
