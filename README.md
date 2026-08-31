# BitBang signaling for the ESP32

A signaling backend that lets the Espressif port of the AWS KVS WebRTC SDK
reach a browser through BitBang, plus a minimal example that registers a
device, brings up a data channel, and serves a page over it.

## Layout

    components/bitbang_signaling/   the reusable component
    examples/bitbang_register/      registers, connects, serves hello world
    patches-bitbang/                local changes to the vendored SDK

## Building

Needs ESP-IDF v5.5.x and a checkout of the KVS WebRTC SDK's
`beta-reference-esp-port` branch. The example looks for the SDK at
`../../../kvs-webrtc-esp/esp_port`; point `KVS_ESP_PORT` elsewhere if it
lives somewhere else.

    . ~/ringtail/esp-idf-v5.5.5/export.sh
    cd examples/bitbang_register
    idf.py build flash monitor

The SDK needs the patch in `patches-bitbang/` applied -- without it the
device offers with no data channel and the browser has nothing to open.

## Knowing what is on the chip

The boot banner's "Compile time" is stale: IDF only regenerates the app
descriptor when its own source changes, so it can name an older build than
the one running. The example logs its ELF hash instead:

    I (815) bitbang_register: BitBang signaling registration test, build 577736eb783e3452

`idf.py build` prints the same value, so a flash that did not take is one
line to spot rather than an hour.

## Status

Registration, verify, and the data channel work. Connections are currently
intermittent: some come up in about a second, others burn the SDK's 12s
connectivity-check timeout and fail. Under investigation.

Not yet done: on-device RSA keygen with NVS storage (the identity is a
compiled-in throwaway key), and the fingerprint-vs-SDP check in verify.
