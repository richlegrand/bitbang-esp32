/*
 * The captive portal: how a phone joined to the provisioning access point
 * finds the page for choosing a network without typing an address.
 *
 * Three pieces (device-wifi.md, *A captive portal, served by the device*):
 *
 *   - DNS that answers every name with the access point's own address, so
 *     whatever the phone looks up lands here.
 *   - Answers to the operating systems' connectivity checks -- Android's
 *     /generate_204, Apple's /hotspot-detect.html, Windows' /connecttest.txt
 *     and the rest -- that say "this network needs a sign-in". Each expects a
 *     particular answer meaning "online"; a redirect instead reads as captive,
 *     and that is what makes the sign-in sheet open on its own.
 *   - The page itself, and any other path redirected to it.
 *
 * The page runs in the sign-in sheet, a cut-down browser that may keep no
 * storage and refuse new windows, so it is one self-contained file and reports
 * everything in place.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "bb_wifi.h"

static const char *TAG = "bb_portal";

/* EMBED_TXTFILES adds a terminating NUL, so the page is a C string; sent by
 * strlen rather than up to the end symbol, which would send the NUL too. */
extern const char portal_html_start[] asm("_binary_portal_html_start");

static httpd_handle_t s_http;
static volatile bool  s_dns_run;
static TaskHandle_t   s_dns_task;
static char           s_ip[16];
static char           s_home[32];   /* "http://192.168.4.1/" */

/* -- DNS -- */

static void dns_task(void *arg)
{
    (void) arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(53),
                                .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (fd < 0 || bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "dns: cannot bind port 53");
        if (fd >= 0) close(fd);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    /* A timeout, so the loop sees s_dns_run go false and the socket is closed
     * by the task that owns it. */
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct in_addr ip;
    inet_aton(s_ip, &ip);

    uint8_t buf[512];
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *) &from, &fl);
        if (n < 12) {
            continue;
        }
        uint16_t qd = (buf[4] << 8) | buf[5];
        if ((buf[2] & 0x80) || qd < 1) {
            continue;       /* a response, or no question */
        }
        /* The first question's name: labels up to a zero byte. Compression
         * has no business in a question, and a name that uses it is refused. */
        int p = 12;
        while (p < n && buf[p] != 0) {
            if (buf[p] & 0xC0) {
                p = -1;
                break;
            }
            p += buf[p] + 1;
        }
        if (p < 0 || p + 5 > n) {
            continue;
        }
        uint16_t qtype = (buf[p + 1] << 8) | buf[p + 2];
        int len = p + 5;    /* header, and the one question */

        buf[2] = 0x84 | (buf[2] & 0x01);   /* response, authoritative, RD kept */
        buf[3] = 0x80;                     /* recursion available, no error */
        buf[4] = 0; buf[5] = 1;            /* one question */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        if ((qtype == 1 || qtype == 255) && len + 16 <= (int) sizeof(buf)) {
            buf[6] = 0; buf[7] = 1;        /* one answer */
            uint8_t *a = buf + len;
            a[0] = 0xC0; a[1] = 0x0C;      /* the name in the question */
            a[2] = 0; a[3] = 1;            /* A */
            a[4] = 0; a[5] = 1;            /* IN */
            a[6] = 0; a[7] = 0; a[8] = 0; a[9] = 10;   /* TTL 10 s */
            a[10] = 0; a[11] = 4;
            memcpy(a + 12, &ip.s_addr, 4);
            len += 16;
        } else {
            /* AAAA and the rest: no answer, which sends a phone back to A. */
            buf[6] = buf[7] = 0;
        }
        sendto(fd, buf, len, 0, (struct sockaddr *) &from, fl);
    }
    close(fd);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

/* -- HTTP -- */

static esp_err_t send_json(httpd_req_t *req, cJSON *o, const char *status)
{
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (body == NULL) {
        return httpd_resp_send_500(req);
    }
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, portal_html_start, HTTPD_RESP_USE_STRLEN);
}

/* Every connectivity check, and every path the page doesn't own: to the page.
 * A redirect where "online" was expected is what reads as captive. */
static esp_err_t to_page(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", s_home);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    (void) code;
    return to_page(req);
}

static esp_err_t scan(httpd_req_t *req)
{
    static bb_wifi_net_t nets[16];
    int n = bb_wifi_scan(nets, 16);
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "networks");
    for (int i = 0; i < n; i++) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(nets[i].ssid));
    }
    return send_json(req, o, NULL);
}

static esp_err_t connect_post(httpd_req_t *req)
{
    char body[256];
    int len = req->content_len < (int) sizeof(body) - 1 ? req->content_len : (int) sizeof(body) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body");
        }
        got += r;
    }
    body[got] = '\0';

    cJSON *in = cJSON_Parse(body);
    const cJSON *ssid = cJSON_GetObjectItem(in, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(in, "pass");
    cJSON *o = cJSON_CreateObject();
    const char *status = "202 Accepted";
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0' ||
        strlen(ssid->valuestring) > BB_WIFI_SSID_MAX) {
        cJSON_AddStringToObject(o, "error", "choose a network");
        status = "400 Bad Request";
    } else {
        const char *pw = cJSON_IsString(pass) ? pass->valuestring : "";
        size_t pl = strlen(pw);
        if (pl != 0 && (pl < 8 || pl > BB_WIFI_PASS_MAX)) {
            cJSON_AddStringToObject(o, "error", "a Wi-Fi password is 8 to 63 characters");
            status = "400 Bad Request";
        } else if (bb_wifi_try(ssid->valuestring, pw) != ESP_OK) {
            cJSON_AddStringToObject(o, "error", "already trying a network");
            status = "409 Conflict";
        }
    }
    cJSON_Delete(in);
    return send_json(req, o, status);
}

