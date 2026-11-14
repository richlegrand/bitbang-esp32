# Media streams

This guide covers live media in BitBang: how ESP32 firmware sends a stream,
and how the page the device serves shows it. It has two halves. The device
half is the `bitbang_stream` component in C. The browser half is the
JavaScript the BitBang server supplies to the page.

Related guides:

- [api.md](api.md) -- `bitbang_init`, `bitbang_start` and the rest of the core API.
- [settings.md](settings.md) -- the settings table and panel.
- [console.md](console.md) -- the device log panel.
- [ota.md](ota.md) -- firmware updates, including `bitbang_ota_active`.

Source files referred to below:

| Side    | File |
|---------|------|
| Device  | `components/bitbang_stream/include/bitbang_stream.h` |
| Device  | `components/bitbang_stream/src/bitbang_stream.c` |
| Example | `examples/bitbang_camera/main/camera_server.c` |
| Example | `examples/bitbang_camera/main/audio_stream.c` |
| Example | `examples/bitbang_camera/main/bitbang_camera_main.c` |
| Example | `examples/bitbang_camera/main/web/index.html` |
| Browser | `bitbang-server/web/bitbang.js` |
| Browser | `bitbang-server/web/stream-shim.js` |
| Browser | `bitbang-server/web/render-mjpeg.js` |
| Browser | `bitbang-server/web/render-ulaw.js` |
| Browser | `bitbang-server/web/connection.js` |

The browser files live in the BitBang server repository, not in this one.

## The model in one page

- A stream is one WebRTC data channel. Its label is
  `<presentation>/<component>`, for example `cam/video` or `cam/audio`.
- The channel's protocol string names the codec:
  `bitbang-stream/mjpeg`, or `bitbang-stream/ulaw;rate=16000`.
- The device registers each stream before the first SDP offer. Every
  session then gets every channel.
- Having the channel is not enough to receive frames. A page must
  subscribe, with a control message on the reliable SWSP channel.
- The device sends whole frames. The library splits each frame into
  chunks with a 16-byte header. The browser reassembles them.
- The page names a presentation with a `data-bitbang-stream` attribute.
  The browser shim picks a renderer for each element by codec and tag.
- All streams in one presentation share a playback clock in the browser.
  That is how audio and video stay in sync.

## Device side

### Naming: presentation and component

A stream's name has two parts. `bb_stream_register` joins them with a
slash to form the channel label.

| Field          | Example   | Meaning |
|----------------|-----------|---------|
| `presentation` | `"cam"`   | What a page element binds to. Also the sync domain. |
| `component`    | `"video"` | Which stream inside the presentation. |

The presentation is the part a page spells in `data-bitbang-stream`.
Streams with the same presentation share one playback clock in the
browser. Streams in different presentations are never synced. The header
advises naming a second camera by role (`"rear"`), not by index
(`"cam2"`).

The combined label must fit in 63 characters, or registration fails with
`ESP_ERR_INVALID_ARG`. A label already registered fails with
`ESP_ERR_INVALID_STATE`. The strings are copied, so they need not outlive
the call.

### Codec and rate

`codec` is the bare codec name, such as `"mjpeg"` or `"ulaw"`. Do not add
the `bitbang-stream/` prefix. The library adds it.

`rate` is the sample rate for codecs that have one. When nonzero it is
appended as `;rate=N`. Leave it at zero for MJPEG.

Set `rate` for audio. The browser reads it from the protocol string. If it
is absent, the u-law renderer assumes 16000 (`render-ulaw.js`).

