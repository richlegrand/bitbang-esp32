#!/usr/bin/env bash
# Pack bitbang-esp32 and the KVS WebRTC port it runs on as ESP Component
# Registry components, under one namespace, all at one version.
#
#   tools/registry/pack.sh <out-dir> [version]
#
# <out-dir>/stage/<name>/ is each component as it will be published, and
# <out-dir>/dist/ the archives (compote component pack). Nothing is uploaded.
#
# In this repo the components find each other by folder (bitbang.cmake, and
# path: dependencies in the KVS port's manifests). Published, each one stands
# alone, so staging:
#   - writes each manifest from the component's own (manifest.py): every
#     path: dependency becomes our published component, pinned to this same
#     version, since they are released together;
#   - copies the KVS SDK's src/, which kvs_webrtc and app_webrtc compile from
#     the root of the SDK checkout, into those two as sdk/src;
#   - copies media_stream's headers into media_stream_if, which uses them from
#     the sibling folder;
#   - adds the KVS LICENSE and NOTICE (Apache-2.0) to the port's components,
#     and this repo's LICENSE (MIT) to ours;
#   - adds sdkconfig.bitbang*, partitions/ and docs/ to bitbang, for its README.
# The repo and the fork are left as they are.
set -euo pipefail

OUT=${1:?usage: pack.sh <out-dir> [version]}
VERSION=${2:-0.1.0}
NS=richlegrand
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
KVS_ESP_PORT=${KVS_ESP_PORT:-$ROOT/third_party/kvs-webrtc-esp/esp_port}
KVS_ROOT=$(cd "$KVS_ESP_PORT/.." && pwd)
KVS=$KVS_ESP_PORT/components
BB_URL=https://github.com/richlegrand/bitbang-esp32
KVS_URL=https://github.com/richlegrand/amazon-kinesis-video-streams-webrtc-sdk-c
TARGETS=esp32,esp32s3

# What the KVS components reach through their path: dependencies, starting
# from the three bitbang.cmake adds.
KVS_COMPONENTS="app_webrtc kvs_webrtc kvs_utils esp_webrtc_utils libsrtp2 esp_usrsctp
                media_stream_if credential state_machine libwebsockets"
BB_COMPONENTS="bitbang bitbang_access bitbang_signaling bitbang_httpd bitbang_settings bitbang_console
               bitbang_ota bitbang_stream"

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
STAGE=$OUT/stage
DIST=$OUT/dist
rm -rf "$STAGE" "$DIST"
mkdir -p "$STAGE" "$DIST"

# stage <name> <source dir>
stage() {
    rsync -a --exclude build --exclude .git --exclude __pycache__ \
        --exclude idf_component.yml --exclude dependencies.lock \
        "$2/" "$STAGE/$1/"
}

# manifest <name> <source manifest> <description> <license> <url> [manifest.py options...]
manifest() {
    local name=$1 src=$2 desc=$3 license=$4 url=$5
    shift 5
    python "$HERE/manifest.py" "$src" "$STAGE/$name/idf_component.yml" \
        --version "$VERSION" --namespace "$NS" --targets "$TARGETS" \
        --description "$desc" --license "$license" --url "$url" "$@"
}

# ours <name>: a dependency on another component of this release, for --dep.
ours() { echo "$NS/$1: \"$VERSION\""; }

# --- The KVS WebRTC port

for c in $KVS_COMPONENTS; do
    stage "$c" "$KVS/$c"
done

for c in kvs_webrtc app_webrtc; do
    mkdir -p "$STAGE/$c/sdk"
    cp -a "$KVS_ROOT/src" "$STAGE/$c/sdk/src"
    # Their CMakeLists find the SDK at the checkout's root; staged, it is here.
    sed -i 's#^set(KVS_WEBRTC_ROOT .*#set(KVS_WEBRTC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/sdk")#' \
        "$STAGE/$c/CMakeLists.txt"
    grep -q 'CMAKE_CURRENT_SOURCE_DIR}/sdk")' "$STAGE/$c/CMakeLists.txt" ||
        { echo "pack.sh: $c: KVS_WEBRTC_ROOT not found to rewrite" >&2; exit 1; }
done

