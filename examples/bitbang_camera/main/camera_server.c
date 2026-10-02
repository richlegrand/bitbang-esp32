/*
 * A camera web server, written against the stock esp_http_server API and
 * nothing else. It does not know it is being reached over a data channel.
 *
 * Written rather than lifted: the closest ready-made server is esp-who's
 * app_httpd.cpp, which is C++ and pulls in their whole module tree
 * (detection pipelines, board peripherals). This is the same handful of
 * httpd calls that file uses -- register_uri_handler, resp_set_type,
 * resp_set_hdr, resp_send, resp_send_chunk -- without the dependency.
 *
 * /         the page: a canvas and an audio element bound to the "cam"
 *            presentation. Neither is fed from here -- the browser-side shim
 *            renders whatever this device declares
 * /capture   one frame
 * /stream    multipart/x-mixed-replace, the handler that never returns
 * /stats     rssi, for the line under the video
 *
 * The sensor controls were /control and /status and a sidebar built by script
 * in this file. They are a settings table now -- see camera_settings.c -- which
 * the settings page renders and a terminal client can read. What went with them
 * was a second implementation of typed controls, ranges, choices and
 * dependencies, written in a C string and changeable only by reflashing.
 */

/* This file never includes Arduino.h, so nothing derives LOG_LOCAL_LEVEL from
 * the Tools > Core Debug Level menu for it, and it falls back to the level the
 * libraries were built at -- error. The menu only defines CORE_DEBUG_LEVEL;
 * turning that into something esp_log.h reads is left to each file. Without
 * this, raising the menu in the IDE silences this file anyway, which reads as
 * the setting not working. Must precede esp_log.h. */
#if defined(CORE_DEBUG_LEVEL) && !defined(LOG_LOCAL_LEVEL)
#define LOG_LOCAL_LEVEL CORE_DEBUG_LEVEL
#endif

#include <string.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_camera.h"
#include "cJSON.h"
#include "bitbang_verify.h"
#include "bitbang_httpd.h"
#include "bitbang_ota.h"
#include "bitbang_settings.h"
#include "app_webrtc.h"
#include "lwip/sockets.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "camera_server.h"
#include "audio_stream.h"
#include "bitbang_stream.h"
#include "board_config.h"

static const char *TAG = "camera_server";

/* Frames go out on their own data channel, not through httpd.
 *
 * That removes the whole HTTP pipeline from the video path -- chunked
 * encoding, multipart framing, the 8 KB coalescing buffer, the SWSP header and
 * two copies of every byte -- and leaves one frame per SCTP message, so the
 * message boundary is the frame boundary. It also renders on iOS, where
 * multipart/x-mixed-replace does not. */
/* The channel label and its protocol are composed by bitbang_stream from the
 * presentation, component, codec and rate in the desc. See bitbang_stream.h --
 * the presentation in particular is the sync domain, not just a name. */

/* Frames go out in chunks rather than one message each.
 *
 * A whole frame is 15 to 20 KB, and the congestion window on this link settles
 * at 33 to 41 KB -- so on a LAN a frame fits and one message per frame works.
 * On cellular the window is a fraction of that, and a single message then needs
 * several round trips before any of it can be acknowledged. That is what
 * stalled the stream: every send hit the 5 s timeout and 125 of 126 frames were
 * displaced, while the connection itself stayed healthy the whole time. The
 * message was too big for the window, not the buffer too small.
 *
 * A chunk that fits inside even a small window clears in one round trip, so the
 * transport keeps making progress instead of blocking on a message it cannot
 * move. It also gives the lifetime policy something it can act on: under load
 * it abandons chunks, and a frame missing any chunk is discarded by the
 * receiver rather than held.
 *
 * 16 byte header, little-endian, matching the rest of the wire format:
 *
 *    0  u32  frame id      monotonic, never reused, so no wraparound compare
 *    4  u16  chunk index
 *    6  u16  chunk count
 *    8  u16  flags         bit 0 = keyframe, the rest reserved
 *   10  u16  reserved      must be zero
 *   12  u32  pts_ms        capture time, milliseconds since boot
 *
 * pts and the keyframe flag are here before anything needs them. Audio has to
 * share a timebase with video to be synchronized, and H.264 cannot be decoded
 * without knowing which frames are independent -- adding either later means a
 * version negotiation across firmware, Python and the browser. See
 * av-streaming-api.md.
 *
 * Written by bitbang_stream, not here. Its BB_STREAM_CHUNK_DEFAULT also
 * carries the fragment-point reasoning that used to sit below this. */

/* The slot table, the peer matching and the reclaim rules moved to
 * bitbang_stream, which is also where audio's second copy of them went. */
static bb_stream_t *s_video;

/* {"type":"stream","name":"cam/video","on":true} on stream 0.
 *
 * Named rather than implied, so audio can use the same message without a
 * second design. A name this device does not have is accepted quietly: that is
 * a page written for a device with more streams, not an error.
 *
 * Matched by peer rather than by handle -- this arrives on stream 0 and
 * carries that channel's handle, not the video one. */
static int on_control(const char *peer_id, void *dc, const char *type,
                      const void *msg, void *user)
{
    (void) dc; (void) user;
    if (strcmp(type, "stream") != 0) {
        return -1;                      /* not ours; let it fall through */
    }
    const cJSON *root = (const cJSON *) msg;
    const cJSON *name = cJSON_GetObjectItem(root, "name");
    if (!cJSON_IsString(name)) {
        return 0;
    }
    const cJSON *on = cJSON_GetObjectItem(root, "on");
    bool want = !cJSON_IsFalse(on);     /* absent means subscribe */

    /* Whichever stream the name belongs to, without this file knowing which
       streams exist. It used to ask the audio component first by name and
       then check for its own channel, which meant every new component
       appeared here. */
    bb_stream_on_control(peer_id, cJSON_GetStringValue(name), want);
    return 0;
}

