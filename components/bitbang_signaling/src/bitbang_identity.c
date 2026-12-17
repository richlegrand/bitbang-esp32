/*
 * Identity: generate once, keep in NVS, derive everything else from the key.
 *
 * What is stored is the private key alone (PKCS#1 DER, which is what mbedtls
 * writes) plus two access codes. The UID and the base64 public key are
 * derived at load rather than stored, so there is one source of truth and no
 * way for a stored UID to disagree with the key it names.
 *
 * The codes (bitbang-docs device-access.md, *One link at a time*):
 *   code   the share code
 *   ocode  the owner code
 * All three are made together at first boot and stored in one commit. Their
 * masks come from their roles (bitbang_access.h), not from NVS.
 */

#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mbedtls/base64.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "bitbang_identity.h"

static const char *TAG = "bitbang_identity";

#define NVS_NAMESPACE   "bitbang"
#define NVS_KEY_PRIVATE "privkey"
#define NVS_KEY_CODE    "code"          /* the share code */
#define NVS_KEY_OCODE   "ocode"         /* the owner code */

#define RSA_BITS        2048
#define RSA_EXPONENT    65537
#define CODE_BYTES      8       /* -> 11 base64url chars, as the Go side does */
#define PRIV_DER_MAX    2048    /* an RSA-2048 PKCS#1 key runs to ~1190 */
#define PUB_DER_MAX     512     /* SubjectPublicKeyInfo is 294 */

/* mbedtls RSA keygen is heavy on stack as well as time, and app_main gets
 * 8K. Internal RAM rather than PSRAM: the MPI accelerator's DMA path is
 * happier with it, and the task is transient. */
#define KEYGEN_STACK    (16 * 1024)

static struct {
    bool                    ready;
    mbedtls_pk_context      pk;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    /* Each with room for its padded standard base64 (b64url_nopad). */
    char                    uid[25];        /* 22 + NUL */
    char                    code[13];       /* the share code: 11 + NUL */
    char                    ocode[13];      /* the owner code */
    char                    public_b64[512];
} g;

/* Standard base64 with padding, which is what the register message wants --
 * base64.StdEncoding, not the URL alphabet. Empty if `cap` is too small. */
static void b64_std(const uint8_t *in, size_t n, char *out, size_t cap)
{
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *) out, cap, &olen, in, n) != 0) {
        olen = 0;
    }
    out[olen] = '\0';
}

/* base64url, no padding -- '+/' become '-_' and the '=' tail is dropped,
 * matching base64.RawURLEncoding on the Go side. The standard encoding,
 * translated: `out` needs room for that, padding and all. */
static void b64url_nopad(const uint8_t *in, size_t n, char *out, size_t cap)
{
    b64_std(in, n, out, cap);
    char *c = out;
    for (; *c != '\0' && *c != '='; c++) {
        if (*c == '+') {
            *c = '-';
        } else if (*c == '/') {
            *c = '_';
        }
    }
    *c = '\0';
}

/* UID and public_b64 both come from the SubjectPublicKeyInfo DER, so derive
 * them together and only once. mbedtls writes DER to the END of the buffer
 * and returns the length, hence the pointer arithmetic. */
static esp_err_t derive_public(void)
{
    uint8_t buf[PUB_DER_MAX];
    int len = mbedtls_pk_write_pubkey_der(&g.pk, buf, sizeof(buf));
    if (len < 0) {
        ESP_LOGE(TAG, "write pubkey der: -0x%04x", -len);
        return ESP_FAIL;
    }
    const uint8_t *der = buf + sizeof(buf) - len;

    uint8_t hash[32];
    int rc = mbedtls_sha256(der, (size_t) len, hash, 0);
    if (rc != 0) {
        ESP_LOGE(TAG, "sha256: -0x%04x", -rc);
        return ESP_FAIL;
    }
    b64url_nopad(hash, 16, g.uid, sizeof(g.uid));
    b64_std(der, (size_t) len, g.public_b64, sizeof(g.public_b64));
    return ESP_OK;
}

struct keygen_arg {
    mbedtls_pk_context *pk;
    mbedtls_ctr_drbg_context *drbg;
    volatile int rc;
    TaskHandle_t waiter;
};

