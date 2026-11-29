# bitbang_io

The board's pins from anywhere: set each free pin to an input or an output,
watch inputs change, switch outputs. A breadboard you can poke from your
phone.

## Build and flash

    idf.py build flash monitor

That builds for the ESP32-S3. For the original ESP32:

    idf.py -B build-esp32 -D SDKCONFIG=$PWD/sdkconfig.board-esp32 \
           -D IDF_TARGET=esp32 build flash monitor

(`sdkconfig.board-*` is kept out of git: it holds your Wi-Fi password.)

One image per chip, for any board with that chip and PSRAM, as for hello
(`sdkconfig.generic` at the repo root). Wi-Fi as in hello: put it in
`sdkconfig.defaults.local`, or leave it out and use the access point the
device opens.

## The page

One row per pin, in GPIO order: a mode (off, input, input with a pull-up or
pull-down, output, PWM) and its value. An output is a button; an input shows
its level; PWM is a duty slider and a frequency.
Off is not driven, with no pull, and is still read.

Above the pins is a logic scope. It starts with one empty lane: pick a pin
and it becomes a channel, and another empty lane appears under it for the
next. Each channel is a line at its level, filled when high, and a
full-height stroke where it moved, newest at the right. The timebase is
time per division, 10 divisions across whatever the width, from 0.5 ms/div
to 5 h/div, or from 100 us/div with a `scope_clock` pin (the fastest the
device can sample at this width is the shortest offered). Changing it zooms what is already drawn rather than
starting again. The device remembers the channels, the timebase and the
trigger (the `scope` setting, below).

How the history works (`main/io_history.h` has the detail):

- **One column per pixel.** The page tells the device the sample period:
  the timebase's span divided by the scope's width in pixels. The device
  keeps the last 2048 ticks of every offered pin, whether it is on the scope
  or not, so a channel added shows its recent past at once.
- **Sampled on a timer, not on edges.** Each tick stores the GPIO block's
  registers as they are -- every pin's level and which pins moved, 16
  bytes for all of them -- and each channel's columns are pulled out of
  those only when the page asks. The tick's cost doesn't grow with the
  number of pins, or with what they are doing: a 40 kHz input costs no more
  than an idle one.
- **Pulses shorter than a column still show.** The GPIO block latches an
  edge in hardware between samples, so a column records whether the pin
  moved as well as its level; a pulse of tens of nanoseconds on a row of an
  hour shows as a stroke. Not on the ESP32's GPIO 36 and 39, which the chip
  itself glitches whenever Wi-Fi is on: those show only changes of level.
- **One request open at a time.** The page asks for the columns since the
  last ones it has, and the device holds the request until there is a new
  column (or a quarter of a second), so the scope moves as fast as columns
  come and nothing queues. Each answer carries only the channels' new
  columns, as a line of text each, run-length coded: a quiet channel costs
  a few bytes.
- **On the device's clock.** Each answer says when the device's last tick
  was, and each channel's line how many ticks ago its newest column was, so
  channels line up in time however the network jitters.
- **Sampled by hardware at the fast timebases**, given a pin for its clock
  (`scope_clock`, below; `main/io_capture.h` has the detail). A timer
  interrupt can be held off -- by Wi-Fi, by a critical section -- and a late
  tick draws an edge a column or more out of place, which shows as jitter
  at 0.5 ms/div. So when a column is 1 ms or less and the scope has at most
  8 channels, a parallel capture peripheral samples them instead (I2S0 in
  camera mode on the ESP32, LCD_CAM on the S3), clocked by an MCPWM output
  on that pin and read back from its pad, with DMA into RAM: every sample at
  the crystal's pace. Measured with a 1 kHz PWM at 20 us, under load: every
  edge 50 samples from the last, against a timer that lost 66 ticks in
  100,000. While it runs only the channels have history, and a pulse
  shorter than a column isn't latched.

## Triggering

As on a scope, on one channel's rising, falling or either edge. Only edges
after the trigger was armed, and after the last trigger, count. The trigger
edge is put at the delay's place across the scope (a slider, 1 div from the
left to start with), with every channel drawn around that instant. A dashed
line marks it.

- **auto:** scroll, and lock to a trigger when one comes; back to scrolling
  after a window with none.
- **normal:** hold the last triggered picture until the next.
- **single:** catch one and stop. Run catches another.

Run/Stop, at the end of the trigger's row, labelled with what a press will do: in single,
Run waits for the next trigger and stops on it (Stop while it waits gives
up); in the other modes, Stop freezes the picture as it is and Run goes on.

A pulse shorter than a column counts as both edges. The trigger is placed
to within one column, a pixel. Moving the delay on a held picture redraws
it around the same instant; what falls outside what was kept is blank.

