/*
 * The device challenge and the fingerprint check, on the host.
 *
 * The vector is the one in bitbang-docs, handoff-2026-11-10-device-challenge.md:
 * accepted for a peer whose offer carried that challenge and whose answer SDP
 * has that fingerprint, and rejected with any byte of either changed. The other
 * implementations (bitbangproxy's checkBinding, bitbang-python's
 * _check_binding) are held to the same vector.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "unity.h"
#include "cJSON.h"
#include "verify_binding.h"

static const char VECTOR[] =
    "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\","
    "\"nonce\":\"MDEyMzQ1Njc4OWFiY2RlZg==\",\"code\":\"ABCDEFGHIJK\","
    "\"challenge\":\"BwcHBwcHBwcHBwcHBwcHBw==\"}";

static uint8_t s_issued[VERIFY_CHALLENGE_LEN];
static char    s_sdp[1024];

/* An answer SDP with the given fingerprint bytes, in CRLF lines and with the
 * fingerprint in a media section, as browsers write it. */
static void make_sdp(const uint8_t fp[VERIFY_FINGERPRINT_LEN])
{
    char hex[3 * VERIFY_FINGERPRINT_LEN];
    for (int i = 0; i < VERIFY_FINGERPRINT_LEN; i++) {
        sprintf(hex + 3 * i, "%02X%s", fp[i], i + 1 < VERIFY_FINGERPRINT_LEN ? ":" : "");
    }
    snprintf(s_sdp, sizeof(s_sdp),
             "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
             "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
             "c=IN IP4 0.0.0.0\r\n"
             "a=fingerprint:sha-256 %s\r\n"
             "a=setup:active\r\na=mid:0\r\n", hex);
}

static void set_vector_state(void)
{
    memset(s_issued, 0x07, sizeof(s_issued));
    uint8_t fp[VERIFY_FINGERPRINT_LEN];
    memset(fp, 0xAB, sizeof(fp));
    make_sdp(fp);
}

static binding_result_t check(const char *payload, const char *sdp, const uint8_t *issued)
{
    cJSON *req = cJSON_Parse(payload);
    TEST_ASSERT_NOT_NULL_MESSAGE(req, "test payload is not JSON");
    const char *why = NULL;
    binding_result_t r = verify_check_binding(req, sdp, issued, &why);
    cJSON_Delete(req);
    if (r == BINDING_REJECT) {
        TEST_ASSERT_NOT_NULL_MESSAGE(why, "a rejection did not say why");
    }
    return r;
}

static void test_the_vector_is_148_bytes(void)
{
    TEST_ASSERT_EQUAL(148, strlen(VECTOR));
}

static void test_the_vector_is_accepted(void)
{
    set_vector_state();
    TEST_ASSERT_EQUAL(BINDING_OK, check(VECTOR, s_sdp, s_issued));
}

static void test_any_byte_of_the_challenge_changed_is_rejected(void)
{
    for (int i = 0; i < VERIFY_CHALLENGE_LEN; i++) {
        set_vector_state();
        s_issued[i] ^= 0x01;
        TEST_ASSERT_EQUAL_MESSAGE(BINDING_REJECT, check(VECTOR, s_sdp, s_issued),
                                  "a changed challenge byte was accepted");
    }
}

static void test_any_byte_of_the_fingerprint_changed_is_rejected(void)
{
    for (int i = 0; i < VERIFY_FINGERPRINT_LEN; i++) {
        set_vector_state();
        uint8_t fp[VERIFY_FINGERPRINT_LEN];
        memset(fp, 0xAB, sizeof(fp));
        fp[i] ^= 0x01;
        make_sdp(fp);
        TEST_ASSERT_EQUAL_MESSAGE(BINDING_REJECT, check(VECTOR, s_sdp, s_issued),
                                  "a changed fingerprint byte was accepted");
    }
}

static void test_a_challenge_with_none_issued_is_rejected(void)
{
    set_vector_state();
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(VECTOR, s_sdp, NULL));
}