static void keygen_task(void *arg)
{
    struct keygen_arg *a = (struct keygen_arg *) arg;
    a->rc = mbedtls_pk_setup(a->pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
    if (a->rc == 0) {
        a->rc = mbedtls_rsa_gen_key(mbedtls_pk_rsa(*a->pk),
                                    mbedtls_ctr_drbg_random, a->drbg,
                                    RSA_BITS, RSA_EXPONENT);
    }
    xTaskNotifyGive(a->waiter);
    vTaskDelete(NULL);
}

static esp_err_t generate_key(void)
{
    struct keygen_arg a = { .pk = &g.pk, .drbg = &g.drbg, .rc = -1,
                            .waiter = xTaskGetCurrentTaskHandle() };

    ESP_LOGW(TAG, "no identity in NVS; generating an RSA-%d key. This takes "
                  "a while and the time varies -- it is a prime search.",
             RSA_BITS);
    int64_t t0 = esp_timer_get_time();

    // At the idle task's priority, so the two share their core: the prime
    // search is all computation and never blocks, and above idle it held
    // CPU 0 for its whole 5 s on the ESP32, past the task watchdog (Nov 26).
    // The caller waits for it either way.
    if (xTaskCreate(keygen_task, "bb_keygen", KEYGEN_STACK, &a, tskIDLE_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start keygen task");
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    if (a.rc != 0) {
        ESP_LOGE(TAG, "rsa keygen: -0x%04x", -a.rc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "key generated in %.1f s",
             (double) (esp_timer_get_time() - t0) / 1e6);
    return ESP_OK;
}

static void new_code(char *out, size_t cap)
{
    uint8_t raw[CODE_BYTES];
    esp_fill_random(raw, sizeof(raw));
    b64url_nopad(raw, sizeof(raw), out, cap);
}

static esp_err_t store(nvs_handle_t h)
{
    uint8_t der[PRIV_DER_MAX];
    int len = mbedtls_pk_write_key_der(&g.pk, der, sizeof(der));
    if (len < 0) {
        ESP_LOGE(TAG, "write key der: -0x%04x", -len);
        return ESP_FAIL;
    }
    esp_err_t err = nvs_set_blob(h, NVS_KEY_PRIVATE,
                                 der + sizeof(der) - len, (size_t) len);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_CODE, g.code);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_OCODE, g.ocode);
    if (err != ESP_OK) {
        return err;
    }
    /* All or none: a key without its codes would come back as a device
     * nobody can open. */
    return nvs_commit(h);
}

esp_err_t bitbang_identity_init(void)
{
    if (g.ready) {
        return ESP_OK;
    }

    mbedtls_pk_init(&g.pk);
    mbedtls_entropy_init(&g.entropy);
    mbedtls_ctr_drbg_init(&g.drbg);

    int rc = mbedtls_ctr_drbg_seed(&g.drbg, mbedtls_entropy_func, &g.entropy,
                                   (const unsigned char *) "bitbang", 7);
    if (rc != 0) {
        ESP_LOGE(TAG, "drbg seed: -0x%04x", -rc);
        return ESP_FAIL;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t der[PRIV_DER_MAX];
    size_t der_len = sizeof(der);
    size_t code_len = sizeof(g.code);
    size_t ocode_len = sizeof(g.ocode);
    esp_err_t kerr = nvs_get_blob(h, NVS_KEY_PRIVATE, der, &der_len);
    esp_err_t cerr = nvs_get_str(h, NVS_KEY_CODE, g.code, &code_len);
    esp_err_t oerr = nvs_get_str(h, NVS_KEY_OCODE, g.ocode, &ocode_len);

    if (kerr == ESP_OK && cerr == ESP_OK) {
        /* mbedtls_pk_parse_key takes DER when the length excludes a NUL. */
        rc = mbedtls_pk_parse_key(&g.pk, der, der_len, NULL, 0,
                                  mbedtls_ctr_drbg_random, &g.drbg);
        if (rc != 0) {
            ESP_LOGE(TAG, "stored key will not parse: -0x%04x", -rc);
            err = ESP_FAIL;
            goto done;
        }
        /* The key and share code are the device's URL and its guests'
         * links. An owner code that is missing (an identity from before
         * there was one) or unreadable is remade on its own, so the URL
         * survives. */
        if (oerr != ESP_OK) {
            ESP_LOGW(TAG, "owner code %s; making a new one",
                     oerr == ESP_ERR_NVS_NOT_FOUND ? "missing" : esp_err_to_name(oerr));
            new_code(g.ocode, sizeof(g.ocode));
            err = nvs_set_str(h, NVS_KEY_OCODE, g.ocode);
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "storing owner code: %s", esp_err_to_name(err));
                goto done;
            }
        }
        ESP_LOGI(TAG, "identity loaded from nvs");
    } else {
        /* No key or no share code: regenerate all of it rather than pair a
         * new key with a stale code. */
        if (kerr != ESP_ERR_NVS_NOT_FOUND || cerr != ESP_ERR_NVS_NOT_FOUND ||
            oerr != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "partial identity in nvs (key %s, code %s, owner code %s); "
                          "regenerating it",
                     esp_err_to_name(kerr), esp_err_to_name(cerr), esp_err_to_name(oerr));
        }
        err = generate_key();
        if (err != ESP_OK) {
            goto done;
        }
        new_code(g.code, sizeof(g.code));
        new_code(g.ocode, sizeof(g.ocode));

        err = store(h);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "storing identity: %s", esp_err_to_name(err));
            goto done;
        }
        ESP_LOGI(TAG, "identity generated and stored");
    }

    err = derive_public();
    if (err == ESP_OK) {
        g.ready = true;
        ESP_LOGI(TAG, "uid %s", g.uid);
    }

