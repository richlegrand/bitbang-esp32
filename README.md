# BitBang signaling for the ESP32

A signaling backend that lets the Espressif port of the AWS KVS WebRTC SDK
reach a browser through BitBang, plus a minimal example that registers a
device, brings up a data channel, and serves a page over it.

## Layout

    components/bitbang_signaling/   the reusable component
    examples/bitbang_register/      registers, connects, serves hello world

## Building

Needs ESP-IDF v5.5.x and our fork of the KVS WebRTC SDK:

    git clone -b bitbang git@github.com:richlegrand/amazon-kinesis-video-streams-webrtc-sdk-c.git kvs-webrtc-esp
    cd kvs-webrtc-esp && git submodule update --init --recursive

The example looks for it at `../../../kvs-webrtc-esp/esp_port`; set
`KVS_ESP_PORT` if it lives elsewhere.

    . ~/ringtail/esp-idf-v5.5.5/export.sh
    cd examples/bitbang_register
    cp sdkconfig.defaults.local.example sdkconfig.defaults.local   # then fill in wifi
    idf.py build flash monitor

### The fork

`beta-reference-esp-port` needs three changes to serve a data channel to a
browser; they live on the `bitbang` branch of the fork rather than as a patch
file here, so they can be rebased and offered upstream as ordinary commits.

To pull upstream in:

    cd kvs-webrtc-esp
    git fetch upstream
    git rebase upstream/beta-reference-esp-port
    git push --force-with-lease origin bitbang

Rebase rather than merge: the series is short and is meant to stay readable
as a set of proposals. `upstream` has its push URL disabled on purpose.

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
