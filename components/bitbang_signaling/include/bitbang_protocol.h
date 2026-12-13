#pragma once
#include <stddef.h>
#include <stdint.h>
#include "bitbang_signaling.h"

typedef enum {
    BITBANG_PROTO_DISCONNECTED = 0,
    BITBANG_PROTO_CONNECTING,
    BITBANG_PROTO_CONNECTED,
} bitbang_protocol_state_t;

typedef void (*bitbang_msg_cb_t)(const char *json, size_t len, void *user);
typedef void (*bitbang_state_cb_t)(bitbang_protocol_state_t state, void *user);

int  bitbang_protocol_init(const bitbang_signaling_config_t *cfg,
                           bitbang_msg_cb_t on_msg,
                           bitbang_state_cb_t on_state,
                           void *user);
int  bitbang_protocol_connect(void);
void bitbang_protocol_disconnect(void);
void bitbang_protocol_free(void);

/* 0 sent, 1 queued (not connected), negative on failure. */
int  bitbang_protocol_send(const char *json, size_t len);

int  bitbang_protocol_get_ice_servers(uint32_t *count, void *array);

/* Watch state and traffic without owning the callbacks.
 *
 * app_webrtc installs the real handlers through the vtable, so an
 * application that also wants to know when registration lands -- to print
 * the URL and pairing code, say -- observes rather than competes. Called
 * after the owning callback. */
void bitbang_protocol_set_observer(bitbang_state_cb_t on_state,
                                   bitbang_msg_cb_t on_msg, void *user);

/* How many connection attempts in a row have failed to look up the server's
 * name, 0 once an attempt gets further. Current when the state callback
 * reports DISCONNECTED: a network that hands out a DNS server which never
 * answers leaves the device here until something renews its lease. */
int bitbang_protocol_dns_failures(void);

/* The 6-digit pairing code from `registered`, or "" if the server issued
 * none. Valid after the state callback reports CONNECTED. */
const char *bitbang_protocol_pairing_code(void);
