/*
 * Bridge between BitBang's SWSP streams and an ordinary esp_http_server.
 *
 * The point is that the user's HTTP program is not modified at all. It calls
 * httpd_start() and registers handlers exactly as it would for Wi-Fi; this
 * bridge turns each inbound SWSP stream into an HTTP request to that server
 * and turns the response back into SWSP frames, by one of the modes below.
 *
 * Reusing esp_http_server rather than reimplementing its API means request
 * parsing, URI matching, wildcards and chunked encoding all keep working,
 * because they are the same code that works today. It also means the
 * program's concurrency behaves as it does over Wi-Fi -- a handler that
 * blocks still blocks its own server and nothing else.
 *
 * In every mode the bridge also answers /__bitbang/ itself: settings, the
 * console, updates, and the device's own browser files. A sketch's handler
 * cannot shadow those paths, which are the only way to fix a sketch remotely.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bitbang_web.h"

/* How a request reaches the local server.
 *
 * DIRECT injects it straight into esp_http_server with no socket: no
 * ~250ms Nagle stall per request and no ~350KB/s loopback ceiling.
 *
 * LOOPBACK connects to host:port over TCP. Slower, but the descriptor the
 * app sees is a real socket, so code that calls send() or recv() on
 * httpd_req_to_sockfd() still works. Use it for an app that needs that;
 * the symptom otherwise is ENOTSOCK on its first write.
 *
 * RESERVED_ONLY has nothing behind it. The /__bitbang/ paths are served as in
 * any other mode, and everything else gets a 404 rather than being carried
 * somewhere there is no server listening. For a device whose whole interface
 * is the settings or console page: this component is what answers the reserved
 * paths, so it runs even with nothing to bridge to. */
typedef enum {
    BITBANG_HTTPD_DIRECT = 0,
    BITBANG_HTTPD_LOOPBACK,
    BITBANG_HTTPD_RESERVED_ONLY,
} bitbang_httpd_mode_t;

typedef struct {
    bitbang_httpd_mode_t mode;
    void       *server;      /* httpd_handle_t; required for DIRECT */
    const char *host;        /* where the user's server listens; "127.0.0.1" */
    uint16_t    port;        /* and on what port; 80 */
    /* Concurrent bridged requests. 0 takes the default, which follows the
     * mode: a LOOPBACK worker is held for the life of a streaming response,
     * a DIRECT one only while a request body arrives. */
    uint8_t     workers;
    uint32_t    worker_stack;/* bytes, 0 for the default */
} bitbang_httpd_config_t;

/* Serve a component's browser files: GET /__bitbang__/<name>, and each
 * meta-page -- a slash, a star and <page>, as in the settings page's path --
 * as <page>.html, with Content-Encoding: gzip where stored so. `build` is the
 * table's build id (<component>_web_build); the device's UI build, sent in
 * ready, is made from all of them, so a change to any file changes it and
 * browsers fetch the files again.
 *
 * Internal: called by bitbang_start for each component in the build, before
 * the bridge starts. */
esp_err_t bitbang_httpd_add_web(bitbang_web_fn find, const char *build);

/* Start the worker pool. Call once, after the local server is listening. */
esp_err_t bitbang_httpd_bridge_start(const bitbang_httpd_config_t *cfg);

/* Hand one SWSP frame to the bridge. Returns 0 if the bridge took it.
 *
 * Runs on the data-channel task, so it only ever parks work on a queue --
 * the request itself happens on a worker, which may wait for a body, write
 * flash for an update, or in LOOPBACK block in esp_http_client for the life
 * of a streaming response. */
int bitbang_httpd_on_frame(const char *peer_id, void *dc, uint32_t stream,
                           uint16_t flags, const uint8_t *payload, size_t len);

/* Drop any streams belonging to a peer that has gone away. */
void bitbang_httpd_forget_peer(const char *peer_id);
