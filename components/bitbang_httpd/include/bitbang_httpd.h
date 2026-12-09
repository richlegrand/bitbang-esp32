/*
 * Bridge between BitBang's SWSP streams and an ordinary esp_http_server
 * running on loopback.
 *
 * The point is that the user's HTTP program is not modified at all. It calls
 * httpd_start() and registers handlers exactly as it would for Wi-Fi; this
 * bridge turns each inbound SWSP stream into a real HTTP request against
 * 127.0.0.1 and turns the response back into SWSP frames.
 *
 * Reusing esp_http_server rather than reimplementing its API means request
 * parsing, URI matching, wildcards, chunked encoding, and the WebSocket
 * upgrade all keep working, because they are the same code that works today.
 * It also means the program's concurrency behaves exactly as it does over
 * Wi-Fi -- a handler that blocks still blocks its own server and nothing
 * else, and a program that starts two servers still gets two.
 *
 * The cost is a copy of every byte through lwIP loopback. Measure before
 * trading it for something cleverer.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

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
 * is the settings or console page.
 *
 * That last one exists because the alternative was not starting this component
 * at all, and this component is what answers the reserved paths -- so a device
 * with no pages of its own lost its settings page as the price of not bridging
 * to a server it did not have. */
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

/* Finds one of a component's browser files by name: its stored bytes, its
 * Content-Type, and whether the bytes are gzipped. web_embed.py generates one
 * per bitbang_embed_web call, as <prefix>_web_find. */
typedef bool (*bitbang_httpd_web_fn)(const char *name, size_t name_len,
                                     const uint8_t **data, size_t *data_len,
                                     const char **type, bool *gzipped);

/* Serve a component's browser files: GET /__bitbang__/<name>, and each
 * meta-page -- a slash, a star and <page>, as in the settings page's path --
 * as <page>.html, with Content-Encoding: gzip where stored so. `build` is the
 * table's build id (<component>_web_build); the device's UI build, sent in
 * ready, is made from all of them, so a change to any file changes it and
 * browsers fetch the files again.
 *
 * Internal: called by bitbang_start for each component in the build, before
 * the bridge starts. */
esp_err_t bitbang_httpd_add_web(bitbang_httpd_web_fn find, const char *build);

/* Start the worker pool. Call once, after the local server is listening. */
esp_err_t bitbang_httpd_bridge_start(const bitbang_httpd_config_t *cfg);

/* Hand one SWSP frame to the bridge. Returns 0 if the bridge took it.
 *
 * Runs on the data-channel task, so it only ever parks work on a queue --
 * the HTTP request itself happens on a worker, because esp_http_client
 * blocks and a streaming response never finishes on its own. */
int bitbang_httpd_on_frame(const char *peer_id, void *dc, uint32_t stream,
                           uint16_t flags, const uint8_t *payload, size_t len);

/* Drop any streams belonging to a peer that has gone away. */
void bitbang_httpd_forget_peer(const char *peer_id);

/* Updates live in bitbang_ota.h -- BITBANG_OTA_PATH and bitbang_ota_active().
 *
 * This component serves that path, the way it serves the settings and console
 * paths, but it does not own what happens there. An application that stands
 * down during an update was including this header to read a bool about
 * firmware, which said nothing true about either module.
 *
 * The path is reserved like the rest of /__bitbang/: a sketch that registered
 * it would otherwise shadow the only way to fix that sketch remotely. */
