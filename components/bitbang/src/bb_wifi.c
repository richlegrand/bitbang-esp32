/*
 * Wi-Fi on the owned path: the stored network, changing it from the settings
 * page, and provisioning a device that cannot get online.
 *
 * device-wifi.md in bitbang-docs is the design. Three things worth knowing
 * before reading the rest:
 *
 *   - Credentials are settings, wifi.ssid and wifi.pass, kept in NVS namespace
 *     bb_wifi by this file rather than by the settings component (no_save):
 *     a write only stages a value, and only a network that has been proved to
 *     work is ever stored. ESP-IDF's own copy is off (WIFI_STORAGE_RAM), so
 *     there is one place credentials live, not two that can disagree.
 *
 *   - "Works" means the signaling server is reachable from it -- a TCP
 *     connection to it on 443 -- not that it handed out an address. A network
 *     with a captive portal of its own, or no route out, gives an address and
 *     nothing else, and has to count as failing. The same test serves Apply
 *     and the portal; the portal runs before signaling exists, so it could not
 *     wait for `registered` anyway.
 *
 *   - The access point opens at boot, inside bitbang_init, and again whenever
 *     the network has been gone ap_after_ms after it. At boot the portal has
 *     port 80 to itself. After, the sketch's server holds port 80 on every
 *     interface, so the portal moves to 8080 and the phone's connectivity
 *     checks are answered by the sketch's server with a redirect to it
 *     (bb_portal_start).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "bitbang_identity.h"
#include "bitbang_protocol.h"
#include "bitbang_settings.h"
#include "bb_wifi.h"

static const char *TAG = "bb_wifi";

#define NVS_NS "bb_wifi"

/* How long a network gets to prove itself: associate, get an address, reach
 * the server. Long enough for a slow DHCP server, short enough that someone
 * watching the page isn't left wondering. */
#define TRY_MS          30000
#define REACH_MS        10000

/* While the access point is up, the station retries this often rather than at
 * once. Each attempt scans every channel and the access point has to follow
 * the station's channel, so a phone on the portal is dropped every time. */
#define AP_RETRY_MS     30000

/* After a success, the access point stays up until the phone has been told:
 * SEEN_GRACE_MS after the page's poll is answered "ok", long enough for the
 * reply to arrive and render. DONE_LINGER_MS caps it for a page that has
 * stopped polling -- closed, or the phone walked off. The cap alone was what
 * this did at first, and the sketch waited 30 s behind it every time. */
#define DONE_LINGER_MS  30000
#define SEEN_GRACE_MS   2000

#define B_GOT_IP  BIT0
#define B_ASSOC   BIT1
#define B_DISCONN BIT2
#define B_DONE    BIT3   /* the portal's network is stored: provisioning is over */
#define B_SEEN    BIT4   /* the page has been answered "ok" */

static struct {
    const bitbang_config_t *cfg;
    EventGroupHandle_t ev;
    SemaphoreHandle_t  mu;          /* the strings below */
    /* bb_wifi_scan's list, asked for by both the portal's server and the
       serial reader. Its own lock: a scan holds it for seconds. */
    SemaphoreHandle_t  scan_mu;
    esp_timer_handle_t retry;

    /* In force, and stored. */
    char ssid[BB_WIFI_SSID_MAX + 1];
    char pass[BB_WIFI_PASS_MAX + 1];

    /* Staged on the settings page, waiting for Apply. */
    char st_ssid[BB_WIFI_SSID_MAX + 1];
    char st_pass[BB_WIFI_PASS_MAX + 1];
    bool st_ssid_set, st_pass_set;

    /* Why the last Apply failed, or empty. wifi.result. */
    char result[48];

    /* A test owns the station: the event handler leaves reconnecting to it. */
    volatile bool testing;
    /* esp_restart is under way: the drop that follows is its own Wi-Fi
       stop, not something to report or retry. */
    volatile bool restarting;
    /* bb_wifi_renew dropped the station on purpose, until the new lease. */
    volatile bool renewing;
    volatile bool applying;
    volatile bool ap_up;

    /* The station is aimed at the build's network rather than the stored one,
     * which only happens while the stored one isn't connecting. See aim(). */
    volatile bool on_build;
    volatile uint8_t last_reason;

    char ap_ssid[33];
    char ap_ip[16];

    /* After boot: the sketch's server, which holds port 80 and so is where a
     * phone's connectivity checks have to be answered (bb_portal_start). */
    void *sketch_server;
    /* Booted and returned from bb_wifi_up: a drop from here on is an outage,
     * timed by `outage`, rather than the boot path's own wait. */
    volatile bool running;
    volatile bool provisioning;
    esp_timer_handle_t outage;

    /* The portal's try. */
    volatile bb_try_t try_state;
    const bb_wifi_reason_t *try_reason;
    char try_ssid[BB_WIFI_SSID_MAX + 1];
    char try_pass[BB_WIFI_PASS_MAX + 1];
} s;

static void lock(void)   { xSemaphoreTake(s.mu, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.mu); }

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* How long the network can be gone before the access point opens, at boot and
 * after it. */
static uint32_t ap_after_ms(void)
{
#if CONFIG_BITBANG_WIFI_AP_TEST
    return 30 * 1000;
#else
    return s.cfg->ap_after_ms ? s.cfg->ap_after_ms : 5 * 60 * 1000;
#endif
}