/* A peer left, a channel opened. Both go straight to bitbang_stream, which
 * holds the slots for every stream and releases them for all of them at
 * once.
 *
 * This file used to do the work for video and then call the audio component
 * by name to do the same for audio -- six such calls in all. That is the
 * arrangement where whichever component happens to own the callbacks
 * accumulates knowledge of every other, and a third one means editing this
 * file again.
 *
 * Runs on the SDK's event thread with its callback list locked, so it takes
 * one short mutex per stream and does nothing else. Anything slower here
 * stalls every other event behind it. */
static void on_peer_gone(const char *peer_id)
{
    bb_stream_on_peer_gone(peer_id);
}

static void on_channel_open(void *dc, const char *label, const char *peer_id)
{
    bb_stream_on_channel_open(dc, label, peer_id);
}

/* Subscribed, not merely connected.
 *
 * A channel opens on every session because the device declares it once, before
 * any offer -- so a page that never wanted video used to become a viewer just
 * by connecting, and the device encoded once and sent twice. Opening the
 * settings page halved the frame rate of the camera page beside it, and two
 * browser tabs did the same thing earlier for the same reason.
 *
 * The subscribe arrives on stream 0 rather than on this channel, because this
 * one is maxRetransmits 0 and a dropped subscribe would leave a viewer
 * silently blank. */
static bool viewers_present(void)
{
    return bb_stream_has_subscribers(s_video);
}

httpd_handle_t camera_server_handle;


/* Frames per reported window.
 *
 * 30 was too few: at ~10fps that is a three second sample, short enough to
 * catch Wi-Fi retries and camera jitter rather than average them out, and
 * the scatter was wide enough to read trends into that were not there. A
 * couple of hundred frames is ~20s, which smooths that without hiding a
 * real change. */
#define STATS_WINDOW 200

/* No rate cap.
 *
 * The loop clocks itself: httpd_resp_send_chunk blocks when the transport
 * cannot take more, so the frame rate is whatever the link carries and it
 * follows the link rather than a number chosen on one particular afternoon.
 *
 * That property is what the reference ESP32 camera server gets for free from a
 * 5760-byte socket buffer, and what 518 KB of queue and send buffer in this
 * path destroyed -- the producer could run most of a second ahead of the wire,
 * so it never felt backpressure until the backlog was already stale. With that
 * down to 97 KB the transport self-limits at about 284 KB/s on this link, the
 * producer blocks rather than piling up, and the peer's connectivity checks
 * stop going missing.
 *
 * A fixed cap was tried here and removed. It can only be wrong in one
 * direction or the other: too low wastes a good link, too high crowds a poor
 * one, and it cannot know which it is on. */

#define PART_BOUNDARY "bitbangframe"
static const char STREAM_CONTENT_TYPE[] =
    "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char STREAM_BOUNDARY[] = "\r\n--" PART_BOUNDARY "\r\n";
static const char STREAM_PART[] =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

/* A canvas fed from the video data channel, not an <img> on a multipart
 * stream.
 *
 * multipart/x-mixed-replace does not render in WebKit, so every browser on iOS
 * shows the page and no video -- the bytes arrive and are discarded. Frames now
 * come over their own data channel as whole JPEGs, one per message. Nothing in
 * that path is multipart, so it works everywhere.
 *
 * This page does not draw them. It declares two elements bound to the "cam"
 * presentation and stops; the browser-side shim matches each to a component by
 * codec and renders it. So the page is markup and the device's own sensor
 * controls, and adding audio to it earlier cost one line rather than a
 * decoder. See av-streaming-api.md. */
