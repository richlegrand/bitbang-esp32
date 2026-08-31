#pragma once
#include <stddef.h>
#include "app_webrtc_if.h"

/* 0 = converted, 1 = protocol message the peer connection does not want,
 * -1 = malformed or allocation failure. On 0 the caller owns out->payload. */
int   bitbang_json_to_webrtc_message(const char *json, size_t json_len,
                                     webrtc_message_t *out);

/* Caller frees with cJSON_free(). NULL if the type is not sendable. */
char *bitbang_webrtc_message_to_json(const webrtc_message_t *msg);