static void notify(bitbang_net_state_t st)
{
    if (s.cfg == NULL || s.cfg->on_net == NULL) {
        return;
    }
    bitbang_net_info_t info = {
        .ap_ssid = s.ap_up ? s.ap_ssid : NULL,
        .ap_ip   = s.ap_up ? s.ap_ip : NULL,
        .ap_url  = s.ap_up ? bb_portal_home() : NULL,
    };
    s.cfg->on_net(st, &info, s.cfg->observer_user);
}

/* -- the station -- */

static void set_sta(const char *ssid, const char *pass)
{
    /* Fixed fields, filled to the end by a maximum-length name or password and
     * then not NUL-terminated -- which the driver expects. Copied, not
     * strncpy'd, since a string is not what they are. */
    wifi_config_t wc = { 0 };
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));

    /* Pick the strongest access point, not the first one found.
     *
     * Zeroing the config leaves scan_method at WIFI_FAST_SCAN, which stops at
     * the first AP matching the SSID -- and it scans in channel order, so on
     * a network with more than one node the choice comes down to which
     * channel the weakest member happens to sit on.
     *
     * Measured: three nodes, one at 80% on channel 5 and two near 30% on
     * channel 1. The board took a channel 1 node at -81 dBm and stayed there,
     * delivering not one video frame -- every viewer stalled and was dropped
     * at the 5 s threshold, repeatedly, for half an hour. Nothing about the
     * board changed; only the scan order did.
     *
     * Mesh and extender networks are the normal case in a house, so a station
     * that attaches to whichever node answers first will eventually attach to
     * a bad one and stay there -- it does not roam. ALL_CHANNEL costs a
     * slower first connect, once per boot.
     *
     * This is why the network is worth owning at all: no sketch author sets
     * this, and nothing about the symptom points at it. */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

/*
 * The build's network, when it is a second choice: set, and not what is stored.
 *
 * Not only a first-boot seed. A board whose stored network stops working falls
 * back to it, so flashing a build with the right network is enough to recover
 * one -- without that, the stored network wins forever and the only way back
 * is erasing NVS, which takes the device's identity with it.
 */
static bool build_differs(void)
{
    return CONFIG_BITBANG_WIFI_SSID[0] != '\0' &&
           (strcmp(CONFIG_BITBANG_WIFI_SSID, s.ssid) != 0 ||
            strcmp(CONFIG_BITBANG_WIFI_PASSWORD, s.pass) != 0);
}

/* Point the station at the build's network or the stored one. */
static void aim(bool build)
{
    s.on_build = build && build_differs();
    if (s.on_build) {
        set_sta(CONFIG_BITBANG_WIFI_SSID, CONFIG_BITBANG_WIFI_PASSWORD);
    } else {
        set_sta(s.ssid, s.pass);
    }
}

/* Whether the station has anything to connect to. */
static bool aimed(void)
{
    return s.on_build || s.ssid[0];
}

static void retry_fired(void *arg)
{
    (void) arg;
    if (s.testing || !aimed()) {
        return;
    }
    /* With the access point up, each retry takes the other network, so both
     * keep being tried for as long as someone takes to reach the portal. */
    if (s.ssid[0] && build_differs()) {
        aim(!s.on_build);
    }
    esp_wifi_connect();
}

static void on_restart(void)
{
    s.restarting = true;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (aimed() && !s.testing) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(s.ev, B_ASSOC);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        s.last_reason = d->reason;
        xEventGroupClearBits(s.ev, B_GOT_IP | B_ASSOC);
        xEventGroupSetBits(s.ev, B_DISCONN);
        /* A test retries on its own terms, with nothing to aim at there is
         * nothing to retry, and a restart's drop is the restart. */
        if (s.testing || s.restarting || !aimed()) {
            return;
        }
        if (s.ap_up) {
            esp_timer_stop(s.retry);
            esp_timer_start_once(s.retry, (uint64_t) AP_RETRY_MS * 1000);
        } else if (s.renewing) {
            /* bb_wifi_renew's own drop: straight back, without an outage. */
            esp_wifi_connect();
        } else {
            ESP_LOGW(TAG, "wifi dropped (reason %u), retrying", d->reason);
            /* Timed from the first drop, not the latest: each retry fails
             * with a drop of its own, every 2.4 s. */
            if (s.running && !s.provisioning && !esp_timer_is_active(s.outage)) {
                esp_timer_start_once(s.outage, (uint64_t) ap_after_ms() * 1000);
            }
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        /* The DNS server with it: the one thing in the lease that can leave
         * a device online but unable to find the server. */
        esp_netif_dns_info_t dns = { 0 };
        if (esp_netif_get_dns_info(e->esp_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK
                && dns.ip.type == ESP_IPADDR_TYPE_V4 && dns.ip.u_addr.ip4.addr != 0) {
            ESP_LOGI(TAG, "got ip " IPSTR ", dns " IPSTR,
                     IP2STR(&e->ip_info.ip), IP2STR(&dns.ip.u_addr.ip4));
        } else {
            ESP_LOGW(TAG, "got ip " IPSTR ", but no DNS server with it", IP2STR(&e->ip_info.ip));
        }
        s.renewing = false;
        /* Lookups that failed while the station was down, as it is during
         * a rejoin, would otherwise count toward rejoining again right after
         * this fresh lease. */
        bitbang_protocol_dns_reset();
        esp_timer_stop(s.outage);
        xEventGroupSetBits(s.ev, B_GOT_IP);
    }
}

/* -- stored credentials -- */

static void load_stored(void)
{
    nvs_handle_t h;
#if CONFIG_BITBANG_WIFI_AP_TEST
    /* Only this namespace: the identity and settings survive. */
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "access point test build: stored network forgotten, "
                  "access point after 30 s");
#endif
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;     /* nothing stored yet: the ordinary first boot */
    }
    size_t n = sizeof(s.ssid);
    if (nvs_get_str(h, "ssid", s.ssid, &n) != ESP_OK) {
        s.ssid[0] = '\0';
    }
    n = sizeof(s.pass);
    if (nvs_get_str(h, "pass", s.pass, &n) != ESP_OK) {
        s.pass[0] = '\0';
    }
    nvs_close(h);
}