static const char INDEX_HTML[] =
    "<!doctype html><meta charset=utf-8><title>BitBang Camera</title>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<style>"
    "*{box-sizing:border-box}"
    /* Two rows: settings and video on top, the console along the bottom, the
       width of the whole window. The top is as tall as the video column but
       never less than 20rem, and the console takes the rest, never less than
       a minimum -- so on a short window the page grows past it and the window
       scrolls. Folding the console gives its height back to the top row, the
       way folding settings gives the video its width.

       The floor is for the settings column, which shares the top row's height.
       Sized by the video alone, the camera's resolution decided how many
       settings fit: at QQVGA the column was 206px tall.

       A fixed floor, not a share of the window. It was 60vh, which on a tall
       window held the row well below the video and left the gap empty above
       the console -- 320px at VGA on a 1440px window, 661px at QQVGA. 20rem is
       what the settings column needs and no more, so at VGA and up the row is
       the video's height and the console starts right under it (2026-10-02).

       min-height on body, not height, so it can grow past the window. */
    "html{height:100%}"
    "body{margin:0;min-height:100%;background:#111;color:#ccc;font:13px system-ui;"
    "display:flex;flex-direction:column}"
    /* A grid rather than a wrapping flex row, for what #side does with it
       below: a grid item's percentage height resolves against its row, and a
       flex item's does not. */
    "#top{flex:none;min-height:20rem;display:grid;grid-template-columns:auto 1fr;"
    "align-items:start}"
    /* The console folded is a button, and the top row has the window. */
    "body:has(#con[data-bb-collapsed]) #top{flex:1}"
    "@media(max-width:639px){#top{grid-template-columns:1fr}}"
    /* Custom properties cross a shadow boundary where ordinary rules do not, so
       these five are how the panel is told it is in a dark column. It is the
       whole styling contract: appearance here, structure the panel's own. */
    /* No background of its own. It had one while it was a sidebar full of
       hand-built controls and the lighter panel said where they ended; it is
       one column of a two-column page now, and a seam down the middle of the
       page is the only thing that tint says. */
    "#side{width:300px;padding:10px;color:#ccc;font-size:12px;"
    "--accent:#4a9eff;--dim:#888;--line:#3a3a3a;--bad:#e5484d;--ok:#30a46c}"
    /* Folded, the column is whatever the toggle needs and no more, and #main's
       flex:1 takes back the 300px without anything here knowing what a panel
       folding away looks like. The panel puts data-bb-collapsed on its host and
       that is the whole interface between the two -- one declaration, no
       transition, because the panel animates the column between these two
       widths itself and a transition here would be a second opinion about the
       same motion. */
    "#side[data-bb-collapsed]{width:auto}"
    /* The column scrolls itself, so the video stays put while you work through
       24 controls -- which is most of the reason to have them beside it rather
       than on a page of their own.
       
       Here and not in the panel: the panel has no idea it is next to a video,
       and standalone it should scroll with the window like any page. The column
       is this page's layout and so is the decision that it scrolls.
       
       height:0 and min-height:100% is what bounds it. The height is the row's,
       which the video column and #top's floor decide: height:0 means the 24
       settings add nothing to how tall the row is, and min-height then fills
       it. So the column is as tall as the top row -- the whole window less the
       button, when the console folds -- and its own scrollbar is at its own
       right edge. It was max-height:100vh while this
       page had one row; with the console there, that let the settings make the
       row tall and the scrollbar went to the edge of the window.

       Only when the two sit side by side. Below that width the sidebar is
       above the video, and a bounded column there would hide most of it.
       overscroll-behavior stops a flick past the end of the settings from
       carrying on into the page. */
    "@media(min-width:640px){#side{height:0;min-height:100%;overflow-y:auto;"
    "overscroll-behavior:contain}}"
    "#main{min-width:320px;padding:10px;text-align:center}"
    /* #m is the img the LAN path swaps in for the canvas, and it is now inside
       a shrink-to-fit box, so it needs the same cap or a large frame sets the
       box's width and the video runs off the side. */
    "canvas,#m{max-width:100%;background:#000;border:1px solid #333}"
    /* The video and the line under it, shrink-to-fit around the video, centered
       in whatever #main has. Without this the line is as wide as #main and the
       frame rate ends up against the right edge of the window, an arm's length
       from the picture it describes -- which is where the signal strength went
       when the line stopped being centered text. */
    "#vid{display:inline-block;max-width:100%;text-align:left}"
    /* One line under the video, the two ends pushed apart.

       width:0 with min-width:100% is what keeps it from deciding how wide the
       box is. #vid shrink-wraps its contents, and this line's contents are an
       audio player and two numbers -- around 300px whatever the video is doing.
       At VGA that is narrower than the picture and invisible; drop the sensor to
       QQVGA and the picture is 160px, so the line became the wider of the two,
       #vid grew to fit it, and the frame rate sat at the right edge of a box
       twice the width of the video it was describing. A percentage min-width
       contributes nothing to that calculation and still fills the box once the
       video has settled it.

       Which leaves the narrow case wrapping instead: at QQVGA the numbers drop
       below the player rather than stretching anything. */
    "#under{display:flex;flex-wrap:wrap;align-items:center;"
    "justify-content:space-between;gap:4px 12px;margin-top:.6rem;color:#888;"
    "width:0;min-width:100%}"
    "#a{display:flex;align-items:center;gap:6px;white-space:nowrap}"
    "#s{white-space:nowrap}"
    /* Narrower than the browser's default, which is around 300px and sized for
       a player with a seek bar in the middle of it. There is nothing to seek in
       a live stream, so that middle was empty space between the play button and
       a volume slider that only reached halfway across the element. 200px is
       about what the two controls that do something need.

       Height pinned so the line does not jump when the player appears. */
    "audio{width:200px;height:32px}"
    /* The console, the bottom row. The same five properties the settings column
       gets, for the same reason, and color-scheme because this page is dark
       whatever the viewer's system is -- without it the panel's scrollbar and
       checkbox follow the OS and come out light on a dark page.

       Open, it takes all the height the top row leaves, but never less than
       12rem: past that the page outgrows the window and the window scrolls.
       height:auto replaces the panel's own fixed default. Folded, it is a
       button and wants nothing. The margin matches #side's padding, so folded,
       the Console button sits as far in from the bottom-left corner as the
       Settings button does from the top-left.

       Open, a line along its top and a little room under it, so the toolbar
       does not sit flush against whatever ends above it -- the last setting,
       or the line under the video. Folded there is only a button in a corner,
       and a line across the window above it would be separating nothing.

       A basis of 0, not auto. With auto the console's starting size was its
       content, so it grew a line at a time with the log and never scrolled
       inside itself: Follow scrolled a box with nothing to scroll, the window
       scrolled instead, and folding shrank the page and put the window back at
       the top -- so on reopening, the oldest lines were on screen and what had
       arrived meanwhile was thousands of pixels below them (2026-10-01). From 0
       it is the leftover height and no more, and the log scrolls within it. */
    "#con{flex:1 1 0;height:auto;min-height:12rem;margin:0 10px 10px;"
    "border-top:1px solid #666;padding-top:8px;"
    "color:#ccc;font-size:12px;color-scheme:dark;"
    "--accent:#4a9eff;--dim:#888;--line:#3a3a3a;--bad:#e5484d;--ok:#30a46c}"
    "#con[data-bb-collapsed]{flex:none;min-height:0;border-top:none;padding-top:0}"
    "</style>"
    /* Both elements name the presentation, "cam", and each ends up bound to
       the component whose codec has a renderer for that tag: the canvas takes
       cam/video because (canvas, mjpeg) is registered and (canvas, ulaw) is
       not, and the audio element takes cam/audio for the mirror reason.
       Neither this page nor this firmware knows which codec that was.

       The audio element carries `controls` for a reason beyond taste: a browser
       will not start an AudioContext without a user gesture, and pressing play
       on the element is one. With controls the browser supplies the button and
       the volume; without them this page would have to, which is what it used
       to do. Volume stays the browser's because two people watching one camera
       can legitimately disagree about it, which is also why it is not a
       setting. */
    /* data-bitbang-page names where the settings panel goes, and the module
       loaded at the end of this page fills it in -- one line of markup and one of
       script, with nothing injected. The panel renders into a shadow root, so
       these dark styles cannot reach its structure and its light defaults cannot
       escape into this page; the custom properties below are the seam that is
       meant to cross.

       The controls used to be built here by script. They are a table in
       camera_settings.c now, and these two lines are what put them back on
       screen beside the video.

       Settings alone in the column: audio moved under the video, where it
       belongs anyway -- it is part of watching rather than part of configuring.
       That left a wrapper around a single child, so the panel is the column now
       rather than a thing inside it. Which is also what makes folding work: one
       element, so the panel collapsing and the column narrowing are the same
       event and cannot disagree about whether it happened.

       data-bitbang-collapsible asks for the toggle. It is opt-in because the
       panel cannot tell it is beside something worth uncovering, and this page
       can. */
    "<div id=top>"
    "<div id=side data-bitbang-page=settings data-bitbang-collapsible></div>"
    "<div id=main><div id=vid>"
    "<canvas id=v width=640 height=480 data-bitbang-stream=cam></canvas>"
    "<img id=m style=display:none>"
    /* Under the video: audio on the left, what the link is doing on the right.
       A word rather than a heading -- the player says what it is, and an h2 over
       one control was the sidebar's habit rather than a need. */
    "<div id=under>"
    "<span id=a>Audio <audio data-bitbang-stream=cam controls></audio></span>"
    "<span id=s>waiting for frames</span>"
    "</div></div></div></div>"
    /* The device's log, the full width of the window below everything else.
       One element, like the settings column: console-panel.js fills it,
       fetched by bitbang.js because the element is here, and
       data-bitbang-collapsible asks for the fold, as it does there. */
    "<div id=con data-bitbang-page=console data-bitbang-collapsible></div>"
    "<script>"
    /* Nothing here decodes anything any more.
     *
     * Rendering moved to /__bitbang__/stream-shim.js, which the service worker
     * prepends to this page, and to a renderer per codec that the shim fetches
     * when a channel announces one. What used to live here -- a
     * BroadcastChannel listener, createImageBitmap, a u-law table, an
     * AudioWorklet loader, a Listen button and a volume curve -- was the same
     * code every device sending mjpeg would have to write, in a C string,
     * changeable only by reflashing. It is a property of the codec, not of
     * this camera. See av-streaming-api.md.
     *
     * What is left is the one genuinely device-specific part: the fallback for
     * when this page is opened directly on the LAN. */
    "let s=document.getElementById('s');"
    /* Reached through bitbang the page is inside bootstrap's iframe; reached
       directly on the LAN it is top-level. That is synchronous and needs no
       timeout. __bitbang would be the obvious flag, but bootstrap assigns it
       on iframe load, after this script has already run.
       There is no data channel on the LAN, so no frames arrive and the shim
       binds nothing -- fall back to /stream. Multipart does not render in
       WebKit, which is why the canvas exists at all, but that only matters for
       the remote case, which is the one that has the data channel. */
    /* The placeholder becomes the status line rather than being removed. It
       is already under the video and already styled, and "18.2 fps, -47 dBm"
       is a better use of that space than an empty gap. */
    "let fps=0,rssi=null;"
    "const draw=()=>{if(!s)return;"
    "s.textContent=(fps?fps.toFixed(1)+' fps':'')+"
    "((fps&&rssi!==null)?', ':'')+((rssi!==null)?rssi+' dBm':'');};"
    /* Only the device knows the signal. Frame rate is counted where frames
       are drawn, so it says what is on the screen rather than what was sent;
       the two part company exactly when chunks are being abandoned. */
    "setInterval(()=>fetch('/stats').then(r=>r.json())"
    ".then(j=>{rssi=j.rssi;draw();}).catch(()=>{}),2000);"
    "if(window.self===window.top){"
    "const c=document.getElementById('v'),m=document.getElementById('m');"
    "c.style.display='none';m.style.display='';m.src='/stream';"
    /* No shim on the LAN, so nothing reports a rate -- but the img fires one
       load per frame, which is the same measurement by another route. */
    "let n=0,t0=performance.now();"
    "m.onload=()=>{n++;const d=performance.now()-t0;"
    "if(d>=1000){fps=n*1000/d;n=0;t0=performance.now();draw();}};"
    "}else{"
    /* The renderer says when it has something to show, and how fast; only
       this page knows what to do with either. */
    "addEventListener('bitbang-stream-start',()=>draw());"
    "addEventListener('bitbang-stream-stats',e=>{fps=e.detail.fps;draw();});"
    "}"
    "</script>"
    /* One line, and the only asset path this firmware knows.
     *
       It reads the markup above -- data-bitbang-stream for where a stream
       renders, data-bitbang-page for where the settings and console panels
       go -- and fetches only what is there. Everything behind this name can be
       renamed or split without touching a device that was flashed years
       earlier, which is why it is a name and not the file that does the work.

       xhr-shim and ws-shim are still prepended by the service worker, because
       those replace window.fetch and window.WebSocket and have to be in place
       before this page's own script runs. Nothing here does. */
    "<script src=/__bitbang__/bitbang.js></script>";

