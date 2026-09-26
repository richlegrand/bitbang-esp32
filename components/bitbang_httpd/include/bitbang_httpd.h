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
 * the symptom otherwise is ENOTSOCK on its first write. */
typedef enum {
    BITBANG_HTTPD_DIRECT = 0,
    BITBANG_HTTPD_LOOPBACK,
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

/* POST a firmware image here to update the device.
 *
 * Reserved like the rest of /__bitbang/: a sketch that registered this path
 * would otherwise shadow the only way to fix that sketch remotely. */
#define BITBANG_OTA_PATH "/__bitbang/ota"

/* True while a firmware image is being written to flash.
 *
 * An update arrives from outside, so nothing in the application knows one is
 * happening unless it asks. That matters because a firmware write is unusually
 * disruptive twice over: programming flash stops every task running from it
 * for the duration, and the image shares one SCTP association with whatever
 * else the device is sending, where the two starve each other.
 *
 * An application that streams should stand down while this is true. Measured
 * on the camera example, an upload competing with video ran at 33 KB/s on a
 * link doing 258 KB/s of video a moment earlier.
 *
 * A poll rather than a callback: the caller is a loop already, and a flag
 * cannot be missed the way a notification can. */
bool bitbang_httpd_ota_active(void);