static esp_err_t store(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* A network that has proved itself: stored, and in force. Stored once it
 * works and not before, the rule the build's network, Apply and the portal
 * all keep. In force even if storing failed, which the caller reports. */
static esp_err_t commit_network(const char *ssid, const char *pass)
{
    esp_err_t err = store(ssid, pass);
    lock();
    snprintf(s.ssid, sizeof(s.ssid), "%s", ssid);
    snprintf(s.pass, sizeof(s.pass), "%s", pass);
    unlock();
    return err;
}

/* The build's network connected where the stored one did not, so it is the
 * stored one now. */
static void adopt_build(void)
{
    esp_err_t err = commit_network(CONFIG_BITBANG_WIFI_SSID, CONFIG_BITBANG_WIFI_PASSWORD);
    s.on_build = false;
    ESP_LOGI(TAG, "stored \"%s\" from the build%s", s.ssid,
             err == ESP_OK ? "" : " -- but could not save it");
}

/* -- proving a network -- */

/* Whether the signaling server answers a TCP connection from here. The same
 * host signaling dials, on the port wss uses. */
static bool server_reachable(int timeout_ms)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    if (getaddrinfo(CONFIG_BITBANG_SERVER, "443", &hints, &res) != 0 || res == NULL) {
        return false;
    }
    bool ok = false;
    for (struct addrinfo *ai = res; ai != NULL && !ok; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r == 0) {
            ok = true;
        } else if (errno == EINPROGRESS) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(fd, &w);
            struct timeval tv = { .tv_sec = timeout_ms / 1000,
                                  .tv_usec = (timeout_ms % 1000) * 1000 };
            if (select(fd + 1, NULL, &w, NULL, &tv) > 0) {
                int soerr = 0;
                socklen_t len = sizeof(soerr);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
                ok = (soerr == 0);
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    return ok;
}

/* Reasons that mean the access point heard us and refused the password. */
static bool refused_password(uint8_t r)
{
    return r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_AUTH_EXPIRE ||
           r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT;
}

/* How many refusals end a try early. Two, not one: a handshake can time out
 * on a weak link with the right password, and an access point can refuse the
 * first attempt and take the second. Measured, a wrong password ran all of
 * TRY_MS, eight refusals, and left the page waiting half a minute to be told
 * so.
 *
 * In all, not in a row. The network that measured it was two access points
 * under one name, and the driver moves between them on its own; a failure of
 * another kind from the second one (association, not the handshake) reset a
 * count in a row every time, and the try ran the full 30 s again. A right
 * password is not refused at all, so what comes between refusals does not
 * make them less of an answer. */
#define REFUSALS_MAX 2

/* Why a network didn't work: a code for a program to switch on (the serial
 * setup's events) and words someone can act on (the portal, the Device tab,
 * the log). One table, so the three never disagree. */
static const bb_wifi_reason_t R_AUTH        = { "auth",        "wrong password" };
static const bb_wifi_reason_t R_NO_AP       = { "no_ap",       "network not found" };
static const bb_wifi_reason_t R_SECURITY    = { "security",    "network found, but its security doesn't match" };
static const bb_wifi_reason_t R_FAILED      = { "failed",      "could not connect" };
static const bb_wifi_reason_t R_NO_IP       = { "no_ip",       "connected, but got no address" };
static const bb_wifi_reason_t R_UNREACHABLE = { "unreachable", "connected, but the server is unreachable" };

/* The reason a station gave up. */
static const bb_wifi_reason_t *reason_for(uint8_t r)
{
    if (refused_password(r)) {
        return &R_AUTH;
    }
    switch (r) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return &R_NO_AP;
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return &R_SECURITY;
    default:
        return &R_FAILED;
    }
}

static const char *reason_text(uint8_t r)
{
    return reason_for(r)->text;
}

/* Drop the station's network and let the disconnect event land, before
 * pointing it somewhere else. */
static void station_off(void)
{
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
}

/* Move the station to the build's network or the stored one (aim). */
static void switch_station(bool build)
{
    station_off();
    aim(build);
}

/*
 * Point the station at a network and see whether it works: associated, an
 * address, and the server reachable, within TRY_MS. NULL for yes, or the
 * reason for no.
 *
 * Leaves s.testing set and the station on the network it tried, either way:
 * the caller decides what to keep and what to go back to, and clears it.
 */
