# Media streams

A stream carries live media or data from the device to every browser
watching, such as the camera example's video and audio. The device hands
`bitbang_stream_send` whole frames, and the library delivers them to each
page that subscribed. In the page, an element with a `data-bitbang-stream`
attribute plays them.

The device side is the `bitbang_stream` component
(`components/bitbang_stream/include/bitbang_stream.h`). The browser side is
JavaScript the device serves at `/__bitbang__/` (`bitbang.js`,
`stream-shim.js`, `render-mjpeg.js`, `render-ulaw.js`, `pcm-ring.js`, in the
components' `web/` directories), plus `connection.js` in the bitBang server's
outer page, which owns the WebRTC connection. The worked example is
`examples/camera`.

Each stream is one WebRTC data channel, labeled `<presentation>/<component>`
(`cam/video`), with the protocol `bitbang-stream/<codec>[;rate=N]`. Every
session gets every channel, but nothing is sent to a page until it subscribes.

## Device side

### Naming

| Field | Example | |
|---|---|---|
| `presentation` | `"cam"` | What a page element names in `data-bitbang-stream`. Also the sync domain: streams in one presentation share a playback clock, and streams in different ones are never synced. |
| `component` | `"video"` | Which stream within the presentation. |

`bitbang_stream_register` joins them into the channel label `cam/video`.
Name a second camera by role (`"rear"`), not by index (`"cam2"`). The label
must fit in 63 characters. The strings are copied, so they needn't outlive the
call.

### Codec and rate

`codec` is the bare name, `"mjpeg"` or `"ulaw"`; the library adds the
`bitbang-stream/` prefix. `rate`, when nonzero, is appended as `;rate=N`.
Leave it 0 for MJPEG and set it for audio: the u-law renderer assumes 16000
when it's absent, so an 8 kHz stream without it plays at double speed.

The browser loads the renderer `render-<codec>.js` from the device. Only
`mjpeg` and `ulaw` exist. For any other codec the page must register its own
renderer ([JS API](#js-api)).

### The descriptor

```c
typedef struct {
    const char *presentation;
    const char *component;
    const char *codec;
    uint32_t    rate;
    uint16_t    chunk_payload;
    uint32_t    stall_ms;
    bool        ordered;
    uint16_t    max_packet_lifetime_ms;
    uint16_t    max_retransmits;
    void      (*want_keyframe)(void *user);
    void       *user;
} bitbang_stream_desc_t;
```

Start from `BITBANG_STREAM_DESC_DEFAULT()`, which fills in:

| Field | Default | |
|---|---|---|
| `chunk_payload` | `BITBANG_STREAM_CHUNK_DEFAULT` (3500) | Payload bytes per chunk, before the 16-byte header. 3500 plus the header is three 1172-byte SCTP fragments, which measured best. Keep it. |
| `stall_ms` | `BITBANG_STREAM_STALL_DEFAULT` (5000) | [Stall detection](#stall-detection). `BITBANG_STREAM_STALL_NEVER` turns it off. |
| `ordered` | false | |
| `max_packet_lifetime_ms` | 0 | No limit. |
| `max_retransmits` | 0 | No limit. |

In a struct filled by hand, 0 in `chunk_payload` or `stall_ms` also means the
default.

Unordered, with no lifetime or retransmit limit, is right for live media: a
late frame is worth less than the next one, and waiting for a retransmission
delays every frame behind it. Set `ordered = true` only for a channel that
isn't media. The two limits are passed to the transport but had no effect on
any path measured.

`want_keyframe` and `user` are for codecs with inter frames
([below](#preamble-and-keyframe-requests)).

### Registering

```c
static bitbang_stream_t *s_video;

esp_err_t camera_server_register_streams(void)
{
    bitbang_stream_desc_t video = BITBANG_STREAM_DESC_DEFAULT();
    video.presentation = "cam";
    video.component    = "video";
    video.codec        = "mjpeg";
    return bitbang_stream_register(&video, &s_video);
}
```

`esp_err_t bitbang_stream_register(const bitbang_stream_desc_t *desc,
bitbang_stream_t **out)`. Call it after `bitbang_init` and before
`bitbang_start`, which declares every registered stream; a channel reaches the
SDP only if it's declared before the first offer. Registering after
`bitbang_start` succeeds, but the channel never appears.

| Error | |
|---|---|
| `ESP_ERR_INVALID_ARG` | NULL `desc`, `presentation`, `component` or `codec`, or a label over 63 characters. |
| `ESP_ERR_INVALID_STATE` | The label is already registered. |
| `ESP_ERR_NO_MEM` | Already 4 streams (`BITBANG_STREAM_MAX` in `bitbang_stream.c`), or no PSRAM for the staging buffer (`16 + chunk_payload` bytes). |

The camera example's `app_main`, trimmed:

```c
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(camera_server_start(board));         /* httpd, camera, tasks */
ESP_ERROR_CHECK(camera_server_register_streams());   /* cam/video */
ESP_ERROR_CHECK(audio_stream_register_stream(board)); /* cam/audio, if a mic */
ESP_ERROR_CHECK(camera_settings_register());
ESP_ERROR_CHECK(bitbang_start(camera_server_handle));
audio_stream_start();                                /* microphone tasks */
```

### Events and subscribing

`bitbang_start` wires the stream library to the WebRTC layer, so an app does
nothing here. It also declares the ordered, reliable `bitbang` control channel
that pages, settings and subscribe messages travel on. Two of the hooks are
single slots: an app that calls `bitbang_set_channel_open_handler` or
`bitbang_swsp_set_control_handler` replaces stream handling. Peer-gone is
a listener, one of several, so an app can add its own with
`bitbang_add_peer_gone_handler`.

A page subscribes or unsubscribes with a control message on the `bitbang`
channel (SWSP stream 0), not on the stream's own channel, which may lose it:

```json
{"type":"stream","name":"cam/video","on":true}
```

`on` absent means subscribe. A name the device doesn't have is ignored.

### Subscribers and fan-out

Each stream has `CONFIG_KVS_MAX_CONCURRENT_STREAMS` subscriber slots, the
session cap (4 in `sdkconfig.bitbang`).

1. When a channel opens, the peer takes a free slot, not yet subscribed.
   Every session gets every channel, so a page that only connected holds a
   slot too. With no free slot, one whose peer never subscribed is reclaimed;
   failing that, the log says "no free subscriber slot".
2. A subscribe marks the slot subscribed and restarts its stall clock.
3. An unsubscribe clears the mark. A peer that leaves frees its slot on every
   stream.

`bool bitbang_stream_has_subscribers(bitbang_stream_t *s)` is true if any
slot is subscribed. Check it before the work of making a frame.

### Sending

```c
int bitbang_stream_send(bitbang_stream_t *s, const void *bytes, size_t len,
                        uint32_t pts_ms, uint16_t flags);
```

`bytes` and `len` are one whole frame (a JPEG, a block of u-law). The library
splits it into chunks and sends each chunk to every subscriber. A failure
belongs to one subscriber: the rest of its frame is abandoned, and the others
still get the whole frame.

Returns the number of subscribers that took the whole frame. 0 means none,
usually because nobody is subscribed. Negative is a negated `esp_err_t`
(`-ESP_ERR_INVALID_ARG` for a NULL stream).

It blocks, so call it from your own producer task, never from an event
handler:

- A frame starts for a subscriber only if its send buffer has room for the
  whole frame (a frame bigger than the buffer, once the buffer is at most a
  quarter full). Otherwise the frame is skipped for that subscriber and
  counted in `frames_skipped`.
- Once started, each later chunk waits up to 1000 ms for room
  (`BITBANG_STREAM_ROOM_WAIT_MS`), then up to 250 ms more in the transport.

That blocking is the backpressure; in the camera example it sets the frame
rate. If capture has a deadline, as audio does, capture in one task and send
from another.

### Flags

| Flag | Value | |
|---|---|---|
| `BITBANG_STREAM_FLAG_KEYFRAME` | 0x0001 | The frame decodes on its own. Every MJPEG and u-law frame. |
| `BITBANG_STREAM_FLAG_CONFIG` | 0x0002 | Decoder configuration, not a picture. Set by the library on the preamble. |

Pass `BITBANG_STREAM_FLAG_KEYFRAME` unless the codec has inter frames.

### The timebase

`uint32_t bitbang_stream_now_ms(void)` returns `esp_timer_get_time() / 1000`.
Every stream in a presentation must stamp `pts_ms` from this clock, at capture
time, because the browser syncs them by comparing timestamps. A source that
already stamps on it can be used directly: the camera driver's `fb->timestamp`
is one.

### Preamble and keyframe requests

For codecs such as H.264, where a new viewer can't decode anything without
setup data. MJPEG and u-law need neither, and nothing in the tree uses them.

`int bitbang_stream_set_preamble(bitbang_stream_t *s, const void *bytes,
size_t len)` stores a copy of the bytes every subscriber needs first. Each new
subscriber gets it once, on the next `bitbang_stream_send`, as its own message
flagged `BITBANG_STREAM_FLAG_CONFIG`, ahead of the frame. Setting it again
sends the new copy to current subscribers as well; NULL clears it. Returns 0,
or -1 if it's larger than `4 * chunk_payload` or there's no memory.

`want_keyframe(user)` is called on every subscribe. It runs on the SDK's event
thread with its callback list locked, so only set a flag your capture task
reads; don't encode there. Leave it NULL if every frame is a keyframe.

### Stall detection

Whenever a frame misses a subscriber (skipped for lack of room, or a send that
failed), the library checks whether that subscriber has taken no whole frame
for `stall_ms`. The clock starts when the channel opens and restarts on each
subscribe. A stalled subscriber is kept as slow, not gone, if the peer has
been heard from within `stall_ms`, its receive window is at least the send
buffer, and it has acknowledged data within 30 s
(`APP_WEBRTC_ACK_DEAD_MS`); a warning is logged once per `stall_ms`.
Otherwise its slot is freed on every stream and its session is closed, which
frees the session at once instead of after the 30 to 60 s ICE consent timeout.

A send that fails because the peer no longer has a session frees the slot
immediately.

### Statistics

`void bitbang_stream_take_stats(bitbang_stream_t *s, bitbang_stream_stats_t
*out)` copies the counters and clears them, on whatever schedule you log.

| Field | |
|---|---|
| `frames_sent` | Frames that reached at least one subscriber. |
| `chunks_sent` | Chunks sent, summed over subscribers. |
| `chunks_dropped` | Chunks abandoned mid-frame after a send failed. |
| `bytes_sent` | Payload of delivered frames, counted once, not per subscriber. |
| `frames_skipped` | Frames not started for a subscriber for lack of buffer room, per subscriber. |
| `lock_us` | Time acquiring the stream's lock in `bitbang_stream_send`. |
| `transport_us` | Time inside the transport's send call. |
| `transport_worst_us` | Slowest single transport call. |
| `sends` | Transport calls, for averaging `transport_us`. |

The times are microseconds, summed over the window. They say whether a slow
send waited on the lock or in the transport.

### Wire format

Each data channel message is one chunk: a 16-byte little-endian header, then
payload.

| Offset | Type | Field | |
|---|---|---|---|
| 0 | u32 | `frame_id` | Per stream, from 0, one per message (a preamble takes its own). |
| 4 | u16 | `chunk_index` | 0 to `chunk_count - 1`. |
| 6 | u16 | `chunk_count` | `ceil(len / chunk_payload)`, at least 1. |
| 8 | u16 | `flags` | |
| 10 | u16 | reserved | 0. |
| 12 | u32 | `pts_ms` | |

Every chunk of a frame carries the same `frame_id`, `flags` and `pts_ms`. An
empty frame is one chunk with no payload. `connection.js`
(`handleStreamChunk`) parses the same layout.

## The camera example

`examples/camera` sends `cam/video` (MJPEG) and `cam/audio` (u-law).

### Video

`camera_server.c`. Two tasks share a one-frame slot under a mutex:

- `camera_task` (priority 6) loops on `esp_camera_fb_get`. With nobody
  watching it returns the buffer and sleeps 100 ms. Otherwise it puts the
  frame in the slot, returns any older frame still there to the driver, and
  wakes the sender.
- `video_task` (priority 5, 24 KB stack in PSRAM) takes the frame, sends it
  and returns the buffer.

The sender always gets the freshest frame, and the driver keeps cycling
buffers while a send blocks. There is no frame rate cap; backpressure paces
the loop. The core of `video_task`:

```c
camera_fb_t *fb = slot_take();
if (fb == NULL) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    continue;
}
if (bitbang_stream_has_subscribers(s_video)) {
    uint32_t pts_ms = (uint32_t) ((uint64_t) fb->timestamp.tv_sec * 1000u +
                                  (uint64_t) fb->timestamp.tv_usec / 1000u);
    bitbang_stream_send(s_video, fb->buf, fb->len, pts_ms,
                        BITBANG_STREAM_FLAG_KEYFRAME);
}
esp_camera_fb_return(fb);
```

Every 200 frames `video_task` logs frame rate, throughput, the stream's
stats and the Wi-Fi link.

The LAN `/stream` endpoint (multipart MJPEG over plain HTTP) allows one
viewer, because the slot holds one frame. While a LAN viewer is connected, it
takes the slot from `video_task`, and the WebRTC stream stops until it leaves.
Over WebRTC, `video_task` feeds every subscriber.

### Audio

`audio_stream.c`. Built only with `CONFIG_BITBANG_AUDIO_STREAM` on an
ESP32-S3, and registered only if the board in `board.c` has a microphone (the
ESP32-S3-EYE's I2S or the XIAO ESP32S3 Sense's PDM). Otherwise no channel
appears.

```c
bitbang_stream_desc_t d = BITBANG_STREAM_DESC_DEFAULT();
d.presentation = "cam";
d.component    = "audio";
d.codec        = "ulaw";
d.rate         = SAMPLE_RATE;          /* 16000 */
return bitbang_stream_register(&d, &s_stream);
```

| | |
|---|---|
| Format | G.711 u-law, 16 kHz mono, one byte per sample |
| Frame | 60 ms, 960 bytes; 976 with the header, one SCTP fragment |
| Queue | 240 ms between the tasks (`AUDIO_QUEUE_MS`) |

The transport's cost is per message, so a small stream should fill one
fragment: up to 1156 bytes of payload, about 72 ms of 16 kHz u-law. 20 ms
frames lost 30 to 60% of messages with video running.

- `audio_capture_task` (priority 6, 6 KB PSRAM stack) reads 20 ms at a time
  from I2S, encodes three reads into a frame stamped at its first sample, and
  queues it without waiting, dropping the oldest frame if the queue is full.
  Capturing and sending in one task cut the real sample rate to 7200-9500 Hz.
- `audio_send_task` (priority 5, 24 KB PSRAM stack) calls
  `bitbang_stream_send`. At priority 3 it starved on the transport's lock and
  fell behind with two viewers.

A deeper queue only adds A/V skew (600 ms cost 150 to 200 ms of it). The
capture task logs levels and send stats once a second, to tell a dead
microphone from a transport problem.

### Pausing for OTA

Both producers stop while firmware is being written: the camera checks
`bitbang_ota_active()` before taking a frame, and audio drops frames in its
send task. See [ota.md](ota.md).

## Browser side

### Attaching a stream

From the camera page (`examples/camera/main/web/index.html`):

```html
<canvas id=v width=640 height=480 data-bitbang-stream=cam></canvas>
<audio data-bitbang-stream=cam controls></audio>
<script src=/__bitbang__/bitbang.js></script>
```

`bitbang.js` scans the page once the DOM is ready. If any element has
`data-bitbang-stream`, it loads `stream-shim.js`, which loads the renderers
the page needs. Each element takes the component in that presentation whose
codec has a renderer for the element's tag:

| Codec | Tags |
|---|---|
| `mjpeg` | `canvas`, `img` |
| `ulaw` | `audio` |

- The value is a presentation (`cam`) or a full label (`cam/video`), which
  must match exactly.
- An element binds to one component; a component can feed several elements.
- Give `<audio>` the `controls` attribute: pressing play is the user gesture
  a browser needs before it plays audio.
- At least one `data-bitbang-stream` element must be in the page when it
  loads, or the shim isn't loaded. For elements added later, call
  `BitBang.streams.rescan()`.

On the LAN the page is top level, not in the bitBang iframe, so there are no
data channels. The camera page checks `window.self === window.top` and shows
`/stream` in an `<img>` instead.

### Subscribing

A component is subscribed while at least one of its elements wants frames.
An element wants them by default; a renderer can say otherwise with
`info.setActive(false)`. The u-law renderer does that while `<audio>` is
paused, so pause stops the device sending. Subscribes go out only when that
state changes, and again after a reconnect. Each is logged in the console as
`[streams] subscribe cam/video`. When a stream disappears, its renderers are
stopped and its elements unbound.

### Reassembly

`connection.js` passes on a frame only when all its chunks have arrived. A
frame older than the newest one delivered is dropped, at most 3 partial frames
are held, and a frame with no payload isn't delivered. A frame id more than
1000 below the newest resets the state, for a device that restarted. Only the
keyframe bit of `flags` reaches the renderer, as `meta.keyframe`; a preamble
arrives as an ordinary frame with `keyframe` false.

### Sync

The shim keeps one clock per presentation in the device's `pts_ms` timebase.
While `<audio>` plays, the u-law renderer publishes its playback position
(about eight times a second; `clock.get()` interpolates between). The MJPEG
canvas renderer holds each frame, up to 30, until the clock reaches its
`pts_ms`. With no clock, or one that hasn't moved for 1000 ms, video draws on
arrival. Pausing audio clears the clock. So a page with only video, or with
audio paused, draws video as it comes.

### Renderers

**MJPEG** (`render-mjpeg.js`). Decodes with `createImageBitmap` and never
draws a frame older than the one shown. A canvas is resized to each frame's
size. An `img` gets an object URL per frame. Syncs only on a canvas.

**u-law** (`render-ulaw.js`). Plays through an AudioWorklet (`pcm-ring.js`)
into the element's `srcObject`, with a fixed makeup gain of 40 that the
element's volume attenuates. Asks for an `AudioContext` at the stream's rate
and resamples if the browser refuses. Buffers about 0.5 s. Play subscribes;
pause unsubscribes. After a reconnect it resumes playing if it was playing.

### Events

The MJPEG renderer dispatches these on its element. Both bubble.

| Event | When | `detail` |
|---|---|---|
| `bitbang-stream-start` | First frame shown. | |
| `bitbang-stream-stats` | About once a second. | `{fps}`, frames painted per second |

```js
addEventListener('bitbang-stream-start', () => draw());
addEventListener('bitbang-stream-stats', e => { fps = e.detail.fps; draw(); });
```

### JS API

| Call | |
|---|---|
| `BitBang.streams.rescan()` | Bind elements added after load. |
| `BitBang.streams.register({codec, tags, create})` | Register a renderer. One registered for a codec is used instead of fetching `render-<codec>.js`. |
| `BitBang.streams.asset(name)` | `'/__bitbang__/' + name`. |
| `__bitbang.subscribe(name)`, `__bitbang.unsubscribe(name)` | Send a subscribe or unsubscribe directly, bypassing the shim's bookkeeping. |

`BitBang.streams` exists only once `bitbang.js` has loaded `stream-shim.js`,
asynchronously. `__bitbang` is set on the page by the outer bitBang page.

`create(el, info)` may be async. `info` has `key`, `presentation`,
`component`, `codec`, `rate`, `setActive(on)` and `clock` (`get()`, NaN with
no clock; `set(ptsMs)`). It returns an object with `frame(bytes, meta)`, where
`meta` is `{ptsMs, keyframe}`, and optionally `stop()`.

## Adding a stream

Device:

1. Pick a presentation and component. Share a presentation only with streams
   that should be in sync.
2. Fill a descriptor from `BITBANG_STREAM_DESC_DEFAULT()`: `presentation`,
   `component`, `codec`, and `rate` for audio.
3. Register between `bitbang_init` and `bitbang_start`, and keep the handle.
4. In your own task, check `bitbang_stream_has_subscribers`, build a whole
   frame, and send it with `bitbang_stream_now_ms()` (or a timestamp on that
   clock) and `BITBANG_STREAM_FLAG_KEYFRAME`.
5. Stop producing while `bitbang_ota_active()` is true.

Page:

1. An element whose tag the codec's renderer supports, with
   `data-bitbang-stream=<presentation>`. For audio, `<audio controls>`.
2. `<script src=/__bitbang__/bitbang.js></script>`.
3. Optionally, `bitbang-stream-start` and `bitbang-stream-stats` for status
   text.