/* What only the device knows, for the page's status line.
 *
 * Kept when the sensor controls became settings, rather than becoming a `live`
 * settings row itself. It could be one -- it is device-global, readonly and it
 * moves on its own, which is exactly what `live` is for. But the line under the
 * video wants it every couple of seconds and would then be reading the settings
 * endpoint to draw two words, which is more coupling than one handler of thirty
 * lines is worth.
 *
 * rssi only. Frame rate is measured in the browser, where it reflects what is
 * actually being drawn rather than what was sent -- the two differ exactly
 * when chunks are being abandoned, which is when the number is worth having.
 *
 * esp_wifi_sta_get_rssi rather than esp_wifi_sta_get_ap_info: the value is
 * whatever the last beacon carried, already in memory, so nothing on this
 * path waits on the radio. The heavier call fills a 40 byte record with
 * country and phy information that does not change while associated, and
 * video_task already makes it once per stats window for the log line. */
static esp_err_t stats_handler(httpd_req_t *req)
{
    int rssi = 0;
    esp_err_t err = esp_wifi_sta_get_rssi(&rssi);

    char json[64];
    int n = snprintf(json, sizeof(json), "{\"rssi\":%d}",
                     err == ESP_OK ? rssi : 0);
    if (n < 0 || n >= (int) sizeof(json)) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, json, n);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t capture_handler(httpd_req_t *req)
{
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        ESP_LOGE(TAG, "capture failed");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
    esp_err_t res = httpd_resp_send(req, (const char *) fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return res;
}

/* Loops until a send fails, which is how it learns the client went away.
 * Occupies its worker for as long as someone is watching -- the same
 * arrangement esp_http_server has over Wi-Fi. */
/* -- The hand-off between capture and network --
 *
 * Two threads, because the driver's frame queue cannot serve both jobs at
 * once. It is the buffer pool that keeps DMA flowing and it is the hand-off to
 * the sender, and those want opposite depths: esp_camera_fb_get is FIFO, so a
 * deep queue hands over a frame that is (depth - 1) frame periods old, while a
 * shallow one leaves the driver with nothing to DMA into while the network
 * holds a buffer.
 *
 * Splitting them settles it. The camera thread drains the driver queue as fast
 * as frames appear, so the queue stays near-empty and its depth stops
 * determining staleness. It publishes into a one-deep slot where a newer frame
 * displaces an older one, so the sender always gets the freshest frame. And it
 * returns buffers without waiting for the network, so the driver keeps
 * circulating.
 *
 * Frames captured while the network is busy are discarded here rather than
 * queued, which is the whole point: a frame that could not be sent when it was
 * current is worth less than the one behind it. */
static SemaphoreHandle_t s_slot_lock;
static camera_fb_t *s_slot;              /* newest frame not yet taken */
/* Who gets woken when a frame is published.
 *
 * One slot, because the hand-off holds one frame and two consumers would
 * steal from each other. The LAN /stream handler borrows it for as long as a
 * viewer is connected, which is why the WebRTC stream stops while a browser
 * is watching over the LAN -- intended, and the reason it is one slot.
 *
 * s_webrtc_task is who it goes back to. It used to be cleared to NULL when
 * the LAN viewer left, so nothing was ever notified again: video_task fell
 * through to its own 1000 ms timeout and the remote stream sat at exactly
 * 1 fps until the device was rebooted. Borrowing has to be symmetrical. */
static TaskHandle_t s_video_task;
static TaskHandle_t s_webrtc_task;
static volatile int s_viewers;
static SemaphoreHandle_t s_wake_camera;

/* Take the pending frame, if there is one. Caller owns it and must return it. */
static camera_fb_t *slot_take(void)
{
    camera_fb_t *fb = NULL;
    xSemaphoreTake(s_slot_lock, portMAX_DELAY);
    fb = s_slot;
    s_slot = NULL;
    xSemaphoreGive(s_slot_lock);
    return fb;
}

/* Stand down while a firmware image is being written.
 *
 * Two reasons, and the second is the one that matters. Programming flash stops
 * every task running from it, long enough that the sensor DMA overruns and the
 * driver hands back truncated JPEGs -- which it reports, once per frame, into
 * the log. And the image shares one SCTP association with the video, where the
 * two starve each other badly: an upload measured 33 KB/s on a link that had
 * been carrying 258 KB/s of video moments before, while the video itself
 * started failing sends outright.
 *
 * Giving the transport up for the duration costs a frozen picture for under a
 * minute, on a device that is about to reboot anyway.
 *
 * Checked before esp_camera_fb_get rather than after, so no buffer is taken
 * and nothing is displaced. The driver captures regardless -- grab_mode is
 * CAMERA_GRAB_LATEST, so it keeps recycling its own buffers whether anyone
 * collects them or not -- which is why the truncated frames have to be
 * silenced rather than prevented.
 *
 * Returns true while standing down. */
static bool paused_for_update(void)
{
    static bool was_updating;
    bool updating = bitbang_ota_active();

    if (updating != was_updating) {
        was_updating = updating;
        /* Pinned rather than set directly, so a log level chosen on the config
         * page mid-update cannot undo it, and lifted with -1 afterwards so the
         * tag follows the global level again instead of staying capped. */
        bitbang_settings_log_pin("cam_hal", updating ? ESP_LOG_NONE : -1);
        ESP_LOGW(TAG, "%s", updating ? "firmware update: pausing video"
                                     : "firmware update ended: resuming video");
    }
    return updating;
}

/* 6 KB, up from 4. The loop itself is small, but every log line from this task
 * -- its own stats, and whatever the driver logs from inside fb_get -- is
 * formatted twice on this stack: once into the console's capture buffer and
 * once for the serial port. 4 KB held until the driver started logging every
 * frame; the stats line below reports the margin now rather than leaving it to
 * be found the same way again. */
#define CAMERA_TASK_STACK 6144

static void camera_task(void *arg)
{
    (void) arg;
    for (;;) {
        if (paused_for_update()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        int64_t t_get = esp_timer_get_time();
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            ESP_LOGW(TAG, "camera: fb_get returned nothing");
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (!viewers_present()) {
            /* Nobody to send to. Return it and wait rather than filling the
             * slot with frames that will only grow stale. */
            esp_camera_fb_return(fb);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        camera_fb_t *displaced = NULL;
        xSemaphoreTake(s_slot_lock, portMAX_DELAY);
        displaced = s_slot;
        s_slot = fb;
        xSemaphoreGive(s_slot_lock);

        {
            /* How long fb_get waited, and how often a publish displaced
             * nothing -- which is the case that returns no buffer to the
             * driver and is the one that can starve it. */
            static uint32_t n, dropped;
            static int64_t sum_wait, worst_wait, win;
            int64_t now = esp_timer_get_time();
            sum_wait += now - t_get;
            if (now - t_get > worst_wait) worst_wait = now - t_get;
            n++;
            if (displaced != NULL) dropped++;
            if (win == 0) win = now;
            else if (now - win > 5000000) {
                /* The stack's low-water mark rides along: this task logs
                   through the console's capture hook, and the driver logs on
                   it from inside fb_get, so its margin is worth seeing. */
                ESP_LOGW(TAG, "camera: %u captured, %u displaced, fb_get wait avg %.0f ms worst %.0f ms, "
                         "stack %u of %u free",
                         (unsigned) n, (unsigned) dropped,
                         sum_wait / 1000.0 / n, worst_wait / 1000.0,
                         (unsigned) uxTaskGetStackHighWaterMark(NULL), (unsigned) CAMERA_TASK_STACK);
                n = dropped = 0; sum_wait = worst_wait = 0; win = now;
            }
        }

        /* Straight back to the driver, so it never waits on us. */
        if (displaced != NULL) {
            esp_camera_fb_return(displaced);
        }
        if (s_video_task != NULL) {
            xTaskNotifyGive(s_video_task);
        }
    }
}

/* The other half of the pair: take the newest frame and send it.
 *
 * Blocks in the send when the transport cannot take more, which is what paces
 * the whole pipeline -- no frame rate is chosen anywhere. While it is blocked
 * the camera thread keeps capturing and displacing, so the frame it picks up
 * next is the freshest one rather than the one that was current when the send
 * began. */
static void video_task(void *arg)
{
    (void) arg;
    int64_t win_t0 = esp_timer_get_time();
    uint32_t frames = 0, win_frames = 0;

    for (;;) {
        camera_fb_t *fb = slot_take();
        if (fb == NULL) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        bool watching = bb_stream_has_subscribers(s_video);

        /* Nobody was watching until now, so start the window here. The
           elapsed time is wall clock and the frame count is deliveries, so a
           stretch with no subscriber is otherwise averaged in as if it were
           slow -- the first report after a boot read 4.2 fps over 48 s when
           30 of those seconds had no viewer at all. */
        if (watching && win_frames == 0) {
            win_t0 = esp_timer_get_time();
        }

        if (watching) {
            /* The driver stamps this when the frame's first DMA buffer lands,
             * so it is capture time rather than send time, and it is monotonic
             * since boot -- the timebase audio shares. */
            uint32_t pts_ms = (uint32_t) ((uint64_t) fb->timestamp.tv_sec * 1000u +
                                          (uint64_t) fb->timestamp.tv_usec / 1000u);

            /* Every MJPEG frame is independently decodable. H.264 will set
             * this only on an IDR.
             *
             * The chunking, the header, the staging buffer, the fan-out and
             * what to do when one viewer fails while the others have not are
             * all bitbang_stream's now. Ninety lines of it lived here, and
             * audio had its own smaller copy of the same thing. */
            if (bb_stream_send(s_video, fb->buf, fb->len, pts_ms,
                               BB_STREAM_FLAG_KEYFRAME) > 0) {
                frames++;
                win_frames++;
            }
        }
        esp_camera_fb_return(fb);

        if (win_frames >= STATS_WINDOW) {
            int64_t now = esp_timer_get_time();
            double secs = (now - win_t0) / 1e6;
            /* Radio conditions on the same line as the frame rate, because
               the two have to be compared and they were never printed
               together. This camera goes through long stretches of low frame
               rate and then recovers, and with the encoder ruled out -- frame
               size stays flat across both -- the remaining candidates are the
               transport and the link. This is the link half. */
            wifi_ap_record_t ap = { 0 };   /* primary is read below either way */
            int rssi = 0;
            uint8_t phy = 0;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                rssi = ap.rssi;
                phy = ap.phy_11n ? 'n' : (ap.phy_11g ? 'g' : 'b');
            }
            /* Bytes and chunks come from the stream now; the frame rate and
               the radio stay here, because they are the camera's. */
            bb_stream_stats_t tx;
            bb_stream_take_stats(s_video, &tx);
            ESP_LOGI(TAG, "%u frames | %.1f fps over %.0fs, %.0f KB/s, %.1f KB/frame, "
                          "%u chunks sent, %u abandoned | rssi %d, phy %c, ch %u",
                     (unsigned) frames, win_frames / secs, secs,
                     tx.bytes_sent / 1024.0 / secs, tx.bytes_sent / 1024.0 / win_frames,
                     (unsigned) tx.chunks_sent, (unsigned) tx.chunks_dropped,
                     rssi, phy ? phy : '?', (unsigned) ap.primary);
            win_t0 = now;
            win_frames = 0;
        }
    }
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    char part[64];
    esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
    if (res != ESP_OK) {
        return res;
    }
    httpd_resp_set_hdr(req, "X-Framerate", "60");

    /* Rate over the last window, not since the stream began.
     *
     * A cumulative average decays asymptotically toward the steady rate and
     * never arrives, so an early fast burst -- the pipeline filling before
     * the link becomes the constraint -- makes the camera look like it is
     * slowing down for minutes. Every fps figure measured that way reads
     * high, by an amount that depends on how long the stream has run. */
    int64_t t0 = esp_timer_get_time();
    int64_t win_t0 = t0, win_bytes = 0, last_frame_us = t0;
    int64_t gap_min = INT64_MAX, gap_max = 0;
    uint32_t frames = 0, win_frames = 0;

    /* One viewer. The hand-off slot holds a single frame, so a second stream
     * would steal frames from the first rather than get its own; the fix if
     * that is ever wanted is a slot per viewer, not a deeper slot. */
    if (s_viewers > 0) {
        ESP_LOGW(TAG, "a stream is already running; refusing a second");
        return ESP_FAIL;
    }

    /* Discard anything left in the slot. The camera thread can publish one
     * more frame after the previous viewer left -- it may already have been
     * inside esp_camera_fb_get when the count dropped -- and that frame is now
     * as old as the gap between viewers. */
    {
        camera_fb_t *stale = slot_take();
        if (stale != NULL) {
            esp_camera_fb_return(stale);
        }
    }

    s_video_task = xTaskGetCurrentTaskHandle();
    s_viewers++;
    xSemaphoreGive(s_wake_camera);

    while (true) {
        /* Whatever the camera thread has most recently published. Waiting here
         * costs nothing: the network is the bottleneck, so by the time a send
         * finishes there is normally already a newer frame waiting. */
        camera_fb_t *fb = slot_take();
        while (fb == NULL) {
            /* Waiting is normal -- the camera has a frame period of its own,
             * and after a long send there may briefly be nothing new. Only
             * complain if it goes quiet for long enough to mean something is
             * wrong; ending the stream over it just turns a hiccup into a
             * disconnection. */
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) == 0) {
                ESP_LOGW(TAG, "no frame for a second, still waiting");
            }
            fb = slot_take();
        }
        size_t fb_len_for_stats = fb->len;
        int hlen = snprintf(part, sizeof(part), STREAM_PART, (unsigned) fb->len);

        if ((res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY))) == ESP_OK &&
            (res = httpd_resp_send_chunk(req, part, hlen)) == ESP_OK) {
            res = httpd_resp_send_chunk(req, (const char *) fb->buf, fb->len);
        }
        win_bytes += fb_len_for_stats;
        esp_camera_fb_return(fb);
        if (res != ESP_OK) {
            break;
        }

        frames++;
        win_frames++;
        {
            int64_t now = esp_timer_get_time();
            int64_t gap = now - last_frame_us;
            last_frame_us = now;
            if (gap < gap_min) gap_min = gap;
            if (gap > gap_max) gap_max = gap;
        }
        if (win_frames >= STATS_WINDOW) {
            int64_t now = esp_timer_get_time();
            double secs = (now - win_t0) / 1e6;
            ESP_LOGI(TAG,
                     "%u frames | %.1f fps over %.0fs, %.0f KB/s, %.1f KB/frame"
                     " | frame gap %.0f-%.0f ms",
                     (unsigned) frames, win_frames / secs, secs,
                     win_bytes / 1024.0 / secs,
                     win_bytes / 1024.0 / win_frames,
                     gap_min / 1000.0, gap_max / 1000.0);
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
            gap_min = INT64_MAX;
            gap_max = 0;
        }
    }
    s_viewers--;
    /* Back to the WebRTC sender, not to nobody. */
    s_video_task = s_webrtc_task;
    {
        /* Do not leave a frame held after the viewer is gone. */
        camera_fb_t *stale = slot_take();
        if (stale != NULL) {
            esp_camera_fb_return(stale);
        }
    }
    ESP_LOGI(TAG, "stream ended after %u frames", (unsigned) frames);
    return res;
}