static const bb_wifi_reason_t *try_network(const char *ssid, const char *pass)
{
    s.testing = true;
    esp_timer_stop(s.retry);
    station_off();

    s.on_build = false;
    set_sta(ssid, pass);
    xEventGroupClearBits(s.ev, B_GOT_IP | B_ASSOC | B_DISCONN);
    s.last_reason = 0;
    bool associated = false;
    int refusals = 0;
    const int64_t deadline = now_ms() + TRY_MS;
    esp_wifi_connect();

    for (;;) {
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            break;
        }
        EventBits_t b = xEventGroupWaitBits(s.ev, B_GOT_IP | B_DISCONN, pdFALSE,
                                            pdFALSE, pdMS_TO_TICKS(left));
        if (xEventGroupGetBits(s.ev) & B_ASSOC) {
            associated = true;
        }
        if (b & B_GOT_IP) {
            left = deadline - now_ms();
            int reach = left < REACH_MS ? (left > 1000 ? (int) left : 1000) : REACH_MS;
            return server_reachable(reach) ? NULL : &R_UNREACHABLE;
        }
        if (b & B_DISCONN) {
            /* An access point can refuse the first attempt and take the
             * second; keep trying until the deadline, remembering why --
             * except a password refused REFUSALS_MAX times. */
            xEventGroupClearBits(s.ev, B_DISCONN);
            if (refused_password(s.last_reason)) {
                refusals++;
            }
            /* Each one, because the driver retries between them on its own
             * and the reasons are what decide when this stops. */
            ESP_LOGI(TAG, "try \"%s\": dropped, reason %u (%s), %d refused",
                     ssid, s.last_reason, reason_text(s.last_reason), refusals);
            if (refusals >= REFUSALS_MAX) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (now_ms() < deadline) {
                esp_wifi_connect();
            }
        }
    }
    if (associated && (xEventGroupGetBits(s.ev) & B_ASSOC)) {
        return &R_NO_IP;
    }
    /* Refused once and then something else: the refusal is the news. */
    if (refusals > 0) {
        return &R_AUTH;
    }
    return reason_for(s.last_reason);
}

/* Back to the stored network after a try that failed -- or to the build's,
 * when nothing is stored. */
static void back_to_stored(void)
{
    switch_station(s.ssid[0] == '\0');
    s.testing = false;
    if (aimed()) {
        esp_wifi_connect();
    }
}

/* -- Apply, from the settings page -- */

static void apply_task(void *arg)
{
    (void) arg;
    /* The reply to Apply goes out over the network about to change. Give it
     * time to arrive, or the page sees no answer and reports a failure that
     * wasn't -- the page's service worker answers it with a 500 of its own.
     *
     * 1.5 s, as OTA waits before it restarts, and for the same reason. It was
     * 500 ms, which was not enough beside video: the reply queues behind the
     * frames already in the SCTP buffer, and measured, it had not reached the
     * browser 440 ms after it was sent (srtt 141 ms, buffer full). A second
     * more is nothing against a switch that takes 15 to 30 s. */
    vTaskDelay(pdMS_TO_TICKS(1500));

    char ssid[BB_WIFI_SSID_MAX + 1], pass[BB_WIFI_PASS_MAX + 1];
    lock();
    snprintf(ssid, sizeof(ssid), "%s", s.st_ssid_set ? s.st_ssid : s.ssid);
    snprintf(pass, sizeof(pass), "%s", s.st_pass_set ? s.st_pass : s.pass);
    unlock();

    ESP_LOGI(TAG, "apply: trying \"%s\"", ssid);
    notify(BITBANG_NET_APPLYING);
    const bb_wifi_reason_t *why = try_network(ssid, pass);

    if (why == NULL) {
        esp_err_t err = commit_network(ssid, pass);
        lock();
        /* In force but not stored is worth saying: the next boot would go back
         * to the old network, and nothing else would explain why. */
        snprintf(s.result, sizeof(s.result), "%s",
                 err == ESP_OK ? "" : "connected, but could not save it");
        s.st_ssid_set = s.st_pass_set = false;
        s.applying = false;
        unlock();
        s.testing = false;
        ESP_LOGI(TAG, "apply: now on \"%s\"", ssid);
        notify(BITBANG_NET_CONNECTED);
    } else {
        lock();
        snprintf(s.result, sizeof(s.result), "%s", why->text);
        s.st_ssid_set = s.st_pass_set = false;
        s.applying = false;
        unlock();
        ESP_LOGW(TAG, "apply: \"%s\": %s; back to \"%s\"", ssid, why->text, s.ssid);
        back_to_stored();
        notify(BITBANG_NET_CONNECTING);
    }
    /* The outcome lands after Apply was answered, so no write moved the
     * revision for it. */
    bitbang_settings_touch();
    vTaskDelete(NULL);
}

/* -- the portal's try -- */