static void test_mixed_forms_are_rejected(void)
{
    set_vector_state();
    char fp_hex[] = "AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:"
                    "AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB";
    char p[512];

    /* the challenge with the old fingerprint */
    snprintf(p, sizeof(p), "{\"fingerprint\":\"%s\",\"nonce\":\"AA==\",\"code\":\"x\","
             "\"challenge\":\"BwcHBwcHBwcHBwcHBwcHBw==\"}", fp_hex);
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(p, s_sdp, s_issued));

    /* fp without the challenge */
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\",\"nonce\":\"AA==\",\"code\":\"x\"}",
        s_sdp, s_issued));

    /* all three */
    snprintf(p, sizeof(p), "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\","
             "\"fingerprint\":\"%s\",\"nonce\":\"AA==\",\"code\":\"x\","
             "\"challenge\":\"BwcHBwcHBwcHBwcHBwcHBw==\"}", fp_hex);
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(p, s_sdp, s_issued));

    /* neither */
    TEST_ASSERT_EQUAL(BINDING_REJECT, check("{\"nonce\":\"AA==\",\"code\":\"x\"}", s_sdp, s_issued));
}

static void test_the_older_form_is_accepted_as_replayable(void)
{
    set_vector_state();
    const char *p =
        "{\"fingerprint\":\"AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:"
        "AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB\",\"nonce\":\"AA==\",\"code\":\"x\"}";
    TEST_ASSERT_EQUAL(BINDING_REPLAYABLE, check(p, s_sdp, s_issued));
    /* with or without an issued challenge: an older connector ignores it */
    TEST_ASSERT_EQUAL(BINDING_REPLAYABLE, check(p, s_sdp, NULL));
    /* case is not significant in hex */
    const char *lower =
        "{\"fingerprint\":\"ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:"
        "ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab:ab\",\"nonce\":\"AA==\",\"code\":\"x\"}";
    TEST_ASSERT_EQUAL(BINDING_REPLAYABLE, check(lower, s_sdp, s_issued));
}

static void test_the_older_form_with_another_fingerprint_is_rejected(void)
{
    set_vector_state();
    const char *p =
        "{\"fingerprint\":\"AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:"
        "AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AC\",\"nonce\":\"AA==\",\"code\":\"x\"}";
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(p, s_sdp, s_issued));
    /* and a truncated one */
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fingerprint\":\"AB:AB\",\"nonce\":\"AA==\",\"code\":\"x\"}", s_sdp, s_issued));
}

static void test_an_answer_without_a_sha256_fingerprint_is_rejected(void)
{
    set_vector_state();
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(VECTOR, "v=0\r\ns=-\r\n", s_issued));
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(VECTOR,
        "v=0\r\na=fingerprint:sha-1 AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB:AB\r\n",
        s_issued));
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(VECTOR, NULL, s_issued));
}

static void test_the_sdp_fingerprint_parses_with_lf_and_any_case(void)
{
    uint8_t out[VERIFY_FINGERPRINT_LEN];
    char sdp[256] = "v=0\nA=Fingerprint:SHA-256 ";
    for (int i = 0; i < VERIFY_FINGERPRINT_LEN; i++) {
        strcat(sdp, i ? ":0f" : "0f");
    }
    strcat(sdp, "\na=mid:0\n");
    TEST_ASSERT_EQUAL(0, verify_sdp_fingerprint(sdp, out));
    for (int i = 0; i < VERIFY_FINGERPRINT_LEN; i++) {
        TEST_ASSERT_EQUAL_HEX8(0x0f, out[i]);
    }
}

static void test_a_field_that_is_not_a_string_is_rejected(void)
{
    set_vector_state();
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\",\"nonce\":\"AA==\","
        "\"code\":\"x\",\"challenge\":7}", s_sdp, s_issued));
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\",\"nonce\":\"AA==\","
        "\"code\":\"x\",\"challenge\":null}", s_sdp, s_issued));
}