/* Nagle off on each accepted connection.
 *
 * The stream handler writes three chunks per frame -- boundary, part
 * header, then the JPEG -- and two small writes followed by a large one is
 * exactly what Nagle holds: the second waits for an ACK the peer is sitting
 * on for up to its delayed-ACK timer. Over Wi-Fi that cost this example
 * more than half its frame rate. esp_http_server only sets TCP_NODELAY on
 * its error path, so a handler that wants it has to ask. */
static esp_err_t sock_nodelay(httpd_handle_t hd, int sockfd)
{
    int one = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0) {
        /* Fails on a non-socket descriptor, which is what direct injection
         * hands us. Nothing to turn off there. */
        ESP_LOGD(TAG, "TCP_NODELAY not applicable: %d", errno);
    }
    return ESP_OK;
}

static esp_err_t camera_init(void)
{
    camera_config_t cfg = {
        .pin_pwdn = PWDN_GPIO_NUM, .pin_reset = RESET_GPIO_NUM, .pin_xclk = XCLK_GPIO_NUM,
        .pin_sccb_sda = SIOD_GPIO_NUM, .pin_sccb_scl = SIOC_GPIO_NUM,
        .pin_d7 = Y9_GPIO_NUM, .pin_d6 = Y8_GPIO_NUM, .pin_d5 = Y7_GPIO_NUM, .pin_d4 = Y6_GPIO_NUM,
        .pin_d3 = Y5_GPIO_NUM, .pin_d2 = Y4_GPIO_NUM, .pin_d1 = Y3_GPIO_NUM, .pin_d0 = Y2_GPIO_NUM,
        .pin_vsync = VSYNC_GPIO_NUM, .pin_href = HREF_GPIO_NUM, .pin_pclk = PCLK_GPIO_NUM,

        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,

        /* JPEG straight from the sensor: the alternative is converting every
         * frame on the CPU, which this does not have the time for. */
        .pixel_format = PIXFORMAT_JPEG,
        /* The largest size the settings offer, not the size it runs at. The
         * driver sizes every frame buffer here, once, at width x height / 5
         * (cam_hal.c), and set_framesize later moves the sensor but not the
         * buffers. Started at VGA, the buffers were 61 KB and the menu offered
         * five sizes above it: at XGA every frame overflowed (FB-OVF, NO-EOI),
         * the driver logged each one on the camera task, and that task's stack
         * overflowed -- on every boot, since the size is a saved setting.
         *
         * Settings registration then sets the size actually wanted: the saved
         * one, or its declared default, VGA. */
        .frame_size = FRAMESIZE_UXGA,
        .jpeg_quality = 12,
        /* Four. Three things hold a buffer at any moment -- one in the
         * hand-off slot, one being sent, one being filled -- which leaves the
         * driver with exactly one and no room to start the next capture while
         * the current one is still queued. Three works only if nothing ever
         * overlaps; four gives the driver a spare so capture keeps running
         * while the network holds a frame. 384 KB each in PSRAM, sized for
         * UXGA above: 1.5 MB of the 8 MB. */
        .fb_count = 4,
        .fb_location = CAMERA_FB_IN_PSRAM,
        /* Shortest queue the driver will give us for this fb_count. It
         * matters less than it would without the camera thread, which drains
         * the queue as fast as frames arrive -- but a shorter queue is still
         * strictly fresher, and nothing here wants the older end of it.
         *
         * Note this is not a different policy: the driver purges the oldest
         * frame when the queue is full in either mode (cam_hal.c). LATEST just
         * makes the queue one shorter. */
        .grab_mode = CAMERA_GRAB_LATEST,
    };

    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init: %s", esp_err_to_name(err));
        return err;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        ESP_LOGI(TAG, "sensor pid 0x%02x", s->id.PID);
        /* The S3-EYE's module is mounted upside down relative to the
         * sensor's default orientation. */
        s->set_vflip(s, 1);
        s->set_hmirror(s, 1);
    }
    return ESP_OK;
}

