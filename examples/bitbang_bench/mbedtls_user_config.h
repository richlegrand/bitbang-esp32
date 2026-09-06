/* Overrides applied after IDF's mbedTLS defaults; see the include at the end
 * of components/mbedtls/port/include/mbedtls/esp_config.h.
 *
 * The ESP32-S3 has no hardware GCM -- SOC_AES_SUPPORT_GCM is defined for the
 * S2 and not for this chip -- so GCM's GHASH runs in software no matter what
 * MBEDTLS_HARDWARE_AES is set to. Measured on the data channel, roughly 2.6 ms
 * per 1100-byte DTLS record was going somewhere inside mbedtls_ssl_write that
 * was neither the block cipher nor the send beneath it.
 *
 * mbedTLS's own note on this option: "Can significantly increase throughput on
 * systems without GCM hardware acceleration." Costs 3840 bytes per gcm context
 * and about 344 bytes of code.
 */
#define MBEDTLS_GCM_LARGE_TABLE