static void test_a_challenge_of_the_wrong_length_is_rejected(void)
{
    set_vector_state();
    /* 15 and 17 bytes of 0x07 */
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\",\"nonce\":\"AA==\","
        "\"code\":\"x\",\"challenge\":\"BwcHBwcHBwcHBwcHBwcH\"}", s_sdp, s_issued));
    TEST_ASSERT_EQUAL(BINDING_REJECT, check(
        "{\"fp\":\"q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=\",\"nonce\":\"AA==\","
        "\"code\":\"x\",\"challenge\":\"BwcHBwcHBwcHBwcHBwcHBwc=\"}", s_sdp, s_issued));
}

static void test_the_code_compare(void)
{
    TEST_ASSERT_TRUE(verify_code_equal("ABCDEFGHIJK", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal("ABCDEFGHIJL", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal("BBCDEFGHIJK", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal("ABCDEFGHIJ", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal("ABCDEFGHIJKL", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal("", "ABCDEFGHIJK"));
    TEST_ASSERT_FALSE(verify_code_equal(NULL, "ABCDEFGHIJK"));
}

/* The owner code first and the share code second, as bb_code_role_t has them. */
static const char *const CODES[] = { "OWNEROWNER0", "SHARESHARE1" };

static void test_the_lookup_finds_each_code(void)
{
    TEST_ASSERT_EQUAL_INT(0, verify_code_lookup("OWNEROWNER0", CODES, 2));
    TEST_ASSERT_EQUAL_INT(1, verify_code_lookup("SHARESHARE1", CODES, 2));
}

static void test_the_lookup_refuses_near_misses(void)
{
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("OWNEROWNER1", CODES, 2));   /* last char */
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("XHARESHARE1", CODES, 2));   /* first char */
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("OWNEROWNER", CODES, 2));    /* short */
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("SHARESHARE1X", CODES, 2));  /* long */
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("", CODES, 2));
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup(NULL, CODES, 2));
}

static void test_the_lookup_skips_a_code_not_made_yet(void)
{
    const char *const some[] = { NULL, "SHARESHARE1" };
    TEST_ASSERT_EQUAL_INT(1, verify_code_lookup("SHARESHARE1", some, 2));
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("OWNEROWNER0", some, 2));
    TEST_ASSERT_EQUAL_INT(-1, verify_code_lookup("SHARESHARE1", some, 0));
}

void setUp(void) {}
void tearDown(void) {}

void app_main(void)
{
    /* _exit rather than returning: on the linux target FreeRTOS supplies main
     * and runs this as a task, and returning leaves the process hanging. */
    UNITY_BEGIN();
    RUN_TEST(test_the_vector_is_148_bytes);
    RUN_TEST(test_the_vector_is_accepted);
    RUN_TEST(test_any_byte_of_the_challenge_changed_is_rejected);
    RUN_TEST(test_any_byte_of_the_fingerprint_changed_is_rejected);
    RUN_TEST(test_a_challenge_with_none_issued_is_rejected);
    RUN_TEST(test_mixed_forms_are_rejected);
    RUN_TEST(test_the_older_form_is_accepted_as_replayable);
    RUN_TEST(test_the_older_form_with_another_fingerprint_is_rejected);
    RUN_TEST(test_an_answer_without_a_sha256_fingerprint_is_rejected);
    RUN_TEST(test_the_sdp_fingerprint_parses_with_lf_and_any_case);
    RUN_TEST(test_a_field_that_is_not_a_string_is_rejected);
    RUN_TEST(test_a_challenge_of_the_wrong_length_is_rejected);
    RUN_TEST(test_the_code_compare);
    RUN_TEST(test_the_lookup_finds_each_code);
    RUN_TEST(test_the_lookup_refuses_near_misses);
    RUN_TEST(test_the_lookup_skips_a_code_not_made_yet);
    _exit(UNITY_END());
}
