# Development scripts

Not part of the board package or the component build -- these drive the
edit/flash/measure loop on a desk.

`bb` and `idfset` derive the workspace holding `bitbang-esp32`, `bitbang-arduino`,
`esp-idf` and the rest from their own location, so a checkout anywhere works.
Override with `BB_WORKSPACE` if the layout differs. Symlinking them into the
workspace root is convenient and supported:

    ln -s bitbang-esp32/tools/bb bb
    ln -s bitbang-esp32/tools/idfset idfset

## `bb` -- the Arduino loop

Build, flash and monitor a sketch against the BitBang board package.

    bb run              compile, upload, monitor  (the default)
    bb build            compile only
    bb flash            compile, then upload
    bb monitor          monitor only, teeing to $BB_WORKSPACE/output.txt
    bb reset            hard reset
    bb ide-sync         refresh the Arduino IDE snap's copy of the platform

The build path is derived from the sketch and a hash of the FQBN, never typed.
An upload against a stale `--input-dir` succeeds and reports every image
"verified", because the bytes on the chip already match the ones on disk --
which looks exactly like a good flash of the wrong firmware.

`DEBUG=none|error|warn|info|debug|verbose` raises logging for code compiled
with the sketch. It cannot reach the precompiled libraries: those ship with
`CONFIG_LOG_MAXIMUM_LEVEL=1`, so every call above `ESP_LOGE` was discarded when
they were built. Raising those means rebuilding them.

`bb ide-sync` exists because the Arduino IDE snap cannot execute anything
outside its own home, and the platform runs its own tools. It gives the snap
symlinked sources -- so repo edits stay live -- with `tools/` as a dereferenced
hardlink tree, plus a Python 3.6 stand-in for `flasher.py`.

## `idfset` -- sdkconfig experiments

Flip options on the `bitbang_camera` example and rebuild.

    idfset CONFIG_LWIP_TCPIP_CORE_LOCKING=n
    idfset CONFIG_ESP32S3_DATA_CACHE_64KB=y CONFIG_FREERTOS_HZ=100
    idfset --show

`sdkconfig`, not `sdkconfig.defaults`: nothing here survives a `fullclean`,
which is the point until a number is worth keeping. Promote the ones that are.
`n` means "is not set", `-n` edits without building, and an option that is not
already in `sdkconfig` is an error rather than a silent append that never takes
effect.

## `bitbang_bench` -- transport benchmark

An ESP-IDF project, built like the examples:

    cd tools/bitbang_bench
    cp sdkconfig.defaults.local.example sdkconfig.defaults.local   # then fill in wifi
    idf.py build flash monitor

No camera and no HTTP: it opens a data channel and, when the browser calls
`__bitbangConnection.startBench()`, sweeps message sizes and reports what it
offered the transport. The browser reports what arrived. Delivery mode
(unordered, message lifetime), time per size and a rate cap are in
menuconfig.

Set `CONFIG_BITBANG_BENCH_UDP_HOST` to run a raw UDP sweep first, as the
ceiling the encrypted transport sits under; run `udp_sink.py` on that host to
count what arrived.
