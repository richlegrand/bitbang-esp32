/*
 * Fixed test identity. See bitbang_identity.h for why the private key is
 * compiled in rather than generated.
 */

#include <string.h>
#include "esp_log.h"
#include "mbedtls/pk.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "esp_random.h"
#include "bitbang_identity.h"

static const char *TAG = "bitbang_identity";

#define BB_UID_STR "weo5hDNZBqJxmwB4BrMCxw"

static const char BB_PUBLIC_B64[] =
    "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA0vPfyQtbSO4Q58syc87mpxWLS63ZorVEPgIZWIg1Qmp4npNZfWTQ1Q3fKsFa3R2VqGL0Y9nRsFhVxpqXqIZ/JEJgSR5fKl9nCjeph3e+j6xVqufdBgvHZUjNUyjSJJMI/AmCeFigIFFWf4PJGElzTCs5P6nvxswnYQp7Tig5E4/edqDFdeRCi1S+V0wmVGCxRn3S5PGVfv1hMBmYGHrlj6ef/Of0f6vlaPlyzjr9+UCRlNrrsuOEBklnXPa7bQcSFah0SlDmaIW2VsfdHSYbrr3dZG8qrGnFOJbojPCEz863Cw0QSVJyrYMWqIHKAJMRqzVXvKCXM6TNWLS9+dUKJwIDAQAB";

static const char BB_PRIVATE_PEM[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvwIBADANBgkqhkiG9w0BAQEFAASCBKkwggSlAgEAAoIBAQDS89/JC1tI7hDn\n"
    "yzJzzuanFYtLrdmitUQ+AhlYiDVCaniek1l9ZNDVDd8qwVrdHZWoYvRj2dGwWFXG\n"
    "mpeohn8kQmBJHl8qX2cKN6mHd76PrFWq590GC8dlSM1TKNIkkwj8CYJ4WKAgUVZ/\n"
    "g8kYSXNMKzk/qe/GzCdhCntOKDkTj952oMV15EKLVL5XTCZUYLFGfdLk8ZV+/WEw\n"
    "GZgYeuWPp5/85/R/q+Vo+XLOOv35QJGU2uuy44QGSWdc9rttBxIVqHRKUOZohbZW\n"
    "x90dJhuuvd1kbyqsacU4luiM8ITPzrcLDRBJUnKtgxaogcoAkxGrNVe8oJczpM1Y\n"
    "tL351QonAgMBAAECggEAG6tsU4Op/hISj+zJryyuJAVXPN55Tku7aey+5AC9sk/3\n"
    "2/OU3eCJjyCKK01Vp0Ii/Vq5a+1yq9BHs/dWuX6mvPFN4tlZKdwoo6DzG3c752l3\n"
    "NSXDinBPalFsc8zGFOZfsSYS1x6SJkW09EsrZy70hhhMooqeOPOnSKW7ewrF7cgz\n"
    "OymQQeqo3M7BsuKGxQlyER2w7dGgmA//+wgKut/zMaQ0uGVSwxzkYWwOM0DNLRN4\n"
    "EGEBAY431fhrmHByaGn3wYZtdAeuei5keFBrShsh113+ORJACHtQ0MWkCz74Ug7h\n"
    "MdMoCD0DTY+4NBr3dgTLNZxmuBj9h0irh3iVoY95pQKBgQDZakpuXxuQ3FHEgN43\n"
    "Sh4slUATNQalxoTCwAgqRztVzzX0PxT+KEhJ8DAHzOaZ7eImCbPVOMunKWRWfaqk\n"
    "d67IWPiJoPnGny/bjjGnBV9E78cPOcpNiNsOKRUKXs394Pw4nXrSSf7jmnwNJf0b\n"
    "EF9fc95feFIHXKJggUVk32JywwKBgQD4Y/kfvLbzi29c1uJi+r9iwqZ4qO1wyh5Q\n"
    "A6faf+bgoij3IiESh9zPYA5JhwZxHy25dZv5vycp0MqN3HOwDOAWh4IcDdddW3LK\n"
    "wV+Kbl3RmApohehl/oZSrVYiq1evBZk5FR32cUGTN3LZr+3HC9Sy5N+mAzR4X9sa\n"
    "9IwUFQoMzQKBgQCrpdQfsWzVAGx55HgMVLLf5fGReHLIHKQiEXQg1N4OkCp7q/YJ\n"
    "9omj/kIdVnLVIk9CUrSs6Us3rWEvO8WmVWsjd8K4/eNVIcap42hmAcLGbTvOVITY\n"
    "k+zGED8xUcn131Oh6wrVzV+0F/pKcyyR2mpBtPviid7ROxxjbov36LkT+wKBgQDx\n"
    "knlljmn4LvHdvvdqAChGarzwuIpEma4lb4i+DoqCifOBduXnWc88uFTs2a9AMWyM\n"
    "5H8PxALYvkFg+rhgzgTapGu70RJVr2zTGIJM5c3E3DOzOBivqX0Fx6LwEOg0RiOg\n"
    "ypLbbYazIMhIQrvkS/NPER0aHh/XupIjgxcBKP0fOQKBgQCT3dDr34lYfTRktJEH\n"
    "oGHfMwRCzluYDKWg16er7d8aOuP2V6hOzSFgBifo5hK7nDbc5C5+XQPH3bL7dtmp\n"
    "4G2DrKy8Lb9X6HjzJfIRYgEeV7HWW9FIBcwvL0aBomwjTSEfSxWtgSLT6nuc5c0O\n"
    "TZh23WiOLHWkqdf8cW8DpOD5bQ==\n"
    "-----END PRIVATE KEY-----\n"    ;

/* base64url, no padding -- '+/' become '-_' and the '=' tail is dropped,
 * matching base64.RawURLEncoding on the Go side. */
static void b64url_nopad(const uint8_t *in, size_t n, char *out)
{
    static const char A[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t i = 0, o = 0;
    while (i + 2 < n) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out[o++] = A[(v >> 18) & 63]; out[o++] = A[(v >> 12) & 63];
        out[o++] = A[(v >> 6) & 63];  out[o++] = A[v & 63];
        i += 3;
    }
    if (n - i == 1) {
        uint32_t v = in[i] << 16;
        out[o++] = A[(v >> 18) & 63]; out[o++] = A[(v >> 12) & 63];
    } else if (n - i == 2) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
        out[o++] = A[(v >> 18) & 63]; out[o++] = A[(v >> 12) & 63];
        out[o++] = A[(v >> 6) & 63];
    }
    out[o] = '\0';
}

