/*
 * The device challenge, and the fingerprint check it depends on.
 *
 * Each offer carries a fresh 16-byte challenge, and the browser's encrypted
 * payload names it, so a payload captured on its way out of a device page is
 * good for the connection it was made for and no other. The payload also
 * carries the browser's DTLS fingerprint, which has to be the one in the answer
 * SDP: that is what ties it to this connection's DTLS, since KVS then refuses a
 * peer whose certificate does not match the SDP (PeerConnection.c,
 * dtlsSessionVerifyRemoteCertificateFingerprint).
 *
 * Two forms (bitbang-docs, handoff-2026-11-10-device-challenge.md):
 *
 *   {fp, nonce, code, challenge}  fp is the fingerprint's 32 bytes in base64,
 *                                 not the 95 characters SDP writes, because
 *                                 RSA-2048 OAEP takes at most 190 bytes
 *   {fingerprint, nonce, code}    the older form, fingerprint as SDP writes it,
 *                                 from connectors that predate the challenge
 *
 * A payload mixing the two is rejected, not guessed at.
 */

#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "mbedtls/base64.h"
#include "mbedtls/constant_time.h"
#include "verify_binding.h"

bool verify_code_equal(const char *got, const char *want)
{
    size_t n = strlen(want);
    if (got == NULL || strlen(got) != n) {
        return false;
    }
    return mbedtls_ct_memcmp(got, want, n) == 0;
}

int verify_code_lookup(const char *got, const char *const *codes, int n)
{
    if (got == NULL) {
        return -1;
    }
    size_t glen = strlen(got);
    int found = -1;
    for (int i = 0; i < n; i++) {
        const char *c = codes[i];
        if (c == NULL) {
            continue;
        }
        /* The length is not the secret: every code is the same length, so a
         * guess of another length matches none, and saying so early tells
         * nothing a guesser didn't choose. */
        size_t clen = strlen(c);
        unsigned eq = clen == glen && mbedtls_ct_memcmp(got, c, clen) == 0;
        /* Keep the match without a branch on it. */
        unsigned m = 0u - eq;                       /* all ones on a match */
        found = (int) ((m & (unsigned) i) | (~m & (unsigned) found));
    }
    return found;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "AB:CD:..." between p and end, exactly 32 pairs and nothing else. */
static int parse_fp_hex(const char *p, const char *end, uint8_t out[VERIFY_FINGERPRINT_LEN])
{
    for (int i = 0; i < VERIFY_FINGERPRINT_LEN; i++) {
        if (i > 0) {
            if (p >= end || *p != ':') return -1;
            p++;
        }
        if (end - p < 2) return -1;
        int hi = hexval(p[0]), lo = hexval(p[1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t) (hi << 4 | lo);
        p += 2;
    }
    return p == end ? 0 : -1;
}

int verify_sdp_fingerprint(const char *sdp, uint8_t out[VERIFY_FINGERPRINT_LEN])
{
    static const char key[] = "a=fingerprint:sha-256";
    const size_t klen = sizeof(key) - 1;

    for (const char *line = sdp; line != NULL && *line != '\0'; ) {
        const char *eol = strchr(line, '\n');
        const char *end = eol ? eol : line + strlen(line);
        const char *next = eol ? eol + 1 : NULL;

        if ((size_t) (end - line) > klen && strncasecmp(line, key, klen) == 0 &&
            (line[klen] == ' ' || line[klen] == '\t')) {
            const char *p = line + klen;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            const char *q = end;
            while (q > p && isspace((unsigned char) q[-1])) q--;    /* \r too */
            /* The first sha-256 line decides, as in the other listeners. */
            return parse_fp_hex(p, q, out);
        }
        line = next;
    }
    return -1;
}

/* Standard base64 of exactly `n` bytes. */
static bool b64_exact(const char *s, uint8_t *out, size_t n)
{
    uint8_t buf[64];
    size_t got = 0;
    if (n > sizeof(buf) ||
        mbedtls_base64_decode(buf, sizeof(buf), &got,
                              (const unsigned char *) s, strlen(s)) != 0 ||
        got != n) {
        return false;
    }
    memcpy(out, buf, n);
    return true;
}

/* A field that is there must be a string; absent is a separate answer. */
static bool field(const cJSON *req, const char *name, const char **val, bool *ok)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(req, name);
    if (it == NULL) {
        *val = NULL;
        return false;
    }
    if (!cJSON_IsString(it)) {
        *ok = false;
        *val = NULL;
        return false;
    }
    *val = cJSON_GetStringValue(it);
    return true;
}

binding_result_t verify_check_binding(const cJSON *req, const char *answer_sdp,
                                      const uint8_t *issued, const char **why)
{
    const char *dummy;
    if (why == NULL) why = &dummy;

    bool ok = true;
    const char *fp, *challenge, *fingerprint;
    bool has_fp          = field(req, "fp", &fp, &ok);
    bool has_challenge   = field(req, "challenge", &challenge, &ok);
    bool has_fingerprint = field(req, "fingerprint", &fingerprint, &ok);
    if (!ok) {
        *why = "a payload field is not a string";
        return BINDING_REJECT;
    }

    /* The form: one or the other, whole. */
    bool new_form = has_fp && has_challenge && !has_fingerprint;
    bool old_form = has_fingerprint && !has_fp && !has_challenge;
    if (!new_form && !old_form) {
        *why = "payload mixes the challenge and older forms";
        return BINDING_REJECT;
    }

    if (new_form) {
        if (issued == NULL) {
            *why = "payload names a challenge, but this peer's offer carried none";
            return BINDING_REJECT;
        }
        uint8_t got[VERIFY_CHALLENGE_LEN];
        if (!b64_exact(challenge, got, sizeof(got)) ||
            mbedtls_ct_memcmp(got, issued, sizeof(got)) != 0) {
            *why = "challenge is not this connection's";
            return BINDING_REJECT;
        }
    }

    uint8_t want[VERIFY_FINGERPRINT_LEN];
    if (answer_sdp == NULL || verify_sdp_fingerprint(answer_sdp, want) != 0) {
        *why = "no sha-256 fingerprint in the answer SDP";
        return BINDING_REJECT;
    }

    uint8_t claimed[VERIFY_FINGERPRINT_LEN];
    bool parsed = new_form
        ? b64_exact(fp, claimed, sizeof(claimed))
        : parse_fp_hex(fingerprint, fingerprint + strlen(fingerprint), claimed) == 0;
    if (!parsed || mbedtls_ct_memcmp(claimed, want, sizeof(want)) != 0) {
        *why = "DTLS fingerprint is not the answer SDP's -- possible rogue relay";
        return BINDING_REJECT;
    }

    return new_form ? BINDING_OK : BINDING_REPLAYABLE;
}
