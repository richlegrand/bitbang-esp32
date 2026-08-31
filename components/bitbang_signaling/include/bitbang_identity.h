/*
 * The device's identity: an RSA-2048 keypair, with
 * UID = base64url(sha256(publicKeyDER)[:16]).
 *
 * A real device generates this once and keeps it in NVS. This build carries
 * a fixed test key instead, because the private half is needed before a
 * browser will talk to the device at all -- it RSA-OAEP-decrypts a nonce
 * during bidirectional verify -- and on-device keygen is a separable
 * problem that should not gate the transport coming up.
 *
 * The key here is disposable and public. Do not ship it.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

const char *bitbang_identity_uid(void);
const char *bitbang_identity_public_b64(void);

/* The access code that appears after '#' in the device URL: 8 random bytes
 * as 11 base64url chars, no padding -- the same shape the Go identity uses.
 * Generated once on first call and stable for the run. */
const char *bitbang_identity_access_code(void);

/* Decrypt a bidirectional-verify payload with the device private key.
 * Returns the plaintext length, or negative on failure. */
int bitbang_identity_decrypt_oaep(const uint8_t *ciphertext, size_t ct_len,
                                  uint8_t *out, size_t out_cap);