The browser loads a renderer named `render-<codec>.js` from
`/__bitbang__/`. Today the server ships `render-mjpeg.js` and
`render-ulaw.js`. Any other codec string has no renderer.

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
} bb_stream_desc_t;
```

Start from `BB_STREAM_DESC_DEFAULT()` and set only what is specific to
your stream. The macro fills in:

| Field                    | Default | Notes |
|--------------------------|---------|-------|
| `chunk_payload`          | `BB_STREAM_CHUNK_DEFAULT` (3500) | Bytes of payload per chunk, before the header. |
| `stall_ms`               | `BB_STREAM_STALL_DEFAULT` (5000) | See "Stall detection". |
| `ordered`                | `false` | Unordered delivery. |
| `max_packet_lifetime_ms` | `0`     | No lifetime limit. |
| `max_retransmits`        | `0`     | No retransmit limit. |

If you fill the struct by hand, zero in `chunk_payload` or `stall_ms`
still means the default. Use `BB_STREAM_STALL_NEVER` to turn stall
detection off.

`BB_STREAM_CHUNK_DEFAULT` is `3 * 1172 - 16`. usrsctp fragments at 1172
bytes, so one chunk plus its header is three SCTP fragments. The header
says to keep the default unless you have measured something better.

### Reliability and ordering

The defaults are unordered, with no lifetime and no retransmit limit. The
header calls this the right policy for live media. A late frame is worth
less than the next one, and waiting for a retransmission delays every
frame behind it.

Set `ordered = true` only for a channel that carries something other than
media. The header notes that the two reliability limits had no effect on
any path that was measured. They are still passed to the transport.

### Registering

```c
static bb_stream_t *s_video;

esp_err_t camera_server_register_streams(void)
{
    bb_stream_desc_t video = BB_STREAM_DESC_DEFAULT();
    video.presentation = "cam";
    video.component    = "video";
    video.codec        = "mjpeg";
    return bb_stream_register(&video, &s_video);
}
```

When to call it:

- After `bitbang_init` and before `bitbang_start`.
- `bitbang_start` calls `bb_stream_declare_all`, which declares every
  registered stream as a data channel. A channel only reaches the SDP if
  it is declared before the first offer.
- Do not call `bb_stream_declare_all` yourself. A second call logs a
  warning and does nothing.

The camera example's `app_main` shows the order:

```c
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(camera_server_start());             /* httpd, camera, handlers */
ESP_ERROR_CHECK(camera_server_register_streams());  /* video and audio */
ESP_ERROR_CHECK(camera_settings_register());
ESP_ERROR_CHECK(bitbang_start(camera_server_handle));
audio_stream_start();                               /* microphone tasks */
```

Limits:

- At most 4 streams per device (`BB_STREAM_MAX` in `bitbang_stream.c`).
- Each stream allocates a staging buffer of `16 + chunk_payload` bytes in
  PSRAM at registration.

### Wiring the events

The stream library needs three events from the WebRTC layer: a channel
opened, a peer left, and a subscribe control message. `bitbang_start`
does not connect these for you. In the camera example, `camera_server.c`
does it with the setters from `bitbang_verify.h`:

```c
static int on_control(const char *peer_id, void *dc, const char *type,
                      const void *msg, void *user)
{
    if (strcmp(type, "stream") != 0) {
        return -1;                       /* not ours */
    }
    const cJSON *name = cJSON_GetObjectItem((const cJSON *) msg, "name");
    if (!cJSON_IsString(name)) {
        return 0;
    }
    bool want = !cJSON_IsFalse(cJSON_GetObjectItem((const cJSON *) msg, "on"));
    bb_stream_on_control(peer_id, cJSON_GetStringValue(name), want);
    return 0;
}

static void on_peer_gone(const char *peer_id) { bb_stream_on_peer_gone(peer_id); }

static void on_channel_open(void *dc, const char *label, const char *peer_id)
{
    bb_stream_on_channel_open(dc, label, peer_id);
}

