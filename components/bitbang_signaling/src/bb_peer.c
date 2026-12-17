/*
 * The per-peer table (bb_peer.h).
 *
 * One record per browser for everything held about it: the challenge its
 * offer carried, the nonce its accepted answer named, its permission mask,
 * its PIN state and whether its session is open. Each of those used to be a
 * table of its own, with its own size and its own idea of when a peer was
 * gone.
 *
 * Full, a put that may evict takes the oldest record that is not an open
 * session, preferring one that hasn't been verified: a stream of offers that
 * are never answered then pushes out other unanswered offers, as it always
 * could, and never a session in use. Only when every record is a session
 * does the oldest of those go, and a session that loses its record that way
 * is left with no access, never someone else's.
 */
#include <string.h>
#include "esp_timer.h"
#include "bb_peer.h"

bb_peer_t    bb_peers[BB_PEER_SLOTS];
portMUX_TYPE bb_peer_lock = portMUX_INITIALIZER_UNLOCKED;

/* The record to reuse when none is free: the oldest of the best class. */
static bb_peer_t *evictee(void)
{
    bb_peer_t *best = NULL;
    int best_class = 3;
    for (int i = 0; i < BB_PEER_SLOTS; i++) {
        bb_peer_t *p = &bb_peers[i];
        int c = (p->has & BB_PEER_SESSION) ? 2
              : (p->has & (BB_PEER_ACCESS | BB_PEER_VERIFIED)) ? 1 : 0;
        if (c < best_class || (c == best_class && p->at < best->at)) {
            best = p;
            best_class = c;
        }
    }
    return best;
}

bb_peer_t *bb_peer_get(const char *id, bb_peer_mode_t mode)
{
    if (id == NULL || id[0] == '\0') {
        return NULL;
    }
    bb_peer_t *empty = NULL;
    for (int i = 0; i < BB_PEER_SLOTS; i++) {
        bb_peer_t *p = &bb_peers[i];
        if (p->has == 0) {
            if (empty == NULL) {
                empty = p;
            }
        } else if (strcmp(p->id, id) == 0) {
            if (mode == BB_PEER_MAKE_OR_EVICT) {
                p->at = esp_timer_get_time();
            }
            return p;
        }
    }
    if (mode == BB_PEER_FIND) {
        return NULL;
    }
    if (empty == NULL && mode == BB_PEER_MAKE_OR_EVICT) {
        empty = evictee();
    }
    if (empty != NULL) {
        memset(empty, 0, sizeof(*empty));
        strlcpy(empty->id, id, sizeof(empty->id));
        empty->at = esp_timer_get_time();
    }
    return empty;
}

void bb_peer_drop(bb_peer_t *p, uint8_t what)
{
    if (p == NULL) {
        return;
    }
    p->has &= (uint8_t) ~what;
    if (what & BB_PEER_CHALLENGE) {
        memset(p->challenge, 0, sizeof(p->challenge));
    }
    if (what & BB_PEER_VERIFIED) {
        memset(p->nonce, 0, sizeof(p->nonce));
        p->nonce_len = 0;
    }
    if (what & BB_PEER_ACCESS) {
        p->mask = 0;
        p->role = 0;
    }
    if (what & BB_PEER_AUTH) {
        p->authed = p->auth_pending = p->fail_close = false;
        p->fails = 0;
        p->version = 0;
        p->fail_dc = NULL;
    }
    if (p->has == 0) {
        memset(p, 0, sizeof(*p));
    }
}

void bb_peer_forget(const char *id)
{
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_drop(bb_peer_get(id, BB_PEER_FIND), BB_PEER_GONE);
    portEXIT_CRITICAL(&bb_peer_lock);
}
