/* What the radio and the IP stack can do, with nothing else in the way.
 *
 * The SCTP benchmark tops out around 180 KB/s, which works out to roughly
 * 5.9 ms of send time per 1100-byte SCTP packet. Hardware AES on 1100 bytes
 * costs tens of microseconds, so the ceiling is not encryption -- but the
 * measurement cannot say whether the rest is CPU spent in usrsctp and mbedTLS
 * or simply the cost of getting a packet onto the air.
 *
 * This blasts plain UDP datagrams at the same sizes to a host on the LAN.
 * Whatever it reaches is the ceiling everything else sits underneath, and the
 * gap between it and 180 KB/s is what the protocol stack costs.
 *
 * Run examples/bitbang_bench/udp_sink.py on the target host to receive.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"

#include "udp_bench.h"

#ifndef CONFIG_BITBANG_BENCH_WIFI_PS_OFF
#define CONFIG_BITBANG_BENCH_WIFI_PS_OFF 0
#endif

static const char *TAG = "udp";

/* 1100 matches SCTP_MTU, which is the size the real transport actually puts
 * on the wire; 1472 is the largest datagram that still fits one Ethernet
 * frame. Above that the IP layer fragments, which is worth seeing rather than
 * avoiding -- SCTP does its own fragmenting for exactly this reason. */
static const size_t k_sizes[] = {1024, 1100, 1472, 2048, 4096, 8192};
#define N_SIZES (sizeof(k_sizes) / sizeof(k_sizes[0]))

#define SECONDS_PER_SIZE 5

static void sweep(const char *host, uint16_t port, const char *label)
{
    if (host == NULL || host[0] == '\0') {
        return;
    }

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        ESP_LOGE(TAG, "socket: %d", errno);
        return;
    }

    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
    };
    if (inet_pton(AF_INET, host, &dst.sin_addr) != 1) {
        ESP_LOGE(TAG, "bad address '%s'", host);
        close(s);
        return;
    }

    uint8_t *buf = malloc(k_sizes[N_SIZES - 1]);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no memory");
        close(s);
        return;
    }
    memset(buf, 0xa5, k_sizes[N_SIZES - 1]);

    ESP_LOGW(TAG, "blasting to %s:%u, power save %s -- run udp_sink.py there",
             host, (unsigned) port, label);

    uint32_t seq = 0;
    for (size_t i = 0; i < N_SIZES; i++) {
        size_t size = k_sizes[i];
        uint64_t sent = 0, packets = 0, refused = 0;
        int64_t t0 = esp_timer_get_time();
        int64_t deadline = t0 + (int64_t) SECONDS_PER_SIZE * 1000000;

        while (esp_timer_get_time() < deadline) {
            buf[0] = seq & 0xff;
            buf[1] = (seq >> 8) & 0xff;
            buf[2] = (seq >> 16) & 0xff;
            buf[3] = (seq >> 24) & 0xff;
            seq++;

            int rc = sendto(s, buf, size, 0, (struct sockaddr *) &dst, sizeof(dst));
            if (rc < 0) {
                /* ENOMEM here is the stack refusing work, which is itself a
                 * result: it means the radio, not the CPU, is the limit. */
                refused++;
                vTaskDelay(1);
                continue;
            }
            sent += size;
            packets++;
        }

        double secs = (esp_timer_get_time() - t0) / 1e6;
        ESP_LOGW(TAG, "ps %s: %5u B x %5llu = %6.0f KB/s, %5.0f pkt/s, %llu refused",
                 label, (unsigned) size, (unsigned long long) packets,
                 sent / 1024.0 / secs, packets / secs,
                 (unsigned long long) refused);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGW(TAG, "%s sweep done, %u datagrams", label, (unsigned) seq);
    free(buf);
    close(s);
}

/* Both power-save states in one flash: the second sweep is the only thing
 * that differs from the first, so anything between them is what sleeping
 * between beacons costs. */
void bitbang_udp_bench_run(const char *host, uint16_t port)
{
    if (host == NULL || host[0] == '\0') {
        return;
    }

    wifi_ps_type_t was = WIFI_PS_MIN_MODEM;
    esp_wifi_get_ps(&was);
    ESP_LOGW(TAG, "starting power save mode: %d", (int) was);

    sweep(host, port, "on");

    esp_wifi_set_ps(WIFI_PS_NONE);
    vTaskDelay(pdMS_TO_TICKS(500));
    sweep(host, port, "off");

    /* Leave it as configured, so the SCTP run that follows is deliberate
     * rather than inheriting whatever this left behind. */
#if CONFIG_BITBANG_BENCH_WIFI_PS_OFF
    esp_wifi_set_ps(WIFI_PS_NONE);
#else
    esp_wifi_set_ps(was);
#endif
}

void bitbang_wifi_power_save_off(void)
{
    /* IDF defaults a station to WIFI_PS_MIN_MODEM, which sleeps between
     * beacons. Nothing here had ever set it, so every number measured so far
     * includes whatever that costs. */
    esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGW(TAG, "wifi power save disabled: %s", esp_err_to_name(err));
}
