# Waveforms (bitbang_io)

The board's pins from anywhere, and a logic scope to watch them.

The original intent was to provide a program that lets you read and write
GPIO signals remotely: set each free pin to an input or an output, see its
level, switch it, drive PWM on it, from a phone or a laptop, through
BitBang. Then waveform visualization was added, and it grew into something
more like an oscilloscope -- still useful for controlling signals remotely,
but also good for bringing up a new board or debugging one: watch many
pins at once, trigger on an edge, from 5 h/div down to 20 us/div, with
timing set by the chip's crystal (for up to 8 channels) rather than by
whatever else the chip is doing.

It runs on the ESP32 and the ESP32-S3, any board with PSRAM, one image per
chip.

## Getting started

**Install.** Either from the web installer (bitba.ng/setup), which picks
the image for your board and fills in its wired pins, or build it:

    idf.py build flash monitor

builds for the ESP32-S3. For the original ESP32:

    idf.py -B build-esp32 -D SDKCONFIG=$PWD/sdkconfig.board-esp32 -D IDF_TARGET=esp32 build flash monitor

For Wi-Fi, put your network in `sdkconfig.defaults.local` (copy
`sdkconfig.defaults.local.example`; it is kept out of git), or leave it out
and connect to the access point the device opens. The console prints the
device's URL (and a QR code); open it anywhere.

**Use it.**

1. The page lists every pin. Pick a mode for one -- input, input with a
   pull-up or pull-down, output, PWM -- and it is set at once. An output's
   button switches it; PWM has a duty slider and a frequency.
2. Above the pins is the scope. Pick a pin in its empty lane and it
   becomes a channel; another empty lane appears for the next.
3. Choose the time per division, and a trigger: auto, normal or single, on
   a channel's rising, falling or either edge. The delay slider places the
   trigger across the screen.
4. The gear by the title opens the settings: the I/O tab has the board's
   wired pins, the scope's clock pin, and whether pins come back after a
   restart; the Device tab has Restart.

A quick check: set a pin to PWM at 1 kHz and put it on the scope.

## How it works

### (a) Capturing signals fast, with good timing

There are two ways of sampling, and the device picks one by the timebase.

**A timer, at the slow timebases** (a column every 20 us or longer, every
pin). A hardware timer interrupt on core 1 reads the GPIO block's registers
each tick -- every pin's level, and which pins moved since the last tick --
into a ring of 2048 ticks: 16 bytes a tick for all the pins at once, so the
cost doesn't grow with the number of pins. "Moved" comes from the GPIO
block's edge latch, which catches a pulse far shorter than a tick (tens of
nanoseconds), so a narrow glitch still shows on an hour-long column. Every
offered pin has history, so a channel added shows its recent past at once.

The limit of a timer is that its interrupt can be held off -- by Wi-Fi,
by a critical section -- and a late tick puts an edge a column or more out
of place: jitter on screen at fast timebases.

**Hardware sampling, at the fast timebases** (a column every 1 ms or less,
down to 1 us). The scope's channels, up to 8 (with more, the timer samples
them all), go to a parallel capture peripheral -- I2S0 in camera mode on
the ESP32, LCD_CAM on the S3, each of which could take 16 --
clocked by an MCPWM output at the sample period, and DMA writes the samples
straight into the history's ring: one byte a sample on the S3, two on the
ESP32. Nothing runs per sample. An interrupt at the end of each buffer only
moves a counter, so the CPU cost is near zero, and a core held off moves no
sample: the timing is the crystal's. Measured with a 1 kHz PWM sampled at
20 us under load, every edge was 50 samples from the last; the timer, under
the same load, lost 66 ticks in 100,000.

The clock has to leave the chip on a pin and come back in (the capture
peripherals take their clock only from a pin), so one GPIO is given to it:
the `scope_clock` setting, GPIO 0 (the BOOT pin) by default, driven weakly.
With no clock pin the timer samples everything, from 0.5 ms/div.

