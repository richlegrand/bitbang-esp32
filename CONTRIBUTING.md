# Contributing to bitBang for the ESP32

Thanks for helping out. This page is for working on bitBang itself: where to
ask, how to build from a clone, what to check before a pull request, and how
our fork of the KVS WebRTC SDK is kept. To use bitBang in your own project,
start with [the setup steps](docs/api.md#adding-bitbang-to-a-project).

## Questions, bugs and ideas

- **Questions and ideas** go in
  [Discussions](https://github.com/richlegrand/bitbang/discussions), shared by
  all the bitBang projects.
- **Bugs** go in [issues](https://github.com/richlegrand/bitbang-esp32/issues).
  The board, the ESP-IDF version and the serial log around the problem save a
  lot of back and forth. The log prints your device's links, so take those out
  first: they're keys.
- **Security problems** go in a
  [private advisory](https://github.com/richlegrand/bitbang-esp32/security/advisories/new),
  not an issue.

## Building from a clone

You need ESP-IDF v5.5.x. Our fork of the KVS WebRTC SDK comes with this repo
as a submodule, `third_party/kvs-webrtc-esp`:

    git clone --recursive https://github.com/richlegrand/bitbang-esp32.git

In a clone made without `--recursive`, run
`git submodule update --init --recursive`.

The examples build against the components in this checkout rather than the
registry's. They do it by including `bitbang.cmake` from their top-level
`CMakeLists.txt`, before `project.cmake`. It adds our components and the
fork's, and names `sdkconfig.bitbang` for `SDKCONFIG_DEFAULTS`, listed first
so the project's own defaults win:

    include(path/to/bitbang-esp32/bitbang.cmake)
    set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)

A project of your own can do the same, to build against a checkout instead of
the registry.

To skip the access point while you work, give the examples a network in an
untracked file:

    . <your esp-idf>/export.sh
    cd examples/hello
    cp sdkconfig.defaults.local.example sdkconfig.defaults.local   # then fill in Wi-Fi
    idf.py build flash monitor

Set `KVS_ESP_PORT` to another checkout's `esp_port` directory to build
against that instead, for example while working on the fork.

## Before a pull request

CI builds every example, for both chips and for each camera board, and runs
the signaling component's host test. To run the host test yourself:

    cd components/bitbang_signaling/host_test
    idf.py --preview set-target linux
    idf.py build && ./build/bitbang_verify_host_test.elf

A green build doesn't mean the device works, so if your change touches the
connection, streams or memory, try it on a board too, ideally with a browser
connected for a few minutes. Say in the pull request what you tested on.

Keep a pull request to one change. Small ones get merged faster.

## Layout

    components/                     the library: bitbang (start here),
                                    bitbang_signaling, bitbang_stream,
                                    bitbang_settings, bitbang_console,
                                    bitbang_httpd, bitbang_ota
    docs/                           developer guides
    examples/                       hello, camera, settings_tour, waveforms,
                                    file_server, repl
    tools/bitbang_bench/            transport benchmark
    third_party/kvs-webrtc-esp/     our KVS WebRTC fork, a submodule
    bitbang.cmake                   include from a project to use all of it
    sdkconfig.bitbang*              the ESP-IDF settings bitBang needs
    partitions/                     partition tables with two app slots

## Knowing what's on the chip

The boot banner's "Compile time" is stale: ESP-IDF only regenerates the app
descriptor when its own source changes, so it can name an older build than
the one running. The examples log their ELF hash instead:

    I (815) hello: bitBang hello, build 577736eb783e3452

`idf.py build` prints the same value, so a flash that didn't take is one line
to spot rather than an hour.

## Working on the fork

Espressif's `beta-reference-esp-port` of the KVS WebRTC SDK needs changes to
serve a data channel to a browser (three at first, about 60 commits now:
DTLS, SCTP, teardown, instrumentation). They live on the `bitbang` branch of
[our fork](https://github.com/richlegrand/amazon-kinesis-video-streams-webrtc-sdk-c/tree/bitbang)
rather than as a patch file here.

This repo pins one commit of that branch. After pushing new work to the fork,
move the pin forward and commit it here:

    cd third_party/kvs-webrtc-esp
    git pull origin bitbang
    git submodule update --init --recursive
    cd ../..
    git add third_party/kvs-webrtc-esp

The submodule is shallow (`shallow = true` in `.gitmodules`): the fork's full
history is about 900 MB, the pinned commit about 8 MB.

To pull upstream in, in a full checkout of the fork:

    git fetch upstream
    git merge upstream/beta-reference-esp-port
    git push origin bitbang

Merge rather than rebase: releases pin commits of this branch, so its history
is never rewritten. To offer a change upstream, cherry-pick it onto a fresh
branch from `upstream/beta-reference-esp-port` and open the pull request from
that. Each bitBang release tags the fork (`bitbang-r1`, ...). `upstream` has
its push URL disabled on purpose.
