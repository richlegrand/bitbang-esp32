/*
 * The device's identity: an RSA-2048 keypair and an access code, generated
 * once on first boot and kept in NVS.
 *
 *   UID         = base64url(sha256(publicKeyDER)[:16])   -- 22 chars
 *   public_key  = base64(publicKeyDER)                   -- standard, padded
 *   access code = base64url(8 random bytes)              -- 11 chars
 *
 * publicKeyDER is SubjectPublicKeyInfo, matching x509.MarshalPKIXPublicKey
 * on the Go side. The two encodings differ on purpose and are not
 * interchangeable: the UID is base64url without padding because it goes in
 * a URL path, the public key is standard base64 because it goes in JSON.
 *
 * The private half is needed before a browser will talk to the device at
 * all -- it RSA-OAEP-decrypts a nonce during bidirectional verify -- so the
 * identity has to exist before signaling starts.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bitbang_access.h"

/* Load the identity from NVS, generating and storing one if this is the
 * first boot. Call once, before anything else here.
 *
 * Generation is RSA-2048 keygen on an Xtensa core: it takes seconds to
 * tens of seconds and the time varies with luck in the prime search. It
 * runs on its own task with a stack sized for mbedtls rather than on the
 * caller's, so app_main's 8K is not a constraint.
 */
esp_err_t bitbang_identity_init(void);

/* All three are stable for the lifetime of the device and safe to hold a
 * pointer to. NULL before a successful bitbang_identity_init(). */
const char *bitbang_identity_uid(void);
const char *bitbang_identity_public_b64(void);

/* The access code that appears after '#' in the device URL: the share code
 * (bitbang-docs device-access.md). Survives reboots, so a link handed to
 * someone keeps working -- including across the reset that attaching a
 * serial monitor causes. NULL while the share link is off. */
const char *bitbang_identity_access_code(void);

/* The share link on or off: CONFIG_BITBANG_SHARE_LINK, then the Device tab's
 * switch. Off, the share code is kept but nothing hands it out or accepts
 * it, so turning it back on revives the same link. */
void bitbang_identity_set_share(bool on);
bool bitbang_identity_share_on(void);

/* The owner code: the admin link's. Made at first boot, or at the first boot
 * of a device that predates it, and stable after. Never sent to the server,
 * and never to be written into the console ring. */
const char *bitbang_identity_owner_code(void);

/* A code by its role (bitbang_access.h), for looking a presented code up
 * against all of them. The share code even while the share link is off, so
 * a check can tell a link that's off from one that's wrong. */
const char *bitbang_identity_code(bb_code_role_t role);

/* Decrypt a bidirectional-verify payload with the device private key.
 * Returns the plaintext length, or negative on failure. */
int bitbang_identity_decrypt_oaep(const uint8_t *ciphertext, size_t ct_len,
                                  uint8_t *out, size_t out_cap);