**The trigger, in normal and single, runs in the device.** A task on core 1
checks every sample of the trigger channel as each buffer fills (every 5
ms on the timer), and on the first edge keeps the window around it -- the
delay's worth before, the rest after -- as a capture. Every sample is looked
at, so a short burst (a serial line's) is never missed between the page's
requests. Arming starts from the newest sample the page had, so the
network's delay in arming misses nothing the ring still holds.

### (b) The device and the browser

The page is served by the device and reaches it through BitBang: the same
requests either way, over a WebRTC data channel from bitba.ng, or straight
over the LAN. All of it is plain HTTP on the device:

- **`GET /io`, once a second:** every pin's mode and level, and the scope's
  settings.
- **`POST /io/history`, one request open at a time:** the page says, for
  each channel, the number of the last column it has; the device holds the
  request until there is a newer one (or a quarter second) and answers
  with only the new columns, run-length coded as text -- a quiet channel
  costs a few bytes. Columns are numbered from boot, and each answer says
  when the newest was taken on the device's clock, so channels line up in
  time however the network jitters. A page that fell behind (at a fast
  timebase it always does) gets the newest two screens in one piece.
  Paced: at most 20 answers a second.
- **`POST /io/trigger`:** arms the device's trigger. Its capture comes back
  in the next history answer, so no second request is held open.
- **Settings:** the scope's channels, timebase and trigger are device
  settings (`POST /io/scope`), so every browser shows the same scope and it
  survives a restart. The pins' modes are saved the same way.

### (c) The browser

The page draws, decides and keeps up; the device samples and keeps.

- **One column a pixel.** The page asks for the sample period that gives
  one column per pixel at its width (the timebase's span over the width),
  and draws each channel as a line at its level, filled when high, with a
  stroke where it moved. Changing the timebase zooms what is already there
  (old columns are re-binned to the new period) instead of starting again.
- **Auto triggers in the page,** from the columns it has: it scrolls, and
  locks to a trigger when one comes. **Normal and single** show the
  device's captures: single stops on one, normal arms again.
- **Several browsers in step.** Each follows the device's scope settings
  from the once-a-second poll, so a change in one shows in the others.
- **The settings** are BitBang's own panel, in a drawer behind the gear:
  over the page, not beside it, so the scope keeps its width.
- **A hidden tab stops asking,** and catches up when shown again.

## Reference

### Which pins

- **Every mode:** the free pins. The strapping pins (marked with a warning)
  too: a reset puts every pin back before the chip reads them, and nothing
  is driven until you set it.
- **Inputs only, no pulls:** the ESP32's GPIO 34 to 39, and the board's
  wired pins (the `reserved` setting, marked *wired*), which can be watched
  but never driven.
- **Watch only:** the serial console's pins (the ESP32's GPIO 1 and 3):
  always an input, its traffic on the scope, never set -- a mode would cut
  the console off.
- **Shown, not offered:** the S3's USB pins and the scope's clock pin.
- **Shown as a range:** what ESP-IDF took for flash and PSRAM (the ESP32's
  6-11 and 16-17, the S3's 26-37).

PWM is the LED controller: up to 8 pins, at up to 4 frequencies, 10 Hz to
40 kHz. The board's LED is an ordinary pin; this program leaves out
BitBang's LED switch (`cfg.led = false`), so the page is its only owner.

### Settings (the gear, I/O tab)

- `reserved`: the board's wired pins, like `2,4,12-15`; inputs only. The
  web installer sets it. Requires a restart.
- `scope_clock`: the pin for hardware sampling's clock, GPIO 0 by default;
  -1 for none (the timer at every timebase). Requires a restart.
- `restore`: put the pins back at startup as they were last set. On.

Both board settings survive Restore defaults. Kept but not shown: `p0` to
`p48`, each pin as last set, and `channels`, `tdiv`, `trig_mode`,
`trig_src`, `trig_edge`, `trig_pos`, the scope.

### From a script

The page's own requests, through the device's URL:

    GET  /io                       every pin: {"chip":..., "pins":[...]}
    POST /io?gpio=4&mode=output    off, input, input_pullup, input_pulldown, output, pwm
    POST /io?gpio=4&level=1        switch an output
    POST /io?gpio=4&freq=500&duty=25   PWM, or change it (either alone keeps the other)
    POST /io?period=10000          the sample period, us
    POST /io/history?w=600&c=3     body "4:1234,5:88,7": those pins' columns since
                                   those numbers (7 alone: all it has); c=: a
                                   trigger capture newer than number 3
    POST /io/trigger?gpio=4&edge=falling&pre=90&cols=896&from=1234
                                   arm the device's trigger (no gpio=: disarm)
    POST /io/reset                 every pin back to off

The detail is in `main/io_history.h` (sampling, history, the trigger),
`main/io_capture.h` (hardware sampling) and `main/io_pins.h` (pins).

### Not yet

Analog input; the board's own pin labels (the XIAO's D0 to D10); a
WebSocket instead of held requests.
