/*
 * What this device holds for each browser, one record per peer, keyed by the
 * client id the server stamps on its messages (the same string its data
 * channel opens under). Private to bitbang_signaling.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "bitbang_verify.h"
#include "verify_binding.h"

/* Room for every session the SDK allows and four more, never fewer than
 * eight. The spares are for peers that hold something without being a
 * session: an offer not yet answered, or an answer whose channel never
 * opens, which no departure will clear. */
#define BB_PEER_SPARE 4
#if CONFIG_KVS_MAX_CONCURRENT_STREAMS + BB_PEER_SPARE > 8
#define BB_PEER_SLOTS (CONFIG_KVS_MAX_CONCURRENT_STREAMS + BB_PEER_SPARE)
#else
#define BB_PEER_SLOTS 8
#endif

#define BB_PEER_NONCE_MAX 64

/* What a record holds, a bit each. A kind's fields are zero while its bit is
 * clear, and a record that holds nothing is free. */
#define BB_PEER_CHALLENGE (1u << 0)  /* the challenge its offer carried, until its answer */
#define BB_PEER_VERIFIED  (1u << 1)  /* an accepted answer's nonce, until its channel opens */
#define BB_PEER_ACCESS    (1u << 2)  /* its mask and role, from its answer until it's gone */
#define BB_PEER_AUTH      (1u << 3)  /* its PIN state, from connect until it's gone */
#define BB_PEER_SESSION   (1u << 4)  /* its bitBang channel is open, until it's gone */

/* What a departure clears. The challenge and the nonce stay, each until it
 * is spent or evicted: a departure reported late for an earlier connection
 * under the same client id must not take the new connection's. */
#define BB_PEER_GONE (BB_PEER_ACCESS | BB_PEER_AUTH | BB_PEER_SESSION)

typedef struct {
    uint8_t  has;               /* BB_PEER_* */
    int64_t  at;                /* esp_timer_get_time() at the last evicting put */
    char     id[BITBANG_PEER_ID_MAX];

    uint8_t  challenge[VERIFY_CHALLENGE_LEN];

    uint8_t  nonce[BB_PEER_NONCE_MAX];
    uint8_t  nonce_len;

    uint64_t mask;
    uint8_t  role;              /* bb_code_role_t: which code it came in on */

    bool     authed;
    bool     auth_pending;      /* a wrong PIN's reply is waiting out its pause */
    uint8_t  fails;
    int      version;           /* from connect, for the ready that follows the PIN */
    void    *fail_dc;           /* where that reply goes */
    bool     fail_close;        /* and whether the session closes after it */
} bb_peer_t;

/* One lock for the table: answers arrive on the signaling task, channels open
 * and frames arrive on the WebRTC ones. Held only for copies. */
extern bb_peer_t    bb_peers[BB_PEER_SLOTS];
extern portMUX_TYPE bb_peer_lock;

typedef enum {
    BB_PEER_FIND,           /* only a record the peer has */
    BB_PEER_MAKE,           /* or a free one; NULL when there is none */
    BB_PEER_MAKE_OR_EVICT,  /* or the oldest one's (bb_peer.c), stamped now */
} bb_peer_mode_t;

/* The peer's record, by `mode`. Under bb_peer_lock. A new record comes back
 * holding nothing: the caller sets what it puts there. */
bb_peer_t *bb_peer_get(const char *id, bb_peer_mode_t mode);

/* Clear `what` from a record, and free it once it holds nothing. Under
 * bb_peer_lock. */
void bb_peer_drop(bb_peer_t *p, uint8_t what);

/* The peer is gone: clear BB_PEER_GONE from its record. Takes the lock. */
void bb_peer_forget(const char *id);
