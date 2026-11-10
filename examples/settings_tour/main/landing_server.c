/*
 * The device's own server: the page, and the values it shows.
 *
 * GET /       web/index.html, which mounts the settings panel beside a few of
 *             the tour's values
 * GET /state  those values as JSON
 *
 * /state reads with bitbang_settings_get, by key, the way any part of a sketch
 * can read a setting declared somewhere else. This file never sees
 * settings_table.c's variables.
 *
 * Passing this server's handle to bitbang_start selects DIRECT mode, where
 * requests are injected with no socket in between.
 */
#include "esp_log.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "bitbang_settings.h"
#include "landing_server.h"

static const char *TAG = "landing";

/* Linked into the image by EMBED_TXTFILES, which appends a NUL. */
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    /* The page changes with the firmware; a cached copy after a reflash is a
     * confusing way to lose an afternoon. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start,
                           index_html_end - index_html_start - 1);
}

/* The keys the page shows. Each value keeps its own JSON type. */
static const char *const SHOWN[] = {
    "label", "alignment", "enabled", "mode", "preset", "quality", "interval",
};

static esp_err_t state_get(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < sizeof(SHOWN) / sizeof(SHOWN[0]); i++) {
        cJSON *v = bitbang_settings_get(SHOWN[i]);
        if (v != NULL) {
            cJSON_AddItemToObject(o, SHOWN[i], v);   /* o owns it now */
        }
    }
    char *json = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (json == NULL) {
        return httpd_resp_send_500(req);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json);
    return err;
}

esp_err_t landing_server_start(httpd_handle_t *out)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 2;

    /* The bridge injects requests rather than accepting them, so the listen
     * socket is only reachable on the LAN. Left on: reaching this device by IP
     * is how you check whether a problem is BitBang's or the sketch's. */
    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",      .method = HTTP_GET, .handler = root_get },
        { .uri = "/state", .method = HTTP_GET, .handler = state_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(server, &uris[i]);
        if (err != ESP_OK) {
            httpd_stop(server);
            return err;
        }
    }

    *out = server;
    return ESP_OK;
}
