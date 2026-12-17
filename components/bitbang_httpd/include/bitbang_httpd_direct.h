#pragma once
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

/* Adds a response header to a SWSP SYN's headers object, turning a repeated
 * name (Set-Cookie, say) into an array of its values. Shared by both bridge
 * modes. */
void bitbang_httpd_add_header(cJSON *headers, const char *name, const char *value);