done:
    nvs_close(h);
    return err;
}

const char *bitbang_identity_uid(void)         { return g.ready ? g.uid : NULL; }
const char *bitbang_identity_public_b64(void)  { return g.ready ? g.public_b64 : NULL; }
/* The share link's switch (bitbang_identity.h). Off from the start in a
 * build without it; bitBang's Device tab row moves it otherwise. */
#if CONFIG_BITBANG_SHARE_LINK
static volatile bool s_share_on = true;
#else
static volatile bool s_share_on = false;
#endif

void bitbang_identity_set_share(bool on)
{
#if CONFIG_BITBANG_SHARE_LINK
    s_share_on = on;
#else
    (void) on;              /* no share link in this build, ever */
#endif
}

bool bitbang_identity_share_on(void) { return s_share_on; }

const char *bitbang_identity_share_code(void)  { return g.ready && s_share_on ? g.code : NULL; }
const char *bitbang_identity_owner_code(void)  { return g.ready ? g.ocode : NULL; }

const char *bitbang_identity_code(bb_code_role_t role)
{
    switch (role) {
    case BB_CODE_OWNER: return bitbang_identity_owner_code();
    case BB_CODE_SHARE: return g.ready ? g.code : NULL;
    default:            return NULL;
    }
}

int bitbang_identity_decrypt_oaep(const uint8_t *ciphertext, size_t ct_len,
                                  uint8_t *out, size_t out_cap)
{
    if (!g.ready) {
        ESP_LOGE(TAG, "decrypt before init");
        return -1;
    }

    /* BitBang encrypts with SHA-256 and no label; the Go side is
     * rsa.DecryptOAEP(sha256.New(), ...). Padding is set per call because
     * mbedtls keeps it on the RSA context, not the operation. */
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(g.pk);

    /* mbedtls reads a whole modulus worth of ciphertext whatever we say,
     * so anything shorter would have it read past the caller's buffer. */
    if (ct_len != mbedtls_rsa_get_len(rsa)) {
        ESP_LOGW(TAG, "ciphertext is %u bytes, not %u", (unsigned) ct_len,
                 (unsigned) mbedtls_rsa_get_len(rsa));
        return -1;
    }

    int rc = mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
    if (rc != 0) {
        ESP_LOGE(TAG, "set padding: -0x%04x", -rc);
        return -1;
    }

    size_t olen = 0;
    rc = mbedtls_rsa_rsaes_oaep_decrypt(rsa, mbedtls_ctr_drbg_random, &g.drbg,
                                        NULL, 0, &olen, ciphertext, out, out_cap);
    if (rc != 0) {
        ESP_LOGE(TAG, "oaep decrypt: -0x%04x", -rc);
        return -1;
    }
    return (int) olen;
}