/* during setup, before bitbang_start */
bitbang_swsp_set_control_handler(on_control, NULL);
bitbang_set_channel_open_handler(on_channel_open);
bitbang_set_peer_gone_handler(on_peer_gone);
```

These handlers run on the SDK's event thread with its callback list
locked. Keep them short. The `bb_stream_on_*` functions take one short
mutex per stream and return.

`bb_stream_on_control` returns `false` if the name is not a registered
stream, so your own control handler can fall through to other messages.
The example accepts unknown stream names quietly.

The subscribe message the browser sends on SWSP stream 0 is:

```json
{"type":"stream","name":"cam/video","on":true}
```

An absent `on` means subscribe in the example handler. The browser always
sends it.

### Subscribers and fan-out

Each stream has a fixed table of subscriber slots. Its size is
`CONFIG_KVS_MAX_CONCURRENT_STREAMS`, which is the session cap (4 in
`sdkconfig.bitbang`).

What happens to a slot:

1. A channel opens. The stream takes a free slot for that peer, marked
   not subscribed. Every session gets every channel, so a page that only
   connected also holds a slot.
2. If no slot is free, the stream reclaims one whose peer never
   subscribed. If none qualify, it logs "no free subscriber slot".
3. The page subscribes. The slot is marked subscribed and its stall clock
   restarts.
4. The page unsubscribes, or the peer goes away. The slot is freed on
   every stream for that peer.

`bb_stream_send` sends each frame to every subscribed slot. It stages
each chunk once and sends it to each subscriber in turn. A failure belongs
to one subscriber. The rest of that subscriber's frame is abandoned, and
the others still get the whole frame.

`bb_stream_has_subscribers(s)` returns true if any slot is subscribed.
Check it before doing expensive work to make a frame. The camera example
checks it before publishing a captured frame.

### Sending

```c
int bb_stream_send(bb_stream_t *s, const void *bytes, size_t len,
                   uint32_t pts_ms, uint16_t flags);