# media_stream_if is media_stream's headers alone, which it finds in the
# sibling folder; staged, it carries its own copy.
cp -a "$KVS/media_stream/include" "$STAGE/media_stream_if/include"
sed -i 's#"\.\./media_stream/include"#"include"#' "$STAGE/media_stream_if/CMakeLists.txt"
grep -q 'INCLUDE_DIRS "include"' "$STAGE/media_stream_if/CMakeLists.txt" ||
    { echo "pack.sh: media_stream_if: include path not found to rewrite" >&2; exit 1; }

# Amazon's and Espressif's code: Apache-2.0, with the SDK's NOTICE. The two
# third-party libraries keep their own (usrsctp BSD-3-Clause, libwebsockets
# MIT); libsrtp2's port is Espressif's around Cisco's BSD library.
for c in app_webrtc kvs_webrtc kvs_utils esp_webrtc_utils libsrtp2 media_stream_if credential state_machine; do
    cp "$KVS_ROOT/LICENSE" "$KVS_ROOT/NOTICE" "$STAGE/$c/"
done

kvs() {  # kvs <name> <description> <license> [manifest.py options...]
    local name=$1 desc=$2 license=$3
    shift 3
    manifest "$name" "$KVS/$name/idf_component.yml" "$desc (bitBang's build)" "$license" "$KVS_URL" "$@"
}
kvs app_webrtc       "KVS WebRTC port: the application layer" Apache-2.0
kvs kvs_webrtc       "The KVS WebRTC C SDK for ESP-IDF" Apache-2.0
kvs kvs_utils        "KVS WebRTC port: the SDK's utility layer" Apache-2.0
kvs credential       "KVS WebRTC port: credential providers" Apache-2.0
kvs state_machine    "KVS WebRTC port: the state machine" Apache-2.0
kvs media_stream_if  "KVS WebRTC port: the media stream interface headers" Apache-2.0
kvs libsrtp2         "libsrtp2 (Cisco) for the KVS WebRTC port, mbedTLS crypto" "Apache-2.0 AND BSD-3-Clause"
kvs esp_usrsctp      "usrsctp for the KVS WebRTC port's data channels" BSD-3-Clause
kvs libwebsockets    "libwebsockets for the KVS WebRTC port" MIT
kvs esp_webrtc_utils "KVS WebRTC port: ESP-IDF utilities" Apache-2.0

# --- bitBang (MIT). Its components name each other in CMake (REQUIRES), not
# in manifests, so each one's dependencies on the others are listed here.

for c in $BB_COMPONENTS; do
    stage "$c" "$ROOT/components/$c"
    cp "$ROOT/LICENSE" "$STAGE/$c/"
done
# What bitbang's README points registry users to: the settings files, the
# partition tables and the guides, which in the repo live at its root.
cp "$ROOT"/sdkconfig.bitbang "$ROOT"/sdkconfig.bitbang.esp32s3 "$STAGE/bitbang/"
cp -a "$ROOT/partitions" "$ROOT/docs" "$STAGE/bitbang/"

bb() {  # bb <name> <description> [our components it requires...]
    local name=$1 desc=$2
    shift 2
    local deps=() d
    for d in "$@"; do
        deps+=(--dep "$(ours "$d")")
    done
    manifest "$name" "$ROOT/components/$name/idf_component.yml" "bitBang: $desc" MIT "$BB_URL" \
        ${deps[@]+"${deps[@]}"}
}
bb bitbang_access    "the permission bits each link grants"
bb bitbang_ota       "firmware updates over the browser link"
bb bitbang_stream    "live media streams to the browser" app_webrtc
bb bitbang_signaling "the device's identity and its link to the signaling server" \
    app_webrtc bitbang_access
bb bitbang_settings  "settings a device declares and the browser renders" \
    bitbang_access bitbang_signaling
bb bitbang_console   "the device console, readable from the browser" bitbang_signaling
bb bitbang_httpd     "browser requests to the device's own esp_http_server" \
    bitbang_signaling bitbang_settings bitbang_ota bitbang_console
bb bitbang           "reach this device from any browser, by a URL" \
    bitbang_signaling bitbang_stream bitbang_httpd bitbang_settings bitbang_console \
    bitbang_ota app_webrtc kvs_webrtc

# --- Pack

for dir in "$STAGE"/*/; do
    name=$(basename "$dir")
    (cd "$dir" && compote component pack --name "$name" --dest-dir "$DIST" >/dev/null)
    echo "packed $NS/$name $VERSION"
done