static void try_task(void *arg)
{
    (void) arg;
    const bb_wifi_reason_t *why = try_network(s.try_ssid, s.try_pass);
    if (why == NULL) {
        esp_err_t err = commit_network(s.try_ssid, s.try_pass);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "portal: on \"%s\" but could not store it: %s",
                     s.try_ssid, esp_err_to_name(err));
        }
        ESP_LOGI(TAG, "portal: \"%s\" works", s.try_ssid);
        s.try_state = BB_TRY_OK;
        /* B_DONE before testing goes false. In the other order the
         * provisioning loop can see an address with no test running, take it
         * for the stored network coming back, and close the access point
         * before the phone has seen that this worked. */
        xEventGroupSetBits(s.ev, B_DONE);
        s.testing = false;
    } else {
        ESP_LOGW(TAG, "portal: \"%s\": %s", s.try_ssid, why->text);
        s.try_reason = why;
        s.try_state = BB_TRY_FAILED;
        back_to_stored();
    }
    vTaskDelete(NULL);
}

esp_err_t bb_wifi_try(const char *ssid, const char *pass)
{
    if (s.try_state == BB_TRY_RUNNING || s.try_state == BB_TRY_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(s.try_ssid, sizeof(s.try_ssid), "%s", ssid);
    snprintf(s.try_pass, sizeof(s.try_pass), "%s", pass);
    s.try_reason = NULL;
    s.try_state = BB_TRY_RUNNING;
    if (xTaskCreate(try_task, "bb_wifi_try", 4096, NULL, 5, NULL) != pdPASS) {
        s.try_state = BB_TRY_IDLE;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bb_try_t bb_wifi_try_status(const bb_wifi_reason_t **reason, const char **ssid)
{
    if (reason) *reason = s.try_reason;
    if (ssid)   *ssid = s.try_ssid;
    return s.try_state;
}

void bb_wifi_renew(const char *why)
{
    /* Not while something else has the station: a test, the access point,
     * an apply, or a restart. */
    if (!s.running || s.testing || s.ap_up || s.applying || s.restarting
            || s.renewing || !aimed()) {
        return;
    }
    ESP_LOGW(TAG, "%s; rejoining for a fresh lease", why);
    s.renewing = true;
    esp_wifi_disconnect();      /* the drop's handler reconnects */
}

void bb_wifi_ok_seen(void)
{
    xEventGroupSetBits(s.ev, B_SEEN);
}

bool bb_wifi_provisioning(void)
{
    return s.ap_up;
}

int bb_wifi_scan(bb_wifi_net_t *out, int max)
{
    static bb_wifi_net_t cached[16];
    static int  ncached;
    static wifi_ap_record_t recs[24];   /* static: 2 KB is too much for a handler's stack */

    /* The serial setup is listening a moment before Wi-Fi is up. */
    if (s.scan_mu == NULL) {
        return 0;
    }
    xSemaphoreTake(s.scan_mu, portMAX_DELAY);
    if (!s.testing) {
        wifi_scan_config_t sc = { 0 };
        esp_err_t err = esp_wifi_scan_start(&sc, true);
        if (err == ESP_ERR_WIFI_STATE && s.ap_up) {
            /* The station is mid-attempt at the stored network, and the driver
             * won't scan until it ends. The page then got an empty list and
             * came up asking for a typed name, whenever it loaded during one.
             * With the access point up the station only retries every
             * AP_RETRY_MS anyway; ending this attempt costs nothing, and the
             * drop it causes schedules the next. */
            station_off();
            err = esp_wifi_scan_start(&sc, true);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "scan: %s; sending the last list (%d)", esp_err_to_name(err), ncached);
        } else {
            uint16_t n = sizeof(recs) / sizeof(recs[0]);
            if (esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
                /* Strongest first, then the first of each name: a mesh
                 * answers once per node. */
                for (int i = 1; i < n; i++) {
                    for (int j = i; j > 0 && recs[j].rssi > recs[j - 1].rssi; j--) {
                        wifi_ap_record_t t = recs[j];
                        recs[j] = recs[j - 1];
                        recs[j - 1] = t;
                    }
                }
                ncached = 0;
                for (int i = 0; i < n && ncached < 16; i++) {
                    const char *name = (const char *) recs[i].ssid;
                    if (name[0] == '\0') {
                        continue;   /* hidden */
                    }
                    bool dup = false;
                    for (int k = 0; k < ncached && !dup; k++) {
                        dup = strcmp(cached[k].ssid, name) == 0;
                    }
                    if (!dup) {
                        bb_wifi_net_t *c = &cached[ncached++];
                        snprintf(c->ssid, sizeof(c->ssid), "%s", name);
                        c->rssi = recs[i].rssi;
                        c->auth = (uint8_t) recs[i].authmode;
                    }
                }
            }
        }
    }
    int count = ncached < max ? ncached : max;
    memcpy(out, cached, (size_t) count * sizeof(out[0]));
    xSemaphoreGive(s.scan_mu);
    return count;
}

/* -- provisioning -- */

static void provision(void)
{
    if (s.cfg->ap_ssid != NULL) {
        snprintf(s.ap_ssid, sizeof(s.ap_ssid), "%s", s.cfg->ap_ssid);
    } else {
        snprintf(s.ap_ssid, sizeof(s.ap_ssid), "bitbang-%.4s", bitbang_identity_uid());
    }
    const char *pw = s.cfg->ap_password;

    wifi_config_t ap = { 0 };
    /* 32 bytes and a length, not a C string: a 32-character name fills it. */
    size_t sl = strnlen(s.ap_ssid, sizeof(ap.ap.ssid));
    memcpy(ap.ap.ssid, s.ap_ssid, sl);
    ap.ap.ssid_len = sl;
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    if (pw != NULL && pw[0] != '\0') {
        snprintf((char *) ap.ap.password, sizeof(ap.ap.password), "%s", pw);
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }

    /* Access point and station together: the station keeps trying the stored
     * network, and whichever succeeds first ends this. */
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    s.ap_up = true;

    esp_netif_ip_info_t ipi;
    esp_netif_t *apif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (apif != NULL && esp_netif_get_ip_info(apif, &ipi) == ESP_OK) {
        snprintf(s.ap_ip, sizeof(s.ap_ip), IPSTR, IP2STR(&ipi.ip));
    } else {
        snprintf(s.ap_ip, sizeof(s.ap_ip), "192.168.4.1");
    }

    /* Left over from an earlier time the access point was up, this boot. */
    xEventGroupClearBits(s.ev, B_DONE | B_SEEN);
    s.try_state = BB_TRY_IDLE;

    esp_err_t err = bb_portal_start(s.ap_ip, s.sketch_server);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "portal did not start: %s -- the access point is up, but "
                      "nothing will answer a phone on it", esp_err_to_name(err));
    }
    ESP_LOGW(TAG, "provisioning: join Wi-Fi \"%s\"%s and open %s",
             s.ap_ssid, pw && pw[0] ? " (password set by the firmware)" : "", bb_portal_home());
    notify(BITBANG_NET_PROVISIONING);

    for (;;) {
        EventBits_t b = xEventGroupWaitBits(s.ev, B_GOT_IP | B_DONE, pdFALSE,
                                            pdFALSE, portMAX_DELAY);
        if (b & B_DONE) {
            /* The portal's network works and is stored. Leave the access point
             * up until the phone has been told. */
            if (xEventGroupWaitBits(s.ev, B_SEEN, pdFALSE, pdTRUE,
                                    pdMS_TO_TICKS(DONE_LINGER_MS)) & B_SEEN) {
                vTaskDelay(pdMS_TO_TICKS(SEEN_GRACE_MS));
            }
            break;
        }
        if ((b & B_GOT_IP) && !s.testing) {
            if (s.on_build) {
                adopt_build();
            }
            ESP_LOGI(TAG, "provisioning: \"%s\" came back by itself", s.ssid);
            break;
        }
        /* An address mid-try belongs to the try, which ends in B_DONE or in
         * going back to the stored network; don't spin while it decides. */
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    bb_portal_stop();
    esp_timer_stop(s.retry);
    esp_wifi_set_mode(WIFI_MODE_STA);
    s.ap_up = false;
    /* Back to the stored network, if a failed try left the station idle. */
    if (!(xEventGroupGetBits(s.ev) & B_GOT_IP) && s.ssid[0]) {
        esp_wifi_connect();
        xEventGroupWaitBits(s.ev, B_GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
    }
}

/* The network went away after boot and hasn't come back in ap_after_ms: the
 * same access point and portal as boot, in a task of its own, because the
 * sketch is running and nothing it does should wait on this. */
static void outage_task(void *arg)
{
    (void) arg;
    provision();
    notify(BITBANG_NET_CONNECTED);
    s.provisioning = false;
    vTaskDelete(NULL);
}

static void outage_fired(void *arg)
{
    (void) arg;
    /* An Apply owns the station and ends on a network of its own choosing;
     * the next drop after it starts the clock again. */
    if (s.testing || s.ap_up || (xEventGroupGetBits(s.ev) & B_GOT_IP)) {
        return;
    }
    ESP_LOGW(TAG, "\"%s\" has been gone %u s (%s); opening an access point",
             s.ssid, (unsigned) (ap_after_ms() / 1000), reason_text(s.last_reason));
    s.provisioning = true;
    if (xTaskCreate(outage_task, "bb_wifi_ap", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the access point task; still retrying \"%s\"", s.ssid);
        s.provisioning = false;
    }
}

void bb_wifi_set_sketch_server(void *server)
{
    s.sketch_server = server;
}

esp_err_t bb_wifi_up(const bitbang_config_t *cfg)
{
    s.cfg = cfg;
    /* Each only if missing: a bitbang_init that failed here for memory can
     * be called again, and must not leave the first attempt's behind. */
    if (s.ev == NULL) {
        s.ev = xEventGroupCreate();
    }
    if (s.mu == NULL) {
        s.mu = xSemaphoreCreateMutex();
    }
    if (s.scan_mu == NULL) {
        s.scan_mu = xSemaphoreCreateMutex();
    }
    if (s.ev == NULL || s.mu == NULL || s.scan_mu == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (s.retry == NULL) {
        const esp_timer_create_args_t ta = { .callback = retry_fired, .name = "bb_wifi_retry" };
        esp_err_t err = esp_timer_create(&ta, &s.retry);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (s.outage == NULL) {
        const esp_timer_create_args_t to = { .callback = outage_fired, .name = "bb_wifi_outage" };
        esp_err_t err = esp_timer_create(&to, &s.outage);
        if (err != ESP_OK) {
            return err;
        }
    }

    ESP_ERROR_CHECK(esp_netif_init());
    /* The app may have made the default loop already, which is fine: any
     * default loop will do. */
    esp_err_t loop = esp_event_loop_create_default();
    if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(loop);
    }
    esp_netif_create_default_wifi_sta();
    /* Created now and used only if provisioning: an access point's netif
     * starts its DHCP server only when the access point starts. */
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    /* Settings are where credentials live. ESP-IDF's default is to keep its own
     * copy in nvs.net80211 too, which would disagree with bb_wifi the first
     * time either changed. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
    /* After the default STA netif registered esp_wifi_stop, so this runs
     * before it: esp_restart calls the newest first. */
    esp_register_shutdown_handler(on_restart);

    /* Stored first, then the build's, then the access point. */
    load_stored();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    aim(s.ssid[0] == '\0');
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Keep the radio awake. The default sleeps between DTIM beacons and the
     * access point holds inbound traffic until it wakes -- on a 100 ms beacon
     * at DTIM 3 that is a 300 ms gap in everything arriving, acknowledgements
     * included. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (aimed()) {
        uint32_t wait = ap_after_ms();
        const int64_t until = now_ms() + wait;
        /* Both networks, a turn each, for the whole wait rather than one try
         * apiece. After a power cut the router is often still booting when the
         * board is up, and a single try would give up on the stored network
         * for the build's -- and store that over it -- because of a router
         * that was 90 s from answering. */
        const bool both = s.ssid[0] && build_differs();
        notify(BITBANG_NET_CONNECTING);
        for (;;) {
            ESP_LOGI(TAG, "connecting to \"%s\"%s",
                     s.on_build ? CONFIG_BITBANG_WIFI_SSID : s.ssid,
                     s.on_build ? " (the build's)" : "");
            int64_t left = until - now_ms();
            if (both && left > TRY_MS) {
                left = TRY_MS;
            }
            /* Connected means an address, as it always has here, and not the
             * server reachable that Apply asks for. Apply has a working
             * network to go back to; here a server that is down would fail
             * both networks, and five minutes later every device would be in
             * provisioning over an outage that wasn't theirs. */
            EventBits_t b = xEventGroupWaitBits(s.ev, B_GOT_IP, pdFALSE, pdTRUE,
                                                pdMS_TO_TICKS(left > 0 ? left : 0));
            if (b & B_GOT_IP) {
                if (s.on_build) {
                    adopt_build();
                }
                notify(BITBANG_NET_CONNECTED);
                s.running = true;
                return ESP_OK;
            }
            if (!both || now_ms() >= until) {
                break;
            }
            ESP_LOGW(TAG, "\"%s\": %s; trying \"%s\"",
                     s.on_build ? CONFIG_BITBANG_WIFI_SSID : s.ssid,
                     reason_text(s.last_reason),
                     s.on_build ? s.ssid : CONFIG_BITBANG_WIFI_SSID);
            /* The handler reconnects on a drop; hold it off while the station
             * changes networks, as a test does. */
            s.testing = true;
            switch_station(!s.on_build);
            s.testing = false;
            esp_wifi_connect();
        }
        if (both) {
            ESP_LOGW(TAG, "neither \"%s\" nor \"%s\" has answered in %u s (%s); "
                          "opening an access point", s.ssid, CONFIG_BITBANG_WIFI_SSID,
                     (unsigned) (wait / 1000), reason_text(s.last_reason));
        } else {
            ESP_LOGW(TAG, "\"%s\" hasn't answered in %u s (%s); opening an access point",
                     s.on_build ? CONFIG_BITBANG_WIFI_SSID : s.ssid,
                     (unsigned) (wait / 1000), reason_text(s.last_reason));
        }
    } else {
        ESP_LOGW(TAG, "no Wi-Fi network stored; opening an access point");
    }

    provision();
    notify(BITBANG_NET_CONNECTED);
    s.running = true;
    return ESP_OK;
}

/* -- the settings -- */

static bool all_hex(const char *v)
{
    for (; *v; v++) {
        if (!((*v >= '0' && *v <= '9') || (*v >= 'a' && *v <= 'f') ||
              (*v >= 'A' && *v <= 'F'))) {
            return false;
        }
    }
    return true;
}

#define BB_STR_(x) #x
#define BB_STR(x)  BB_STR_(x)

bool bb_wifi_check(const char *ssid, const char *pass, const char **why)
{
    const char *bad = NULL;
    if (ssid != NULL) {
        size_t len = strlen(ssid);
        if (len == 0) {
            bad = "choose a network";
        } else if (len > BB_WIFI_SSID_MAX) {
            bad = "a network name is at most " BB_STR(BB_WIFI_SSID_MAX) " characters";
        }
    }
    if (bad == NULL && pass != NULL) {
        /* WPA2 takes a passphrase of 8 to 63 characters, or the key itself
         * as 64 hex digits; empty is an open network. */
        size_t len = strlen(pass);
        if (!(len == 0 || (len >= 8 && len <= 63) || (len == 64 && all_hex(pass)))) {
            bad = "a Wi-Fi password is 8 to 63 characters, or none for an open network";
        }
    }
    if (why != NULL) {
        *why = bad;
    }
    return bad == NULL;
}

static const char *ssid_get(void)     { return s.ssid; }
static const char *ssid_pending(void) { return s.st_ssid_set ? s.st_ssid : NULL; }
static const char *pass_get(void)     { return s.pass; }
static const char *pass_pending(void) { return s.st_pass_set ? s.st_pass : NULL; }
static const char *result_get(void)   { return s.result; }

static esp_err_t ssid_set(const char *v, char *err, size_t n)
{
    const char *why;
    if (!bb_wifi_check(v, NULL, &why)) {
        snprintf(err, n, "%s", why);
        return ESP_ERR_INVALID_ARG;
    }
    if (s.applying) {
        snprintf(err, n, "a change is being applied; try again in a moment");
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    /* Staging what is already in force is nothing waiting. */
    s.st_ssid_set = strcmp(v, s.ssid) != 0;
    snprintf(s.st_ssid, sizeof(s.st_ssid), "%s", v);
    unlock();
    return ESP_OK;
}

static esp_err_t pass_set(const char *v, char *err, size_t n)
{
    const char *why;
    if (!bb_wifi_check(NULL, v, &why)) {
        snprintf(err, n, "%s", why);
        return ESP_ERR_INVALID_ARG;
    }
    if (s.applying) {
        snprintf(err, n, "a change is being applied; try again in a moment");
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    s.st_pass_set = strcmp(v, s.pass) != 0;
    snprintf(s.st_pass, sizeof(s.st_pass), "%s", v);
    unlock();
    return ESP_OK;
}

static esp_err_t apply_run(char *err, size_t n)
{
    if (s.applying) {
        snprintf(err, n, "a change is already being applied");
        return ESP_ERR_INVALID_STATE;
    }
    /* Nothing staged is a reconnect: apply_task falls back on the current
     * network, so the station drops and rejoins it. That is how a link that
     * has gone bad is reset without a reboot -- an S3-EYE went from 400 KB/s
     * to under 100 after 13 hours on one association, with the signal at
     * -41 dBm and pings to it swinging from 2 to 538 ms, and a reboot fixed
     * it. Refusing here left no way to try anything less. */
    s.applying = true;
    s.result[0] = '\0';
    if (xTaskCreate(apply_task, "bb_wifi_apply", 4096, NULL, 5, NULL) != pdPASS) {
        s.applying = false;
        snprintf(err, n, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    /* No invalidate. The reply carries busy itself (apply_refine, asked after
     * this returns), and a reload it asked for went out 500 ms before the
     * device left the network -- so it always failed, as a 504 under the
     * panel that stayed there. */
    return ESP_OK;
}

static void apply_refine(bitbang_setting_view_t *v)
{
    /* Not greyed while nothing is staged: then it reconnects to the current
     * network. The password is staged by the field losing focus -- to this
     * button, on the press that clicks it -- so a greyed Apply ignored the
     * very click that typing a password and pressing it produces, and took a
     * second one. */
    if (s.applying) {
        v->busy = true;
        v->why = "applying";
    }
}

static void result_refine(bitbang_setting_view_t *v)
{
    if (s.result[0] == '\0') {
        v->visible = false;
    }
}

/* The owner's, seen and changed: which network a board is told to join, and
 * how, is nobody else's business (BB_ACCESS_WIFI, device-access.md). What it
 * is connected to now is on every link's Device tab (builtins.c). */
#define WIFI_ONLY .access = BB_ACCESS_WIFI, .see = BB_ACCESS_WIFI

static const bitbang_setting_t WIFI[] = {
    {
        .key = "wifi.ssid", .type = BITBANG_SETTING_STR, .group = "Device",
        WIFI_ONLY,
        .section = "Wi-Fi", .name = "Network", .maxlen = BB_WIFI_SSID_MAX,
        .hint = "Takes effect when you Apply. A network that can't reach the "
                "server is abandoned for this one.",
        /* This file stores it, and only once a network has worked. */
        .no_save = true,
        .get_str = ssid_get, .set_str = ssid_set, .get_pending_str = ssid_pending,
    },
    {
        .key = "wifi.pass", .type = BITBANG_SETTING_STR, .group = "Device",
        WIFI_ONLY,
        .section = "Wi-Fi", .name = "Password", .maxlen = BB_WIFI_PASS_MAX,
        .secret = true, .no_save = true,
        .get_str = pass_get, .set_str = pass_set, .get_pending_str = pass_pending,
    },
    {
        .key = "wifi.apply", .type = BITBANG_SETTING_ACTION, .group = "Device",
        WIFI_ONLY,
        .section = "Wi-Fi", .name = "Apply and reconnect",
        .hint = "With nothing changed, reconnects to the current network.",
        .confirm = "Click Yes to reconnect, to the new network if you changed it. "
                   "If the device is unable to connect, it will reestablish "
                   "the existing connection after 30s.",
        .run = apply_run, .refine = apply_refine,
    },
    {
        .key = "wifi.result", .type = BITBANG_SETTING_STR, .group = "Device",
        WIFI_ONLY,
        .section = "Wi-Fi", .name = "Last change",
        /* Set when an Apply fails, seconds after it was answered. */
        .readonly = true, .live = true,
        .get_str = result_get, .refine = result_refine,
    },
};

esp_err_t bb_wifi_register_settings(void)
{
    return bitbang_settings_register_component(WIFI, sizeof(WIFI) / sizeof(WIFI[0]),
                                               BITBANG_SETTINGS_INIT_AS_FOUND);
}
