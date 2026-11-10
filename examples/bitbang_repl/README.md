# bitbang_repl

An `esp_console` command line you can reach from anywhere. Type at the serial
port on the bench or into the device's page in a browser -- both at once, into
the same line, as two people on one serial cable would.

Almost all of it is stock ESP-IDF: `esp_console`'s command table and `help`,
linenoise for the line, `esp_console_run` to dispatch. The BitBang part is under
stdin and stdout rather than in the code -- see `main/repl_main.c`, and
`device-console.md`, *The input path*, for the design.

## Build and flash

    idf.py build flash monitor

For Wi-Fi, either put your network in `sdkconfig.defaults.local`:

    cp sdkconfig.defaults.local.example sdkconfig.defaults.local
    $EDITOR sdkconfig.defaults.local

or leave it out. With no network to join, the device opens an access point
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

The monitor prints the device's URL. Opening it shows the REPL, full window and
with no toolbar, and you can type straight away.

The log level starts at `error`, because anything chattier breaks into the line
being typed. `log info` turns it back up.

## Commands

    help      list them
    free      free heap, now and at worst
    uptime    time since boot
    version   what is running
    log       show the log level; `log warn` and so on sets it
    url       this device's URL, and the code that pairs a CLI with it
    echo      print the arguments
    restart   restart the device

Add your own with `esp_console_cmd_register`, as `register_commands` does.

## Who can type

Anyone with the device's URL. The device has no view-only links yet, so the
access code in the URL is all it takes. That is fine for `uptime`; think before
adding a command that erases or reconfigures something. Input is off unless the
firmware turns it on (`bitbang_console_input_enable`), which is this example's
whole point and should not be copied into firmware that has serial commands
written for someone standing at the bench.

## Line editing

Dumb mode for now: typing, backspace, Enter. Every viewer sees one stream, and
the browser panel does not yet render linenoise's cursor movement, so history
and arrow keys wait until it does.