/* Declared before app_webrtc_init, not after.
 *
 * The pre-offer window is the only place a channel still reaches the SDP, and
 * a browser can connect at any point once signaling is up -- so declaring this
 * from camera_server_start, which runs later, would work until the day the
 * timing went the other way.
 *
 * SWSP keeps ordered and reliable because a lost frame there truncates an HTTP
 * response. Video is unordered so a retransmit of a stale frame cannot hold up
 * a fresh one behind it. No lifetime: measured, it abandons nothing, and
 * backpressure is what bounds staleness here. */
esp_err_t camera_server_register_streams(void)
{
    bitbang_swsp_set_control_handler(on_control, NULL);

    app_webrtc_declare_data_channel(BITBANG_SWSP_CHANNEL, NULL);

    bb_stream_desc_t video = BB_STREAM_DESC_DEFAULT();
    video.presentation = "cam";
    video.component    = "video";
    video.codec        = "mjpeg";   /* no rate: frames carry their own tables */
    if (bb_stream_register(&video, &s_video) != ESP_OK) {
        return ESP_FAIL;
    }

    /* Every other component of this presentation says what it carries, and
     * then they are all declared together. This file used to call the audio
     * one's declare by name, which is how it ended up knowing about it. */
    esp_err_t err = audio_stream_register_stream();
    if (err != ESP_OK) {
        return err;
    }

    /* Registration only. bitbang_start declares them, which is what closes
     * the pre-offer window -- declaring here as well cost the audio channel
     * its slot in the SDK's table. */
    return ESP_OK;
}

