# repl

An `esp_console` command line you can reach from anywhere. Type at the serial
port on the bench or into [the device's page](../../docs/console.md#walkthrough-examplesrepl) in a browser -- both at once, into
the same line, as two people on one serial cable would.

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

The owner link shows the REPL, and you can type straight away. The share link
gets the page but no console.

The log level starts at `error`, because anything chattier breaks into the line
being typed. `log info` turns it back up.

## Commands

    help      list them
    free      free heap, now and at worst
    uptime    time since boot
    version   what is running
    log       show the log level; `log warn` and so on sets it
    url       this device's share link, to hand out
    echo      print the arguments
    restart   restart the device

Add your own with `esp_console_cmd_register`, as `register_commands` does.

Line editing is basic for now: typing, backspace and Enter, with no history or
arrow keys.
