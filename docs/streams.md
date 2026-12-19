# Media streams

A stream carries live media or data from the device to every browser
watching, such as the camera example's video and audio. On the device, the
app hands `bitbang_stream_send` whole frames (a JPEG, a block of audio), and
bitBang delivers each frame to every page that subscribed. In the page, an
element with a `data-bitbang-stream` attribute plays them.

Each stream has two names:

- a **presentation**, which groups the streams that play together, such as
  the camera example's `cam`. A page element names the presentation it
  plays, and streams in one presentation are kept in sync;
- a **component**, which names one stream within its presentation, such as
  `video` or `audio`.

Together they make the stream's label, `cam/video`. Each stream travels on a
WebRTC data channel of its own, with that label. Every browser session gets
every stream's channel, but the device sends nothing on it until the page
subscribes, which the page does for you. Streams check no
[access bits](api.md#access-bits): anyone with either link, owner or share,
can watch.

The device side is the `bitbang_stream` component, header
`bitbang_stream.h`. The browser side is JavaScript the device serves at
`/__bitbang__/`, which `bitbang.js` loads. The worked example is
`examples/camera` ([The camera example](#the-camera-example)).

## Adding a stream

On the device, register the stream between `bitbang_init` and
`bitbang_start`, then send frames from a task of your own:

```c
#include "bitbang_stream.h"
#include "bitbang_ota.h"
#include "esp_heap_caps.h"

static bitbang_stream_t *s_video;

static void video_task(void *arg)
{
    const size_t cap = 64 * 1024;              /* room for one JPEG */
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    for (;;) {
        if (bitbang_ota_active()) {            /* firmware being written */
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (!bitbang_stream_has_subscribers(s_video)) {
            vTaskDelay(pdMS_TO_TICKS(100));    /* nobody watching */
            continue;
        }
        uint32_t pts_ms = bitbang_stream_now_ms();       /* at capture */
        size_t len = capture_jpeg(buf, cap);             /* yours */
        bitbang_stream_send(s_video, buf, len, pts_ms,
                            BITBANG_STREAM_FLAG_KEYFRAME);   /* blocks */
    }
}

/* in app_main, between bitbang_init and bitbang_start */
bitbang_stream_desc_t d = BITBANG_STREAM_DESC_DEFAULT();
d.presentation = "cam";
d.component    = "video";
d.codec        = "mjpeg";
ESP_ERROR_CHECK(bitbang_stream_register(&d, &s_video));
xTaskCreate(video_task, "video", 8192, NULL, 5, NULL);
```

In the page, an element names the presentation, and `bitbang.js` does the
rest:

```html
<canvas data-bitbang-stream=cam></canvas>
<script src=/__bitbang__/bitbang.js></script>
```

For audio, register a second stream in the same presentation with
`codec = "ulaw"` and its `rate`, and add `<audio data-bitbang-stream=cam
controls></audio>` to the page. The two then play in sync.

## Device side

### Naming

| Field | Example | Meaning |
|---|---|---|
| `presentation` | `"cam"` | The group a page element names in `data-bitbang-stream`. Streams in one presentation share a playback clock; streams in different ones are never synced. |
| `component` | `"video"` | Which stream within the presentation. |

`bitbang_stream_register` joins the two into the label, `cam/video`. Name a
second camera by its role (`"rear"`), not by an index (`"cam2"`). The label
must fit in 63 characters. `bitbang_stream_register` copies the strings, so
they needn't outlive the call.

### Codec and rate

The descriptor's `codec` field names the stream's format: `"mjpeg"` or
`"ulaw"`. Its `rate` field is the sample rate, for audio. Leave `rate` 0 for
MJPEG, and set it for audio: without it, the u-law renderer assumes 16000,
so an 8 kHz stream would play at double speed.

The page plays each codec with a renderer, `render-<codec>.js`, which the
browser loads from the device. Only `render-mjpeg.js` and `render-ulaw.js`
exist. For any other codec, the page must register a renderer of its own
([JS API](#js-api)).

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

A `bitbang_stream_desc_t` describes one stream to `bitbang_stream_register`.
Start from `BITBANG_STREAM_DESC_DEFAULT()`, set `presentation`, `component`
and `codec` (and `rate` for audio), and leave the rest. The macro fills in:

| Field | Default | Meaning |
|---|---|---|
| `chunk_payload` | `BITBANG_STREAM_CHUNK_DEFAULT` (3500) | Payload bytes per chunk, before the 16-byte header. 3500 plus the header is three 1172-byte SCTP fragments, which measured best. Keep it. |
| `stall_ms` | `BITBANG_STREAM_STALL_DEFAULT` (5000) | [Stall detection](#stall-detection). `BITBANG_STREAM_STALL_NEVER` turns it off. |
| `ordered` | false | Deliver chunks in order. |
| `max_packet_lifetime_ms` | 0 | How long the transport keeps resending a chunk. 0: no limit. |
| `max_retransmits` | 0 | How many times it resends a chunk. 0: no limit. |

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
esp_err_t bitbang_stream_register(const bitbang_stream_desc_t *desc,
                                  bitbang_stream_t **out);
```

`bitbang_stream_register` registers the stream that `desc` describes, and
writes its handle to `*out`; the app keeps the handle for sending. Call it
after `bitbang_init` and before `bitbang_start`. `bitbang_start` declares one
data channel per registered stream, and a channel must be declared before the
first browser connects. A stream registered after `bitbang_start` is accepted,
but never gets a channel, so no page ever sees it.

| `bitbang_stream_register` returns | When |
|---|---|
| `ESP_OK` | Registered. |
| `ESP_ERR_INVALID_ARG` | `desc`, or its `presentation`, `component` or `codec`, is NULL, or the label is over 63 characters. |
| `ESP_ERR_INVALID_STATE` | A stream with the same label is already registered. |
| `ESP_ERR_NO_MEM` | There are already 4 streams (`BITBANG_STREAM_MAX`), or there's no PSRAM for the stream's staging buffer (`16 + chunk_payload` bytes). |

The camera example's `app_main`, trimmed, registers its two streams between
the two calls:

```c
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(camera_server_start(board));         /* httpd, camera, tasks */
ESP_ERROR_CHECK(camera_server_register_streams());   /* cam/video */
ESP_ERROR_CHECK(audio_stream_register_stream(board)); /* cam/audio, if a mic */
ESP_ERROR_CHECK(camera_settings_register());
ESP_ERROR_CHECK(bitbang_start(camera_server_handle));
audio_stream_start();                                /* microphone tasks */
```

### Subscribers

The app never handles subscriptions: the page subscribes to a stream when it
has an element to play it, and unsubscribes when it doesn't
([Subscribing](#subscribing)), and `bitbang_start` connects that to the
stream library. Each stream can have one subscriber per browser session, up
to `CONFIG_KVS_MAX_CONCURRENT_STREAMS` sessions (4 in `sdkconfig.bitbang`).

```c
bool bitbang_stream_has_subscribers(bitbang_stream_t *s);
```

`bitbang_stream_has_subscribers` returns true if any page is subscribed to
the stream `s`. Check it before the work of capturing or encoding a frame.

### Sending

```c
int bitbang_stream_send(bitbang_stream_t *s, const void *bytes, size_t len,
                        uint32_t pts_ms, uint16_t flags);
```

`bitbang_stream_send` sends one frame on the stream `s` to every
subscriber. `bytes` and `len` are the whole frame (a JPEG, a block of u-law),
`pts_ms` is when it was captured ([The timebase](#the-timebase)), and
`flags` describes it ([Flags](#flags)). bitBang splits the frame into chunks
and sends each chunk to every subscriber. A failure affects only one
subscriber: the rest of the frame is abandoned for that subscriber, and the
others still get the whole frame.

`bitbang_stream_send` returns the number of subscribers that got the whole
frame. 0 means none, usually because nobody is subscribed. A negative value
is a negated `esp_err_t` (`-ESP_ERR_INVALID_ARG` for a NULL `s`).

`bitbang_stream_send` blocks, so call it from a task of your own, never from
an event handler or callback:

- A frame starts going to a subscriber only if that subscriber's send buffer
  has room for the whole frame. A frame bigger than the whole buffer starts
  once the buffer has mostly drained. Otherwise the frame is skipped for that
  subscriber, and counted in `frames_skipped` ([Statistics](#statistics)).
- Once a frame has started, each later chunk waits up to 1000 ms for room
  (`BITBANG_STREAM_ROOM_WAIT_MS`), then up to 250 ms more in the transport.

That blocking is the backpressure: in the camera example, it's what sets the
frame rate. If capture has a deadline, as audio does, capture in one task and send
from another.

### Flags

| Flag | Value | Meaning |
|---|---|---|
| `BITBANG_STREAM_FLAG_KEYFRAME` | 0x0001 | The frame decodes on its own. Every MJPEG and u-law frame. |
| `BITBANG_STREAM_FLAG_CONFIG` | 0x0002 | Decoder configuration, not a picture. Set by the library on the preamble. |

Pass `BITBANG_STREAM_FLAG_KEYFRAME` unless the codec has inter frames.

### The timebase

```c
uint32_t bitbang_stream_now_ms(void);
```

`bitbang_stream_now_ms` returns `esp_timer_get_time() / 1000`, the time since
boot in milliseconds. Every stream in a presentation must take its `pts_ms`
from this clock, at capture time, because the browser syncs the streams by
comparing their timestamps. A source that
already stamps on it can be used directly: the camera driver's `fb->timestamp`
is one.

### Preamble and keyframe requests

These two are for codecs such as H.264, where a new viewer can't decode
anything until it has some setup data and a keyframe. MJPEG and u-law need
neither, and none of the examples use them.

```c
int bitbang_stream_set_preamble(bitbang_stream_t *s, const void *bytes, size_t len);
```

`bitbang_stream_set_preamble` stores a copy of the setup bytes that every
subscriber to `s` needs first. Each new
subscriber gets it once, on the next `bitbang_stream_send`, as its own message
flagged `BITBANG_STREAM_FLAG_CONFIG`, ahead of the frame. Setting it again
sends the new copy to current subscribers as well; NULL `bytes` clears it.
`bitbang_stream_set_preamble` returns 0, or -1 if the preamble is larger than
`4 * chunk_payload` or there's no memory.

The descriptor's `want_keyframe(user)` callback is called each time a page
subscribes, so the encoder can produce a keyframe for the new viewer. It runs on the SDK's event
thread with its callback list locked, so only set a flag your capture task
reads; don't encode there. Leave it NULL if every frame is a keyframe.

### Stall detection

A subscriber that hasn't taken a whole frame for the descriptor's
`stall_ms` is checked. If its
peer has gone quiet, its slot is freed on every stream and its session is
closed, rather than waiting 30 to 60 s for ICE to notice. If the peer is
still alive and only slow, it keeps its slot and a warning is logged.

### Statistics

```c
void bitbang_stream_take_stats(bitbang_stream_t *s, bitbang_stream_stats_t *out);
```

`bitbang_stream_take_stats` copies the stream's counters into `*out` and
resets them, so each call covers the time since the last one. Call it on
whatever schedule you log.

| Field | Meaning |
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

The times are microseconds, summed since the last call. They say whether a slow
send waited on the lock or in the transport.

## The camera example

`examples/camera` sends `cam/video` (MJPEG) and `cam/audio` (u-law, on an
ESP32-S3 board with a microphone and `CONFIG_BITBANG_AUDIO_STREAM`).

**Video** (`camera_server.c`). A capture task loops on `esp_camera_fb_get`
and puts each frame in a one-frame slot, returning any older frame still
there; a send task takes the freshest frame and sends it:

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

There is no frame rate cap; backpressure from `bitbang_stream_send` paces
the loop, and the driver keeps cycling buffers while a send blocks.

**Audio** (`audio_stream.c`). G.711 u-law, 16 kHz mono, in 60 ms frames of
960 bytes, registered with `codec = "ulaw"` and `rate = 16000`.

What the example learned, for any stream:

- **Capture and send in separate tasks.** A send blocks; capture on the same
  task loses samples or frames. Queue between them without waiting, dropping
  the oldest when full.
- **Fill one SCTP fragment per small message,** up to 1156 bytes of payload.
  The transport's cost is per message, and 20 ms audio frames lost far more
  messages than 60 ms ones.
- **Keep the queue short.** A deeper queue only adds delay, and with it A/V
  skew.

Both producers stop while firmware is being written, checking
`bitbang_ota_active()` ([ota.md](ota.md)).

## Browser side

### Attaching a stream

From the camera page (`examples/camera/main/web/index.html`):

```html
<canvas id=v width=640 height=480 data-bitbang-stream=cam></canvas>
<audio data-bitbang-stream=cam controls></audio>
<script src=/__bitbang__/bitbang.js></script>
```

`bitbang.js` scans the page once the DOM is ready. If any element has a
`data-bitbang-stream` attribute, it loads `stream-shim.js`, bitBang's stream
code for the page, which loads the renderers the page needs.

An element with `data-bitbang-stream=cam` plays the stream in the `cam`
presentation that suits its tag: a `canvas` or `img` plays the MJPEG stream,
and an `audio` element the u-law stream.

| Codec | Plays on |
|---|---|
| `mjpeg` | `canvas`, `img` |
| `ulaw` | `audio` |

- The attribute's value is a presentation (`cam`), or a full label
  (`cam/video`) to pick one stream. Either must match exactly.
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

The page subscribes to a stream while at least one element playing it wants
frames, and unsubscribes when none does. An element wants frames by default;
its renderer can say otherwise with `info.setActive(false)`
([JS API](#js-api)). The u-law renderer does that while `<audio>` is
paused, so pause stops the device sending. Subscribes go out only when that
state changes, and again after a reconnect. Each is logged in the console as
`[streams] subscribe cam/video`. When a stream disappears, its renderers are
stopped and its elements unbound.

### Reassembly

A renderer gets only complete frames, and never one older than the last
delivered.

### Sync

`stream-shim.js` keeps one clock per presentation, in the device's `pts_ms`
timebase.
While `<audio>` plays, the u-law renderer publishes its playback position
(about eight times a second; `clock.get()` interpolates between). The MJPEG
canvas renderer holds each frame, up to 30, until the clock reaches its
`pts_ms`. With no clock, or one that hasn't moved for 1000 ms, video draws on
arrival. Pausing audio clears the clock. So a page with only video, or with
audio paused, draws video as it comes.

### Renderers

**MJPEG** (`render-mjpeg.js`) draws on a `canvas` or an `img`, never showing
a frame older than the one on screen. It syncs to audio only on a canvas.

**u-law** (`render-ulaw.js`) plays through an `<audio controls>` element;
its volume control works as usual. Play subscribes and pause unsubscribes,
so pausing stops the device sending. It buffers about 0.5 s.

### Events

The MJPEG renderer dispatches two events on its element. Both bubble.

| Event | When | `detail` |
|---|---|---|
| `bitbang-stream-start` | First frame shown. | |
| `bitbang-stream-stats` | About once a second. | `{fps}`, frames painted per second |

```js
addEventListener('bitbang-stream-start', () => draw());
addEventListener('bitbang-stream-stats', e => { fps = e.detail.fps; draw(); });
```

### JS API

| Call | What it does |
|---|---|
| `BitBang.streams.rescan()` | Bind elements added after load. |
| `BitBang.streams.register({codec, tags, create})` | Register a renderer. One registered for a codec is used instead of fetching `render-<codec>.js`. |
| `BitBang.streams.asset(name)` | `'/__bitbang__/' + name`. |
| `__bitbang.subscribe(name)`, `__bitbang.unsubscribe(name)` | Send a subscribe or unsubscribe directly, bypassing the shim's bookkeeping. |

`BitBang.streams` exists only once `bitbang.js` has loaded `stream-shim.js`,
asynchronously. `__bitbang` is set on the page by the outer bitBang page.

A renderer passed to `BitBang.streams.register` has three fields: `codec`,
`tags` (the element tags it plays on), and `create(el, info)`, which is
called for each element it plays on and may be async. `info` has `key`, `presentation`,
`component`, `codec`, `rate`, `setActive(on)` and `clock` (`get()`, NaN with
no clock; `set(ptsMs)`). It returns an object with `frame(bytes, meta)`, where
`meta` is `{ptsMs, keyframe}`, and optionally `stop()`.
