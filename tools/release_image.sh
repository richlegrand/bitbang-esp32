#!/bin/bash
# Build one example as a release image, the way the web installer ships it
# (bitbang-docs web-installer.md, *Installing*, *Builds*).
#
#   tools/release_image.sh <example> <program> <version> <target> <out> [ref] [board]
#
#   example   examples/<example>, e.g. bitbang_camera
#   program   the installer catalog's id for it, e.g. camera
#   version   e.g. 0.1.0: the app description's version, and the folder
#   target    esp32s3 or esp32
#   out       where the files go: <out>/<program>/<version>/<target>/ and
#             <out>/tables/
#   ref       the commit to build (default HEAD); it must be committed
#   board     a boards/<board>.defaults overlay (-D BITBANG_BOARD), e.g.
#             esp32cam for the ESP32 image, which needs one for its chip
#
# From a clean checkout of <ref> in a temporary worktree, so nothing that
# isn't committed gets in: no sdkconfig, and above all no
# sdkconfig.defaults.local, which holds a developer's Wi-Fi password. The
# image has no network of its own; a device gets one from the installer,
# the captive portal or its settings.
#
# Writes bootloader.bin and app.bin, the partition tables the installer
# writes by flash size (tables/<name>.bin, from partitions/*.csv), and
# manifest.json with each file's size and SHA-256 -- what the installer's
# catalog records (bitbang-installer tools/add_build.py).
set -euo pipefail

if [ $# -lt 5 ]; then
    sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
EXAMPLE=$1 PROGRAM=$2 VERSION=$3 TARGET=$4 OUT=$5 REF=${6:-HEAD} BOARD=${7:-}

REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${IDF_PATH:?run . <esp-idf>/export.sh first}"

COMMIT=$(git -C "$REPO" rev-parse --verify "$REF^{commit}")
if [ "$REF" = HEAD ] && ! git -C "$REPO" diff --quiet HEAD -- components examples partitions \
        bitbang.cmake 'sdkconfig.*'; then
    echo "uncommitted changes in components, examples, partitions, bitbang.cmake or the" \
         "root sdkconfig files: they would not be in" \
         "the image. Commit them, or name a ref." >&2
    exit 1
fi

WORK=$(mktemp -d)
trap 'git -C "$REPO" worktree remove --force "$WORK/src" >/dev/null 2>&1 || true; rm -rf "$WORK"' EXIT

echo "== checkout ${COMMIT:0:7} into $WORK/src"
git -C "$REPO" worktree add --detach "$WORK/src" "$COMMIT" >/dev/null
# Submodules are copied from the local checkout -- no network, and their
# own submodules come along (kvs-webrtc-esp has three) -- but only when the
# copy is exactly the commit <ref> records, with nothing changed in it or in
# them. Otherwise the image would not be what <ref> says it is.
for sm in $(git -C "$WORK/src" config -f .gitmodules --get-regexp '^submodule\..*\.path$' | awk '{print $2}'); do
    want=$(git -C "$REPO" ls-tree "$COMMIT" "$sm" | awk '{print $3}')
    have=$(git -C "$REPO/$sm" rev-parse HEAD)
    if [ "$want" != "$have" ]; then
        echo "$sm is at ${have:0:7}, but ${COMMIT:0:7} records ${want:0:7}" >&2
        exit 1
    fi
    if [ -n "$(git -C "$REPO/$sm" status --porcelain --ignore-submodules=none)" ]; then
        echo "$sm has local changes" >&2
        exit 1
    fi
    rm -rf "${WORK:?}/src/$sm"
    cp -a "$REPO/$sm" "$WORK/src/$sm"
done

SRC="$WORK/src/examples/$EXAMPLE"
[ -d "$SRC" ] || { echo "no examples/$EXAMPLE at ${COMMIT:0:7}" >&2; exit 1; }
# ESP-IDF takes the app description's version from version.txt.
echo "$VERSION" > "$SRC/version.txt"

ARGS=(-C "$SRC" -B "$WORK/build" -D SDKCONFIG="$WORK/sdkconfig" -D IDF_TARGET="$TARGET")
[ -n "$BOARD" ] && ARGS+=(-D BITBANG_BOARD="$BOARD")
echo "== build $EXAMPLE $VERSION for $TARGET${BOARD:+ ($BOARD)}"
idf.py "${ARGS[@]}" build > "$WORK/build.log" 2>&1 || { tail -40 "$WORK/build.log"; exit 1; }

# Nothing of a developer's may be in it. The worktree has no
# sdkconfig.defaults.local, so this only confirms it.
if grep -qE '^CONFIG_BITBANG_WIFI_(SSID|PASSWORD)="[^"]' "$WORK/sdkconfig"; then
    echo "the build has a Wi-Fi network in it; refusing" >&2
    exit 1
fi
grep -q '^CONFIG_BITBANG_WIFI_AP_TEST=y' "$WORK/sdkconfig" && { echo "AP test build; refusing" >&2; exit 1; }

PROJECT=$(sed -n 's/^project(\([A-Za-z0-9_]*\)).*/\1/p' "$SRC/CMakeLists.txt")
DEST="$OUT/$PROGRAM/$VERSION/$TARGET"
mkdir -p "$DEST" "$OUT/tables"
cp "$WORK/build/bootloader/bootloader.bin" "$DEST/bootloader.bin"
cp "$WORK/build/$PROJECT.bin" "$DEST/app.bin"
for csv in "$WORK/src/partitions/"*.csv; do
    name=$(basename "$csv" .csv)
    python "$IDF_PATH/components/partition_table/gen_esp32part.py" -q "$csv" "$OUT/tables/$name.bin"
done

file_json() {   # path, as {"size":...,"sha256":"..."}
    printf '{"size": %d, "sha256": "%s"}' "$(stat -c %s "$1")" "$(sha256sum "$1" | cut -d' ' -f1)"
}
get() { sed -n "s/^$1=\(.*\)/\1/p" "$WORK/sdkconfig" | tr -d '"'; }
PSRAM=quad
grep -q '^CONFIG_SPIRAM_MODE_OCT=y' "$WORK/sdkconfig" && PSRAM=octal
grep -q '^CONFIG_SPIRAM=y' "$WORK/sdkconfig" || PSRAM=none
MINREV=$(get CONFIG_ESP_REV_MIN_FULL)

{
    echo "{"
    echo "  \"program\": \"$PROGRAM\", \"project\": \"$PROJECT\", \"version\": \"$VERSION\","
    echo "  \"target\": \"$TARGET\", \"board_overlay\": \"$BOARD\","
    echo "  \"commit\": \"$COMMIT\", \"idf\": \"$(cd "$IDF_PATH" && git describe --tags 2>/dev/null || echo unknown)\","
    echo "  \"psram_mode\": \"$PSRAM\", \"min_rev_full\": ${MINREV:-0},"
    echo "  \"flash_mode\": \"$(get CONFIG_ESPTOOLPY_FLASHMODE)\", \"flash_freq\": \"$(get CONFIG_ESPTOOLPY_FLASHFREQ)\","
    echo "  \"bootloader\": $(file_json "$DEST/bootloader.bin"),"
    echo "  \"app\": $(file_json "$DEST/app.bin"),"
    echo "  \"tables\": {"
    first=1
    for t in "$OUT/tables/"*.bin; do
        [ $first = 1 ] || echo ","
        first=0
        printf '    "%s": %s' "$(basename "$t" .bin)" "$(file_json "$t")"
    done
    echo
    echo "  }"
    echo "}"
} > "$DEST/manifest.json"

echo "== $DEST"
ls -l "$DEST" "$OUT/tables"
