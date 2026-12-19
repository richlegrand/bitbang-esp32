# Waveforms

![The waveforms example](../../docs/media/waveforms.webp)

The original intent was to provide a program that lets you read and write
GPIO signals remotely: set each free pin to an input or an output, see its
level, switch it, drive PWM on it, from a phone or a laptop, through
bitBang. Then waveform visualization was added, and it grew into something
more like an oscilloscope -- still useful for controlling signals remotely,
but also good for bringing up a new board or debugging one: watch many
pins at once, trigger on an edge, from 5 h/div down to 20 us/div, with
timing set by the chip's crystal (for up to 8 channels) rather than by
whatever else the chip is doing.

It runs on the ESP32 and the ESP32-S3, any board with PSRAM, one image per
chip.

## Configure, build, flash, and run

For Wi-Fi, you can either configure your network in menuconfig 
(`idf.py menuconfig`) under `bitBang→Wi-Fi`

or leave it out. With no network to join, the device opens [an access point](../../docs/api.md#wi-fi-provisioning)
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

Set your chip (`esp32s3` or `esp32`), then build:

    idf.py set-target esp32s3
    idf.py build flash monitor

The monitor prints [the device's two links](../../docs/api.md#the-devices-links) and a QR code in a box once it registers,

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

Scan the QR code or copy the owner link and bring it up in a browser. 

**Use it.**

1. Pick a mode for each GPIO pin you're interested in.
2. At the top of the page is the scope. Choose a pin to visualize by clicking on `+ channel`. 
As soon as you add a pin, the scope will display its state/waveform. 
3. If you have more than one GPIO, you might want to set which GPIO to trigger on.
The trigger settings resemble a digital oscilloscope's settings. 

A quick check: set a pin to PWM at 1 kHz and put it on the scope.

### Settings (the gear, I/O tab)

- `reserved`: the board's wired pins, like `2,4,12-15`; inputs only. The
  web installer sets it. Requires a restart.
- `scope_clock`: the pin for hardware sampling's clock, GPIO 0 by default;
  -1 for none (the timer at every timebase). Requires a restart.
- `restore`: put the pins back at startup as they were last set. On.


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