esp_err_t camera_server_start(void)
{
    esp_err_t err = camera_init();
    if (err != ESP_OK) {
        return err;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.ctrl_port = 32768;
    config.max_uri_handlers = 8;
    config.lru_purge_enable = true;
    config.open_fn = sock_nodelay;

    httpd_handle_t server = NULL;
    s_slot_lock = xSemaphoreCreateMutex();
    s_wake_camera = xSemaphoreCreateBinary();
    if (s_slot_lock == NULL || s_wake_camera == NULL) {
        ESP_LOGE(TAG, "could not create the frame hand-off");
        return ESP_ERR_NO_MEM;
    }
    /* Above the httpd task that sends, so a finished capture is published
     * before the sender goes looking for it, and below the driver's own
     * cam_task. */
    xTaskCreate(camera_task, "camera", CAMERA_TASK_STACK, NULL, 6, NULL);

    /* PSRAM stack.
     *
     * This task descends into SCTP and DTLS, so it needs real room -- the
     * equivalent path in bitbang_verify measured 6.2 KB used. Taking that from
     * internal RAM broke the offer: KVS creates pthreads with 32 to 48 KB
     * stacks, internal heap was already down to about 97 KB and fragmented,
     * and a few more kilobytes was enough that one of them could no longer
     * find a contiguous block. The symptom was "pthread: Failed to create
     * task!" straight after both channels were created, and no session at all.
     *
     * CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY is already on. The constraint
     * that comes with it is that such a task must not run while the flash
     * cache is disabled; this one only captures and sends, and nothing here
     * writes flash after startup.
     *
     * Below the camera thread, so a finished capture is published before the
     * sender goes looking for it. */
    /* Roomy because the 4 KB chunk staging buffer is a local in video_task,
     * and this stack is in PSRAM where the space is not contended. */
    #define VIDEO_TASK_STACK (24 * 1024)
    static StaticTask_t video_tcb;
    StackType_t *video_stack = heap_caps_malloc(VIDEO_TASK_STACK,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (video_stack == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the video task stack");
        return ESP_ERR_NO_MEM;
    }
    s_webrtc_task = xTaskCreateStatic(video_task, "video", VIDEO_TASK_STACK, NULL, 5,
                                      video_stack, &video_tcb);
    s_video_task = s_webrtc_task;

    /* The largest contiguous internal block, not just the total. KVS creates
     * pthreads with 32 to 48 KB stacks, so what matters is whether one of
     * those still fits -- a comfortable-looking total can be too fragmented
     * and the failure appears somewhere unrelated. */
    ESP_LOGI(TAG, "internal heap: %u free, largest block %u",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    bitbang_set_channel_open_handler(on_channel_open);
    bitbang_set_peer_gone_handler(on_peer_gone);

    err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    /* /capture and /stream keep the ESP32-CAM names because that is what other
     * software already has in its config -- Home Assistant's generic and mjpeg
     * cameras, Frigate, a curl in a cron job. The page here uses neither: it
     * draws the data channel onto a canvas, which is the only path that works
     * on iOS. They are the machine-readable interface, not the human one. */
    httpd_uri_t index_uri   = { .uri = "/",        .method = HTTP_GET, .handler = index_handler };
    httpd_uri_t capture_uri = { .uri = "/capture", .method = HTTP_GET, .handler = capture_handler };
    httpd_uri_t stream_uri  = { .uri = "/stream",  .method = HTTP_GET, .handler = stream_handler };
    httpd_uri_t stats_uri   = { .uri = "/stats",   .method = HTTP_GET, .handler = stats_handler };
    httpd_register_uri_handler(server, &index_uri);
    httpd_register_uri_handler(server, &capture_uri);
    httpd_register_uri_handler(server, &stream_uri);
    httpd_register_uri_handler(server, &stats_uri);

    camera_server_handle = server;
    /* Every interface, not loopback. The message said 127.0.0.1 from a time
     * when the tunnel reached httpd by connecting to it over lwIP. That path
     * is gone -- bitbang_httpd injects a session directly, with an eventfd
     * and send/recv overrides -- and the port was always open to the LAN
     * besides. Reading it as loopback-only makes LAN access look accidental
     * when it is the same server answering both ways. */
    ESP_LOGI(TAG, "camera server on port %d (LAN, and the tunnel by injection)",
             config.server_port);
    return ESP_OK;
}