```

- `bytes`, `len` -- one whole frame. One JPEG, or one block of u-law.
- `pts_ms` -- capture time in milliseconds on the shared timebase.
- `flags` -- see the table below.

Return value:

| Value    | Meaning |
|----------|---------|
| `> 0`    | Number of subscribers that took the whole frame. |
| `0`      | No subscriber took it. Usually nobody is subscribed. It is also 0 if every subscriber was skipped or failed. |
| `< 0`    | Negative `esp_err_t`, for example a NULL stream. |

Call it from your own producer task, never from an event handler.
`bb_stream_send` can block:

- A frame starts for a subscriber only when that subscriber's send buffer
  has room for the whole frame. Otherwise the frame is skipped for it and
  counted in `frames_skipped`.
- Once started, each later chunk waits up to 1000 ms for room
  (`BB_STREAM_ROOM_WAIT_MS`).

That blocking is the backpressure. In the camera example, it is what sets
the frame rate.

### Flags

| Flag                      | Value    | Use |
|---------------------------|----------|-----|
| `BB_STREAM_FLAG_KEYFRAME` | `0x0001` | The frame decodes on its own. Every MJPEG frame and every u-law frame. |
| `BB_STREAM_FLAG_CONFIG`   | `0x0002` | Decoder configuration, not a picture. Set by the library on the preamble. |

You normally pass `BB_STREAM_FLAG_KEYFRAME` and nothing else.

### The timebase

```c
uint32_t bb_stream_now_ms(void);   /* esp_timer_get_time() / 1000 */
```

Every stream in a presentation must stamp `pts_ms` from the same
monotonic clock. The browser syncs streams by comparing timestamps.

- The camera example uses the driver's `fb->timestamp`, which is on the
  same timer.
- The audio example uses `esp_timer_get_time() / 1000`, which is what
  `bb_stream_now_ms` returns.

Use `bb_stream_now_ms()` unless your source already stamps on this
timebase.

### Preamble and keyframe requests

These exist for codecs such as H.264, where a new viewer cannot decode
anything without setup data. Nothing in the tree uses them yet. MJPEG and
u-law need neither.

`bb_stream_set_preamble(s, bytes, len)`:

- Stores a copy of bytes every subscriber needs before any frame decodes.
- Each new subscriber gets it once, on the next `bb_stream_send`, as its
  own message with `BB_STREAM_FLAG_CONFIG`, ahead of the frame.
- Setting it again owes the new copy to all current subscribers.
- `NULL` clears it.
- It is refused if larger than `4 * chunk_payload`.

`want_keyframe` in the descriptor:

- Called on every subscribe, with `user`.
- Runs on the SDK event thread with its callback list locked. Only set a
  flag that your capture task reads. Do not encode here.
- Leave it `NULL` if every frame is a keyframe.

### Stall detection

A subscriber that takes no whole frame for `stall_ms` may be gone. The
library checks the link before it decides:

- If the peer is still sending (acknowledgements count) and its receive
  window is open, it is slow, not gone. The slot is kept and a warning is
  logged once per `stall_ms`.
- Otherwise the slot is freed on every stream, and the peer's session is
  closed with `app_webrtc_close_peer`.

The clock starts when the channel opens and restarts on each subscribe.
The default of 5000 ms is chosen in the header to cover a slow start on a
relay. The header explains why this matters: there are few slots, and a
stuck page would otherwise hold one.

A send that fails because the peer no longer resolves to a session frees
the slot at once.

### Statistics

`bb_stream_take_stats(s, &out)` copies the counters and clears them. You
choose how often to call it.

| Field                | Meaning |
|----------------------|---------|
| `frames_sent`        | Frames that reached at least one subscriber. |
| `chunks_sent`        | Chunks sent, summed over subscribers. |
| `chunks_dropped`     | Chunks abandoned mid-frame after a send failed. |
| `bytes_sent`         | Payload bytes of delivered frames, counted once, not per peer. |
| `frames_skipped`     | Frames not started for a subscriber because its buffer had no room. Per subscriber. |
| `lock_us`            | Time spent acquiring the stream's lock in `bb_stream_send`. |
| `transport_us`       | Time spent inside the transport send call. |
| `transport_worst_us` | Slowest single transport call. |
| `sends`              | Number of transport calls, for averaging `transport_us`. |

The timing fields are in microseconds, summed over the window. They tell
you where a slow send spent its time: waiting on the stream lock, or in
the transport.

### Wire format

Each data channel message is one chunk. The library writes a 16-byte
little-endian header in front of the payload:

| Offset | Type | Field         | Notes |
|--------|------|---------------|-------|
| 0      | u32  | `frame_id`    | Per stream, starts at 0, increments per message. |
| 4      | u16  | `chunk_index` | 0 to `chunk_count - 1`. |
| 6      | u16  | `chunk_count` | `ceil(len / chunk_payload)`, at least 1. |
| 8      | u16  | `flags`       | `0x0001` keyframe, `0x0002` config. |
| 10     | u16  | reserved      | Always 0. |
| 12     | u32  | `pts_ms`      | Capture time, ms since boot. |

Details:

- All chunks of a frame carry the same `frame_id`, `flags` and `pts_ms`.
- A preamble uses its own `frame_id`, so it is never joined to the frame
  after it.
- An empty frame still goes out as one chunk with no payload.
- The design note `av-streaming-api.md` (in `bitbang-docs`) is named in
  the source as the authority for this header.

The browser parses the same layout in `connection.js`
(`handleStreamChunk`). Offsets, sizes and byte order agree with the
device. See "Reassembly in the browser" for how it uses each field.

## The camera example

The example sends two streams in the `cam` presentation: MJPEG video and
u-law audio. Read `camera_server.c` and `audio_stream.c` for full detail.
This section covers what you need to write your own producer.

### Video: camera_task, the hand-off slot, video_task

Two tasks share one frame slot (`s_slot`), guarded by a mutex.

- `camera_task` (priority 6) calls `esp_camera_fb_get` in a loop. If
  nobody is subscribed it returns the buffer and sleeps 100 ms.
  Otherwise it puts the new frame in the slot. If an older frame was
  still there, that one is returned to the driver at once. Then it
  notifies the sender.
- `video_task` (priority 5, 24 KB stack in PSRAM) takes the frame from
  the slot, sends it, and returns the buffer.

Why split capture and send: the driver's frame queue is FIFO. A deep
queue hands over old frames, and a shallow one starves DMA while the
network holds a buffer. With a one-deep slot that a newer frame replaces,
the sender always gets the freshest frame. The driver keeps cycling
buffers even while a send is blocked.

The core of `video_task`:

```c
camera_fb_t *fb = slot_take();
if (fb == NULL) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    continue;
}
if (bb_stream_has_subscribers(s_video)) {
    uint32_t pts_ms = (uint32_t) ((uint64_t) fb->timestamp.tv_sec * 1000u +
                                  (uint64_t) fb->timestamp.tv_usec / 1000u);
    if (bb_stream_send(s_video, fb->buf, fb->len, pts_ms,
                       BB_STREAM_FLAG_KEYFRAME) > 0) {
        /* count a delivered frame */
    }
}
esp_camera_fb_return(fb);
```

There is no frame rate cap. `bb_stream_send` blocks when the transport is
full, and that paces the loop.

### Why one viewer

The "one viewer" rule is about the LAN `/stream` endpoint
(multipart MJPEG over plain HTTP), not about WebRTC.

- The hand-off slot holds one frame. Two consumers would steal frames
  from each other. So `stream_handler` refuses a second `/stream` client.
- While a LAN viewer is connected, it borrows the slot: the camera task
  wakes the HTTP handler instead of `video_task`. The WebRTC stream
  stops for that time. When the LAN viewer leaves, the slot goes back to
  `video_task`.

Over WebRTC, one `video_task` feeds any number of subscribers, up to the
slot limit. The fan-out happens inside `bb_stream_send`.

### The stats lines

`video_task` logs two lines:

- Every 5 s while someone is watching: `video 5s: <fps> fps, <KB/s>,
  <KB/frame>`. It counts frames and bytes itself. The window restarts
  when nobody is watching.
- Every 200 frames (`STATS_WINDOW`): frame count, fps, KB/s, KB/frame,
  chunks sent, abandoned and skipped (from `bb_stream_take_stats`), and
  RSSI, PHY mode and channel. The comment explains the 200: at about
  10 fps that is about 20 s, long enough to smooth Wi-Fi jitter.

The 5 s line shows how fast a stream gets going. The 200-frame line is
the one to read trends from.

`camera_task` also logs every 5 s: frames captured, frames displaced,
`fb_get` wait times, and its stack margin.

### Audio: audio_stream.c

Audio is off unless `CONFIG_BITBANG_AUDIO_STREAM` is set in menuconfig,
and the board declares microphone pins in `board_config.h`. Without both,
`audio_stream_register_stream` registers nothing, so no channel appears.

Registration, in the same presentation as video:

```c
bb_stream_desc_t d = BB_STREAM_DESC_DEFAULT();
d.presentation = "cam";
d.component    = "audio";
d.codec        = "ulaw";
d.rate         = SAMPLE_RATE;          /* 16000 */
return bb_stream_register(&d, &s_stream);
```

The format:

| Property   | Value |
|------------|-------|
| Codec      | G.711 u-law, one byte per sample |
| Rate       | 16 kHz mono |
| Frame      | 60 ms = 960 samples = 960 bytes |
| Message    | 976 bytes with the header, inside one 1172-byte SCTP fragment |
| Flags      | `BB_STREAM_FLAG_KEYFRAME` on every frame |

The 16 kHz rate was picked with echo cancellation and two-way audio in
mind. The 60 ms frame was picked for the transport: the cost is per
packet, and 60 ms still fits one packet (see "Performance notes").

Two tasks, both with PSRAM stacks:

- `audio_capture_task` (priority 6, 6 KB). It reads 20 ms from I2S,
  converts to 16 kHz mono PCM, encodes u-law, and collects three reads
  into one frame. The `pts_ms` is taken at the frame's first sample. It
  puts the frame on a queue without waiting. If the queue is full, the
  oldest frame is dropped. It never touches the transport.
- `audio_send_task` (priority 5, 24 KB). It takes frames from the queue
  and calls `bb_stream_send`. It skips frames while
  `bitbang_ota_active()` is true.

The queue holds 240 ms (`AUDIO_QUEUE_MS`). The comment warns that a
deeper queue only adds A/V skew.

Two kinds of microphone:

| Board type         | Capture | Processing |
|--------------------|---------|------------|
| Standard I2S (S3-EYE) | 48 kHz, stereo | Keep one slot, average each 3 samples to 16 kHz. |
| PDM (XIAO ESP32S3 Sense) | 16 kHz, mono | Hardware decimates. Then a DC blocker. |

The I2S part is captured as stereo on purpose. Asking the driver for mono
gave every sample twice. The microphone also would not run at 16 kHz.

The DC blocker is a one-pole high-pass, `y = x - x[-1] + 0.995 * y[-1]`,
with a corner near 13 Hz. The S3's PDM receiver has no high-pass filter,
and a wandering DC offset sounded like static and clicks through u-law.
The I2S microphone removes DC itself, so only the PDM path uses it.

The capture task logs once a second: sample rate measured, peak, RMS,
min, max, mean, repeat and jump counts, and the stream's send stats. Use
it to tell a dead microphone from a transport problem.

### Pausing for OTA

Both producers stop sending while a firmware image is being written. The
camera checks `bitbang_ota_active()` before taking a frame. Audio drops
frames in its send task. See [ota.md](ota.md).

## Browser side

### How the page gets the code

The device page includes one script, served by the BitBang server:

```html
<script src=/__bitbang__/bitbang.js></script>
```

`bitbang.js` scans the page. If any element has `data-bitbang-stream`, it
loads `stream-shim.js`. The shim then loads a renderer module per codec,
on demand, from `/__bitbang__/render-<codec>.js`.

The firmware names only `bitbang.js`. Everything behind it can change on
the server without a reflash.

### Attaching a stream: data-bitbang-stream

From the camera page (`web/index.html`):

```html
<canvas id=v width=640 height=480 data-bitbang-stream=cam></canvas>
<audio data-bitbang-stream=cam controls></audio>
<script src=/__bitbang__/bitbang.js></script>
```

Both elements name the presentation `cam`. The shim gives each element
the component whose codec has a renderer for that element's tag:

| Element    | Matches     | Because |
|------------|-------------|---------|
| `<canvas>` | `cam/video` | `mjpeg` renders to `canvas` and `img`. |
| `<audio>`  | `cam/audio` | `ulaw` renders to `audio` only. |

Rules:

- The value can be a presentation (`cam`) or a full label (`cam/video`).
  A value with a slash must match the label exactly.
- An element binds to at most one component.
- One component can feed several elements, for example two canvases.
- The `<audio>` element should have `controls`. Pressing play is the user
  gesture a browser needs to start audio.

### The path a frame takes

1. The device's channel opens. `connection.js` sees a protocol starting
   with `bitbang-stream/` and parses the label into presentation and
   component, and the protocol into codec and optional rate.
2. `connection.js` posts the list of streams to the page over a
   `MessagePort`, as `{type: 'streams', streams: [...]}`.
3. The shim binds elements to streams and loads the renderers they need.
4. For each bound component, the shim posts `{type: 'subscribe', name,
   on}` on the port. `connection.js` turns that into the SWSP control
   message `{"type":"stream","name":...,"on":...}`.
5. Chunks arrive. `connection.js` reassembles each frame and transfers
   it to the page as `{type: 'frame', key, data, ptsMs, keyframe}`.
6. The shim calls `frame(bytes, meta)` on each renderer instance for that
   component.

### Subscribe and unsubscribe

The shim keeps a set of "active" tokens per component, one per bound
element. The component is subscribed while the set is non-empty.

- By default an element is active, so it subscribes once bound.
- A renderer can call `info.setActive(false)` to say it does not want
  frames. The u-law renderer does this while the `<audio>` element is
  paused. So pause really stops the device sending, not just the sound.
- The shim only sends a message when the subscribed state changes.
- If the port is replaced, for example after a reconnect, the shim marks
  everything unsubscribed and subscribes again.
- When a stream disappears from the list, its renderers are stopped and
  the elements unbound.

Each subscribe and unsubscribe is logged in the browser console as
`[streams] subscribe cam/video`.

`connection.js` also scans the page once at load. Any
`data-bitbang-stream` value that is a full label (not a presentation) is
subscribed directly at that point.

### Reassembly in the browser

`handleStreamChunk` in `connection.js` keeps state per component:

- Messages shorter than 16 bytes, or with `chunk_count == 0` or
  `chunk_index >= chunk_count`, are ignored.
- Only the keyframe bit of `flags` is read. It is passed on as
  `meta.keyframe`.
- `pts_ms` is taken from the first chunk seen for a frame.
- A frame is delivered only when all its chunks are in.
- Frames with an id at or below the newest delivered frame are dropped.
- At most 3 partial frames are held (`VIDEO_FRAME_SLOTS`). When a frame
  completes, older partial frames are discarded.
- If a frame id is more than 1000 below the newest, the state is reset.
  That handles a device restart.
- A frame with zero payload bytes is not delivered.

### The shared presentation clock

The shim keeps one clock per presentation, in the device's `pts_ms`
timebase.

- The u-law renderer publishes the current playback position with
  `info.clock.set(ptsMs)`. It does this only while the element is
  playing.
- The MJPEG canvas renderer reads `info.clock.get()`. When there is a
  clock, it holds each frame until the clock reaches the frame's
  `ptsMs`, then paints it. It holds at most 30 frames.
- `clock.get()` interpolates with wall time between updates, because the
  audio side reports about eight times a second.
- With no clock, `get()` returns `NaN` and video is drawn as it arrives.
- A clock that has not moved for 1000 ms (`CLOCK_STALE_MS`) counts as no
  clock. Pausing audio clears the clock at once.

So sync is opt-in. A page with only video draws on arrival. A page with
audio playing draws video against the audio.

This only works if the device stamps both streams from the same clock.
See "The timebase".

### Renderers

**MJPEG** (`render-mjpeg.js`), tags `canvas` and `img`:

- Decodes with `createImageBitmap`.
- On a canvas, resizes the canvas to the frame size when it changes,
  then draws.
- On an `img`, uses an object URL per frame.
- Only the newest decode is drawn, so frames never step backward.

**u-law** (`render-ulaw.js`), tag `audio`:

- Decodes with a 256-entry table and applies a fixed makeup gain of 40.
  The element's own volume works from there.
- Plays through an AudioWorklet (`pcm-ring.js`) into a
  `MediaStreamAudioDestinationNode`, which becomes the element's
  `srcObject`.
- Asks for an `AudioContext` at the stream's rate. The worklet resamples
  if the browser refuses.
- Buffers about 0.5 s (`targetSamples`).
- Play subscribes. Pause unsubscribes and clears the clock.
- After a reconnect, it resumes playing if it was playing before.

### Events and JS API

Events dispatched on the element by the MJPEG renderer. Both bubble, so
the camera page listens on `window`:

| Event                  | When | `detail` |
|------------------------|------|----------|
| `bitbang-stream-start` | First frame shown. | none |
| `bitbang-stream-stats` | About once a second. | `{fps}`, frames painted per second |

From `index.html`:

```js
addEventListener('bitbang-stream-start', () => draw());
addEventListener('bitbang-stream-stats', e => { fps = e.detail.fps; draw(); });
```

Functions a page can call:

| Call | From | What it does |
|------|------|--------------|
| `window.BitBang.streams.rescan()` | `stream-shim.js` | Binds elements added after load. |
| `window.BitBang.streams.register(def)` | `stream-shim.js` | Registers a renderer: `{codec, tags, create(el, info)}`. |
| `window.BitBang.streams.asset(name)` | `stream-shim.js` | Returns `/__bitbang__/` + `name`. |
| `window.__bitbang.subscribe(name)` | `connection.js` | Sends a subscribe for `name` directly. |
| `window.__bitbang.unsubscribe(name)` | `connection.js` | Sends an unsubscribe for `name` directly. |

Notes:

- `window.BitBang.streams` exists only after `stream-shim.js` has loaded,
  which `bitbang.js` does asynchronously.
- `__bitbang.subscribe` bypasses the shim's bookkeeping. Prefer
  `data-bitbang-stream` plus `rescan()` when the element exists.

A renderer's `create(el, info)` receives `info` with `key`,
`presentation`, `component`, `codec`, `rate`, `setActive(on)` and
`clock`. It returns an object with `frame(bytes, meta)` and optionally
`stop()`. `meta` is `{ptsMs, keyframe}`. A renderer already registered
for a codec is used instead of fetching `render-<codec>.js`.

### Opening the page on the LAN

On the LAN the page is top level, not inside the BitBang iframe, so there
is no data channel. The camera page detects this
(`window.self === window.top`), hides the canvas, and shows `/stream` in
an `<img>` instead. That is the multipart endpoint described in "Why one
viewer".

## Adding your own stream

Device:

1. Pick a presentation and component. Reuse an existing presentation only
   if the streams should be in sync.
2. Fill a descriptor from `BB_STREAM_DESC_DEFAULT()`. Set
   `presentation`, `component`, `codec`, and `rate` if the codec has one.
   The codec must be one the server has a renderer for (`mjpeg`, `ulaw`).
3. Call `bb_stream_register` after `bitbang_init` and before
   `bitbang_start`. Keep the `bb_stream_t *`.
4. Make sure the three events reach the library: `bb_stream_on_control`,
   `bb_stream_on_channel_open` and `bb_stream_on_peer_gone`. The camera
   example's `camera_server.c` shows how.
5. In your own task, check `bb_stream_has_subscribers`, build a whole
   frame, and call `bb_stream_send` with a `pts_ms` from
   `bb_stream_now_ms()` (or the same timebase) and
   `BB_STREAM_FLAG_KEYFRAME`.
6. Keep capture and send in separate tasks if capture has a deadline.
   `bb_stream_send` can block.
7. Log `bb_stream_take_stats` on your own schedule.

Page:

1. Add an element whose tag the codec's renderer supports, with
   `data-bitbang-stream=<presentation>`.
2. For audio, use `<audio controls>`.
3. Include `<script src=/__bitbang__/bitbang.js></script>`.
4. Listen for `bitbang-stream-start` and `bitbang-stream-stats` if you
   want status text.

## Performance notes

Only numbers stated in code comments are listed. Each row names its file.

| Finding | Source |
|---------|--------|
| One-fragment chunks inflated srtt to 114-120 ms and raised the worst wait from 64 to 143 ms. Three fragments per chunk is the measured choice. | `bitbang_stream.h` (`BB_STREAM_CHUNK_DEFAULT`) |
| A stall rule based on 3 failed frames dropped a phone 1.39 s after its channel opened. Hence a 5000 ms time-based stall. | `bitbang_stream.h` (`BB_STREAM_STALL_DEFAULT`) |
| A frame is 15 to 20 KB. The congestion window settles at 33 to 41 KB on a LAN. On cellular, whole-frame messages stalled: 125 of 126 frames displaced. | `camera_server.c` |
| With buffers down to 97 KB, the transport self-limits at about 284 KB/s on the test link. | `camera_server.c` |
| An idle session held after a stall takes 30 to 60 s to time out on ICE consent. Hence closing the session on stall. | `bitbang_stream.c` (`missed_frame`) |
| 20 ms audio frames lost 30 to 60% of messages with video running. 60 ms frames (976 bytes) fit one 1172-byte fragment. Above about 72 ms a frame takes two. | `audio_stream.c` (`FRAME_MS`) |
| Capture and send in one task cut capture from 16000 Hz to 7200-9500 Hz. | `audio_stream.c` |
| Audio send at priority 3 waited 6-8 ms with one viewer, 76-120 ms with two, against a 60 ms frame interval. Priority 5 fixed it. | `audio_stream.c` (`audio_stream_start`) |
| A 600 ms audio queue cost 150 to 200 ms of A/V skew and fixed nothing. 240 ms is used. | `audio_stream.c` (`AUDIO_QUEUE_MS`) |
| kvs_webrtc INFO logging at 115200 baud caused a 14.2 ms average gap between frames. `bitbang_start` holds it to WARN. | `components/bitbang/src/bitbang.c` |
| Audio arrival jitter: p50 61 ms, p95 117, p99 160, max 351. | `pcm-ring.js` |
