/*
 * One page, so this device has something at its own URL.
 *
 * Not decoration. BitBang's reserved paths -- /__bitbang/settings and the rest
 * -- are answered by bitbang_httpd, which only runs when the bridge is
 * started, and the bridge picks its mode from whether a server handle was
 * passed to bitbang_start. Passing NULL means LOOPBACK, which spawns four
 * worker tasks of 8 KB to carry requests to 127.0.0.1:80 where nothing is
 * listening; skipping the bridge entirely means nothing answers the reserved
 * paths either, and the settings page gets a 404. This example did that, and
 * the 404 was the first thing anyone saw.
 *
 * So: a real esp_http_server with one handler. The bridge runs DIRECT, which
 * is two workers rather than four, requests are injected with no socket in
 * between, and the device's own URL renders instead of failing.
 *
 * The Settings link is worth having for its own sake. A device page can link
 * to a meta-page with a plain relative href and the service worker resolves
 * it -- nothing else in the tree demonstrates that, and it is the whole
 * mechanism a sketch would use to offer its own settings button.
 */
#include "esp_log.h"
#include "esp_http_server.h"
#include "landing_server.h"

static const char *TAG = "landing";

static const char PAGE[] =
    "<!doctype html>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Settings demo</title>"
    "<style>"
    "body{font:16px/1.5 system-ui,sans-serif;margin:0;padding:2rem;"
    "color-scheme:light dark;max-width:34rem}"
    "h1{font-size:1.3rem;margin:0 0 1rem}"
    "a.b{display:inline-block;margin-top:1rem;padding:.5rem .9rem;"
    "border:1px solid currentColor;border-radius:.4rem;text-decoration:none}"
    "code{font-size:.9em}"
    "</style>"
    "<h1>Settings demo</h1>"
    "<p>This device has no camera and nothing to stream. Its settings table"
    " declares every element of the settings vocabulary at once, so the"
    " renderer can be worked on against a real declaration over the real"
    " transport."
    "<p>Four tabs: <code>Basics</code> for the types with a widget,"
    " <code>Choices</code> for enums and a preset that moves its siblings,"
    " <code>Guarded</code> for secret, reboot, confirm and a verb that"
    " refuses, and <code>Readonly</code> for a tab with no defaults on it."
    /* A plain relative href. The service worker recognizes a first segment
       beginning with '*' as a meta-page and serves it, so this needs no
       script and no knowledge of the session id. */
    "<p><a class=\"b\" href=\"/*settings\">Open settings</a>";

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    /* Nothing here changes between builds, but the settings page next door
       does, and a cached shell pointing at a stale one is a confusing way to
       lose an afternoon. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

esp_err_t landing_server_start(httpd_handle_t *out)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();

    /* One handler, so the default of 8 is seven slots of nothing. */
    cfg.max_uri_handlers = 1;

    /* The bridge injects requests rather than accepting them, so the listen
     * socket is only reachable on the LAN. Left on: reaching this device by IP
     * is how you check whether a problem is BitBang's or the sketch's. */
    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t root = {
        .uri = "/", .method = HTTP_GET, .handler = root_get,
    };
    err = httpd_register_uri_handler(server, &root);
    if (err != ESP_OK) {
        httpd_stop(server);
        return err;
    }

    *out = server;
    return ESP_OK;
}
