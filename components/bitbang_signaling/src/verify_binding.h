/*
 * The checks that tie a verify payload to one connection, apart from the
 * radio, the RSA key and the data channel, so they run on the host too (see
 * host_test/). The same checks as bitbangproxy's checkBinding and
 * bitbang-python's _check_binding.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

#define VERIFY_CHALLENGE_LEN   16   /* bytes, from the offer */
#define VERIFY_FINGERPRINT_LEN 32   /* a sha-256 DTLS fingerprint */

typedef enum {
    BINDING_OK,          /* the challenge form, bound to this connection */
    BINDING_REPLAYABLE,  /* the older form, accepted: anyone holding it can
                            use it again */
    BINDING_REJECT,
} binding_result_t;

/* The access code, in time that does not depend on where a guess first
 * differs. A guess of the wrong length is rejected without comparing; the
 * length is not the secret. */
bool verify_code_equal(const char *got, const char *want);

/* Which of `n` codes `got` is: its index, or -1 for none. Every code is
 * compared all the way through whichever matches, so the time says neither
 * how far a guess got nor which code it was near. A NULL entry never
 * matches (a code not made yet). */
int verify_code_lookup(const char *got, const char *const *codes, int n);

/* The first `a=fingerprint:sha-256` line of an SDP, as its 32 bytes. Returns 0,
 * or -1 if there is none or it does not parse. */
int verify_sdp_fingerprint(const char *sdp, uint8_t out[VERIFY_FINGERPRINT_LEN]);

/* Whether the decrypted payload `req` belongs to this connection: its form,
 * its challenge against `issued` (NULL when this peer's offer carried none),
 * and its fingerprint against the answer SDP's. The code is not checked here;
 * that comes first, and is the caller's. `why` is set on BINDING_REJECT. */
binding_result_t verify_check_binding(const cJSON *req, const char *answer_sdp,
                                      const uint8_t *issued, const char **why);