static esp_err_t status_get(httpd_req_t *req)
{
    const bb_wifi_reason_t *reason = NULL;
    const char *ssid = NULL;
    bb_try_t st = bb_wifi_try_status(&reason, &ssid);
    static const char *const NAMES[] = { "idle", "trying", "ok", "failed" };
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", NAMES[st]);
    if (st != BB_TRY_IDLE && ssid) cJSON_AddStringToObject(o, "ssid", ssid);
    if (st == BB_TRY_FAILED && reason) cJSON_AddStringToObject(o, "reason", reason->text);
    esp_err_t err = send_json(req, o, NULL);
    /* After the send, so the grace before closing starts with the reply on
     * its way rather than still to be written. */
    if (st == BB_TRY_OK && err == ESP_OK) bb_wifi_ok_seen();
    return err;
}

/* The checks the major systems make. Any of them redirected is enough for its
 * own system; all of them makes the sheet open wherever the phone is from. */
static const char *const PROBES[] = {
    "/generate_204", "/gen_204",                        /* Android, Chrome */
    "/hotspot-detect.html", "/library/test/success.html", /* Apple */
    "/connecttest.txt", "/ncsi.txt", "/redirect",       /* Windows */
    "/canonical.html", "/success.txt",                  /* Firefox */
};

/* The sketch's server, while it answers the checks for the portal, and how
 * many of PROBES it took. */
static httpd_handle_t s_borrowed;
static size_t         s_nborrowed;

/* Port 80 is the sketch's after boot, so the checks go to its server, each
 * answered with a redirect to the portal on 8080. As many as it has room for,
 * in PROBES' order -- Android's and Apple's come first, and the camera, with
 * eight handler slots and four used, takes exactly those. */
static void borrow(httpd_handle_t sketch)
{
    s_borrowed = sketch;
    s_nborrowed = 0;
    for (size_t i = 0; i < sizeof(PROBES) / sizeof(PROBES[0]); i++) {
        httpd_uri_t u = { .uri = PROBES[i], .method = HTTP_GET, .handler = to_page };
        if (httpd_register_uri_handler(sketch, &u) != ESP_OK) {
            break;
        }
        s_nborrowed++;
    }
    if (s_nborrowed < sizeof(PROBES) / sizeof(PROBES[0])) {
        ESP_LOGW(TAG, "the sketch's server took %u of %u connectivity checks; a "
                      "phone that makes another one needs the address typed",
                 (unsigned) s_nborrowed, (unsigned) (sizeof(PROBES) / sizeof(PROBES[0])));
    }
}

esp_err_t bb_portal_start(const char *ap_ip, void *sketch_server)
{
    snprintf(s_ip, sizeof(s_ip), "%s", ap_ip);

    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.server_port = 80;
    c.ctrl_port = 32761;            /* not the default, which a sketch may use later */
    c.max_uri_handlers = 16;
    c.lru_purge_enable = true;      /* phones open sockets freely and leave them */
    c.stack_size = 6144;
    esp_err_t err = httpd_start(&s_http, &c);
    if (err != ESP_OK) {
        /* Taken, by the sketch's server once the sketch is running. httpd has
         * logged "error in listen" for it. */
        ESP_LOGI(TAG, "port 80 is taken; the portal goes on 8080");
        c.server_port = 8080;
        err = httpd_start(&s_http, &c);
    }
    if (err != ESP_OK) {
        s_http = NULL;
        return err;
    }
    if (c.server_port == 80) {
        snprintf(s_home, sizeof(s_home), "http://%s/", ap_ip);
    } else {
        snprintf(s_home, sizeof(s_home), "http://%s:%u/", ap_ip, (unsigned) c.server_port);
        if (sketch_server != NULL) {
            borrow(sketch_server);
        }
    }

    const httpd_uri_t routes[] = {
        { .uri = "/",        .method = HTTP_GET,  .handler = page },
        { .uri = "/scan",    .method = HTTP_GET,  .handler = scan },
        { .uri = "/connect", .method = HTTP_POST, .handler = connect_post },
        { .uri = "/status",  .method = HTTP_GET,  .handler = status_get },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(s_http, &routes[i]);
    }
    for (size_t i = 0; i < sizeof(PROBES) / sizeof(PROBES[0]); i++) {
        httpd_uri_t u = { .uri = PROBES[i], .method = HTTP_GET, .handler = to_page };
        httpd_register_uri_handler(s_http, &u);
    }
    httpd_register_err_handler(s_http, HTTPD_404_NOT_FOUND, not_found);

    s_dns_run = true;
    if (xTaskCreate(dns_task, "bb_portal_dns", 3072, NULL, 5, &s_dns_task) != pdPASS) {
        s_dns_run = false;
        ESP_LOGE(TAG, "dns task did not start; the portal has to be opened by address");
    }
    ESP_LOGI(TAG, "portal at %s", s_home);
    return ESP_OK;
}

const char *bb_portal_home(void)
{
    return s_home;
}

void bb_portal_stop(void)
{
    if (s_http != NULL) {
        httpd_stop(s_http);
        s_http = NULL;
    }
    for (size_t i = 0; i < s_nborrowed; i++) {
        httpd_unregister_uri_handler(s_borrowed, PROBES[i], HTTP_GET);
    }
    s_borrowed = NULL;
    s_nborrowed = 0;
    if (s_dns_run) {
        s_dns_run = false;
        /* The task closes its socket within its one-second receive timeout;
         * wait for it, so port 53 is free when this returns. */
        for (int i = 0; i < 30 && s_dns_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}