const char *bitbang_identity_access_code(void)
{
    /* Fixed, not random. A real device keeps its code in NVS so the URL
     * survives a reboot; until that exists, a random code per boot means
     * every reset invalidates the link someone was just handed -- including
     * the reset that attaching a serial monitor causes.
     *
     * Test value. Regenerate before this is anything but a bench toy. */
    return "bitbangtest";
}

const char *bitbang_identity_uid(void)        { return BB_UID_STR; }
const char *bitbang_identity_public_b64(void) { return BB_PUBLIC_B64; }

int bitbang_identity_decrypt_oaep(const uint8_t *ciphertext, size_t ct_len,
                                  uint8_t *out, size_t out_cap)
{
    mbedtls_pk_context pk;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    int rc;
    size_t olen = 0;

    mbedtls_pk_init(&pk);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);

    /* OAEP needs a DRBG for the MGF, so seed one even though we are only
     * decrypting. */
    rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                               (const unsigned char *) "bitbang", 7);
    if (rc != 0) {
        ESP_LOGE(TAG, "drbg seed: -0x%04x", -rc);
        goto done;
    }

    /* The trailing NUL counts: mbedtls_pk_parse_key wants it included. */
    rc = mbedtls_pk_parse_key(&pk, (const unsigned char *) BB_PRIVATE_PEM,
                              sizeof(BB_PRIVATE_PEM), NULL, 0,
                              mbedtls_ctr_drbg_random, &drbg);
    if (rc != 0) {
        ESP_LOGE(TAG, "parse key: -0x%04x", -rc);
        goto done;
    }

    /* BitBang signs and encrypts with SHA-256; the Go side is
     * rsa.DecryptOAEP(sha256.New(), ...) with no label. */
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(pk);
    rc = mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
    if (rc != 0) {
        ESP_LOGE(TAG, "set padding: -0x%04x", -rc);
        goto done;
    }

    rc = mbedtls_rsa_rsaes_oaep_decrypt(rsa, mbedtls_ctr_drbg_random, &drbg,
                                        NULL, 0, &olen, ciphertext, out, out_cap);
    if (rc != 0) {
        ESP_LOGE(TAG, "oaep decrypt: -0x%04x", -rc);
        goto done;
    }
    (void) ct_len;  /* the modulus size fixes the input length */

done:
    mbedtls_pk_free(&pk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    return rc == 0 ? (int) olen : -1;
}