**Normal and single trigger in the device**, which looks at every sample.
The page sees only what it is sent, and at a fast timebase that is a
snapshot of the newest two screens a round trip: at 1 us a sample, about 1%
of the signal, so a single trigger on a short burst (a serial line's) could
take 20 seconds to land. Armed by the page (`/io/trigger`), a task on core 1
checks the trigger channel's samples as the DMA fills each buffer, and on
the first edge keeps the window around it -- the delay's worth before, the
rest after -- as a capture, which comes back with the page's next history
answer; single stops on it, normal arms again. Arming starts from the
newest sample the page had, not from when the request reaches the device,
so the network's 50-100 ms in between misses nothing the ring still holds.
While the device triggers, the page asks for only a few columns four times
a second, for the pins' values. **Auto** stays in the page, from the
columns it is sent: it scrolls between triggers anyway.

PWM is the LED controller (LEDC): up to 8 pins at once, at up to 4
different frequencies (pins at the same frequency share a timer), from 10 Hz
to 40 kHz. A pin set to PWM starts at 1 kHz and 50%.

Which pins appear (`main/io_pins.h` has the detail):

- **Shown as a range, not offered:** what ESP-IDF reserved -- the flash and
  PSRAM pins above all (the ESP32's 6-11 and 16-17, the S3's 26-37), a row
  for each run of them.
- **Shown, not offered, with the reason:** the S3's USB pins and the
  `scope_clock` pin.
- **Watch only:** the serial console's pins (the ESP32's GPIO 1 and 3, or
  the S3's 43 and 44 when its console is on the UART). Always an input, with
  its level shown, and a channel the scope can show -- the console's own
  traffic -- but with no mode to set: a mode would make it a plain GPIO and
  cut the console off. Only its input is turned on, which drives nothing.
- **The board's LED is an ordinary pin.** This program leaves out BitBang's
  LED settings (`cfg.led = false`), so the page is the pin's only owner. A
  board whose LED a pin driven high would burn -- the ESP32-S3-EYE v2.1's,
  on GPIO 3, which must be open drain -- should have that pin in
  `reserved`.
- **Offered, marked ⚠:** the strapping pins, which the chip reads at reset
  to choose how it boots; the mark's tooltip says so and points at the
  chip's documentation. Setting one from the page can't affect a boot, since a
  reset puts every pin back before the chip reads them and nothing is saved;
  something wired to it that holds it the wrong way at reset can.
- **Inputs only:** the ESP32's GPIO 34 to 39, which have no pulls either;
  and the pins in the `reserved` setting, which the board has wired to
  something, marked *wired*: they can be watched on the scope, but have no
  pulls, outputs or PWM, which would fight what is on them. The device
  refuses those too, from a script or a restored setting.

Nothing is driven until you set it -- an offered pin's input is turned on,
so it can be drawn, and nothing else -- and a restart puts every pin back.

## From a script

The page's own requests, through the device's URL like anything else:

    GET  /io                       every pin: {"chip":..., "pins":[...]}
    POST /io?gpio=4&mode=output    off, input, input_pullup, input_pulldown, output, pwm
    POST /io?gpio=4&level=1        switch an output
    POST /io?gpio=4&freq=500&duty=25   PWM, or change it (either alone keeps the other)
    POST /io?period=10000          sample every pin's history every 10 ms
    POST /io/history?w=600         body "4:1234,5:88,7": those pins' columns since
                                   those numbers (7 alone: all it has); &c=3
                                   adds the device trigger's capture if newer
                                   than number 3
    POST /io/trigger?gpio=4&edge=falling&pre=90&cols=896&from=1234
                                   arm the device's trigger for one capture
                                   (no gpio=: disarm)

## Settings

On the settings page's I/O tab:

- `reserved`: the board's wired pins, like `2,4,12-15`, which are inputs
  only. The web installer sets it for the board picked. It is board
  configuration, so Restore defaults keeps it, and it takes effect at the
  next restart.
- `scope_clock`: a pin with nothing wired to it but perhaps a button, for
  sampling the scope's fast timebases by hardware (above). It carries a
  square wave at the sample rate while one is shown, at the weakest drive
  strength, and is shown on the page but not offered. GPIO 0 by default:
  the BOOT pin, which every ESP32 and S3 board has, usually with only the
  button on it (a few milliamps through it if pressed while sampling), and
  which a reset lets go before the chip reads it. -1: none, and the timer
  samples at every timebase. Board configuration, like `reserved`; it
  takes effect at the next restart.

The page has BitBang's settings panel at the top, folded to its button
until opened: these on its I/O tab, and the Device tab, where `restart`
applies the two that wait for one.
- `restore`: put the pins back at startup as they were last set from the
  page -- modes, outputs, PWM. On; turn it off to have every pin start
  undriven. With it on, an output that was high comes back high by itself,
  whatever is wired to it (it starts low, then is set). It happens after
  boot, so the strapping pins are read as usual.

Kept but not shown there: `p0` to `p48`, how each pin was last set
(`output:1`, `pwm:1000:50`), written by the device after each change; and
`channels`, `tdiv` (seconds), `trig_mode`, `trig_src`, `trig_edge` and `trig_pos`,
the scope, written by the page. All are ordinary settings -- saved a moment
after the last change, the same from any browser, kept across a restart,
and part of an export of the device's settings. Each is short because the
settings module keeps at most 31 characters of a value.

## Not yet

Analog input; labels from the board (the XIAO's D0 to
D10); a WebSocket instead of held requests, which waits on BitBang's bridge
carrying an app's WebSockets.
