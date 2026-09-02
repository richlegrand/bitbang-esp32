#pragma once
#include "esp_err.h"
#include "esp_http_server.h"

/* Times the loopback path: fixed cost per request, and throughput. Run at
 * boot it measures the path in isolation; run from /bench during a live
 * session it measures the same path under real contention. */
void loopback_bench_run(void);

/* Adds GET /bench to an existing server, so the measurement can be taken
 * from the browser while a session is up. */
esp_err_t loopback_bench_register(httpd_handle_t server);
