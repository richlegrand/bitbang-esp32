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

/* One channel per component. The codec goes in the protocol rather than the
 * label because a receiver has to choose a decoder before the first frame
 * arrives and cannot sniff for one. */
#define CAMERA_AUDIO_CHANNEL  "cam/audio"
#define CAMERA_AUDIO_PROTOCOL "bitbang-stream/ulaw"

/* Start capturing. Safe on a board with no microphone pins declared, where it
 * says why it did nothing and returns. */
esp_err_t audio_stream_start(void);

/* Declare the channel, in the same pass that declares the video one. */
esp_err_t audio_stream_declare_channel(void);

/* Dispatched from camera_server's handlers, which own the registration with
 * the signaling layer. Each ignores anything that is not this component, so
 * the caller does not have to know which is which. */
void audio_stream_channel_open(void *dc, const char *label, const char *peer_id);

/* True if the name was this component's, whether subscribing or leaving. */
bool audio_stream_on_control(const char *peer_id, const char *name, bool on);

/* A peer is gone; release anything held for it.
 *
 * There is no channel-close callback from the signaling layer, so this
 * component cannot see a disconnect on its own -- it only learns of one when
 * a send to that peer fails, and it does not send to a listener that has not
 * subscribed. A page sitting at the play button is therefore invisible to it,
 * alive or dead, and its slot would be held forever.
 *
 * The video path does detect gone peers, by the same sends this component
 * cannot make. So it calls this. The knowledge exists; it just needed to
 * reach the component that could not derive it. */
void audio_stream_peer_gone(const char *peer_id);
