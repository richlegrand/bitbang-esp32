/*
 * The microphone, captured and sent as one component of a presentation.
 *
 * `cam/audio` beside `cam/video`: one data channel per component, the codec
 * declared in the channel's protocol, and the same 16 byte chunk header that
 * video uses. See av-streaming-api.md.
 *
 * Off unless BITBANG_AUDIO_STREAM is set in menuconfig. It began as step 0 of
 * bringing audio up -- capture and log, nothing sent -- and those statistics
 * are still here, because they are what says whether the microphone is working
 * when the symptom downstream is silence.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "board.h"

/* One channel per component. The codec goes in the protocol rather than the
 * label because a receiver has to choose a decoder before the first frame
 * arrives and cannot sniff for one. */
#define CAMERA_AUDIO_CHANNEL  "cam/audio"
#define CAMERA_AUDIO_PROTOCOL "bitbang-stream/ulaw"

/* Start capturing. Safe on a board with no microphone pins declared, where it
 * says why it did nothing and returns. */
esp_err_t audio_stream_start(void);

/* Declare what this component carries, before the first offer goes out.
 *
 * This is the whole interface now. It used to be four functions -- declare,
 * channel-open, on-control, peer-gone -- because the component kept its own
 * subscriber list and camera_server had to hand it every event by name. That
 * was six calls from the camera into here, and a third component would have
 * meant six more into that one.
 *
 * bitbang_stream owns the slots, so events fan in there once and no component
 * routes anything to any other. On a board with no microphone this registers
 * nothing, which is how it declines: no channel in the SDP, no events to
 * ignore, and no stubs to write.
 *
 * `board` says which microphone, if any, and on which pins; it is copied. */
esp_err_t audio_stream_register_stream(const camera_board_t *board);
