/*
 * The ESP-IDF settings BitBang cannot run without, checked at compile time.
 *
 * Each of these fails late or quietly when it is missing: PSRAM allocations
 * return NULL at runtime, a missing certificate bundle is a link error that
 * names esp_crt_bundle_attach rather than the setting, and without DTLS-SRTP
 * the KVS SDK fails deep inside Dtls_mbedtls.c. A build that is missing one
 * should say which, here, and point at the fix.
 *
 * The fix is always the same: list sdkconfig.bitbang first in the project's
 * SDKCONFIG_DEFAULTS (bitbang.cmake names it BITBANG_SDKCONFIG_DEFAULTS), then
 * delete the generated sdkconfig so the defaults are read again. #error does
 * not expand macros, so each message says so in full.
 */
#include "sdkconfig.h"

#if !CONFIG_SPIRAM
#error "bitBang needs CONFIG_SPIRAM=y. List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

#if !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#error "bitBang needs CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y. List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

#if !CONFIG_MBEDTLS_SSL_PROTO_DTLS
#error "bitBang needs CONFIG_MBEDTLS_SSL_PROTO_DTLS=y. List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

#if !CONFIG_MBEDTLS_SSL_DTLS_SRTP
#error "bitBang needs CONFIG_MBEDTLS_SSL_DTLS_SRTP=y. List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

#if !CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
#error "bitBang needs CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y. List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

/* Everything BitBang serves goes over data channels. Without this the fork's
 * kvs_webrtc.c fails to compile, on functions it no longer declares, with
 * nothing pointing at the setting. */
#if !CONFIG_ENABLE_DATA_CHANNEL
#error "bitBang needs CONFIG_ENABLE_DATA_CHANNEL=y (KVS WebRTC Configuration in menuconfig). List sdkconfig.bitbang first in SDKCONFIG_DEFAULTS (see bitbang.cmake) and delete sdkconfig."
#endif

/* Nothing to link; the checks above are the point. */
typedef int bitbang_config_check_t;
