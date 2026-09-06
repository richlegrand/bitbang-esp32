#pragma once
#include <stdint.h>

/* Blast UDP datagrams at a host on the LAN and report what the radio managed.
 * No-op when host is NULL or empty. */
void bitbang_udp_bench_run(const char *host, uint16_t port);

/* Turn off station power save. */
void bitbang_wifi_power_save_off(void);
