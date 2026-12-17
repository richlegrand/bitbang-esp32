#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "cJSON.h"

/* Injects requests straight into an esp_http_server instance, with no
 * socket and no loopback. See the notes at the top of the .c file for what
 * this covers and what it does not. */
esp_err_t bitbang_httpd_direct_init(httpd_handle_t server);

int bitbang_httpd_direct_submit(const char *peer_id, void *dc, uint32_t stream,
                                const char *method, const char *path,
                                const cJSON *headers,
                                const uint8_t *body, size_t body_len,
                                int64_t t0);

/* -- shared by both bridge modes -- */

/* Adds a response header to a SWSP SYN's headers object, turning a repeated
 * name (Set-Cookie, say) into an array of its values. */
void bitbang_httpd_add_header(cJSON *headers, const char *name, const char *value);

/* A response header that describes the connection to the local server rather
 * than the response -- Transfer-Encoding, Connection, Keep-Alive -- and so
 * never reaches the browser. */
bool bitbang_httpd_hop_by_hop(const char *name);

/* A request header the bridge writes itself rather than taking from the
 * browser: Host, Connection, Content-Length. */
bool bitbang_httpd_skip_request_header(const char *name);

/* Sends the SWSP response SYN, {"status":..., "headers":{...}}. Takes
 * `headers`, which may be NULL for none. 0 when it went out. */
int bitbang_httpd_send_head(const char *peer_id, void *dc, uint32_t stream,
                            int status, cJSON *headers);
