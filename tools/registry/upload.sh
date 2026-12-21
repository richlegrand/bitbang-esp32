#!/usr/bin/env bash
# Upload what pack.sh made to the ESP Component Registry.
#
#   tools/registry/upload.sh <out-dir> <version> [compote upload options...]
#
# <out-dir> is the one given to pack.sh. The token comes from the
# environment (IDF_COMPONENT_API_TOKEN, as in the GitHub workflow) or from a
# profile in ~/.espressif/idf_component_manager.yml (--profile staging).
#
# Each component goes up after the ones it depends on, since the registry
# checks a component's dependencies when it processes it. --allow-existing
# makes a rerun after a failure pick up where it stopped: versions already
# there count as done. Registry versions are permanent; a bad one can only
# be yanked.
set -euo pipefail

OUT=${1:?usage: upload.sh <out-dir> <version> [compote options...]}
VERSION=${2:?usage: upload.sh <out-dir> <version> [compote options...]}
shift 2
NS=richlegrand
DIST=$OUT/dist

# Dependencies first: the KVS port from the bottom up, then ours.
ORDER="media_stream_if esp_usrsctp libsrtp2 libwebsockets esp_webrtc_utils
       kvs_utils credential state_machine app_webrtc kvs_webrtc
       bitbang_access bitbang_ota bitbang_signaling bitbang_stream bitbang_settings
       bitbang_console bitbang_httpd bitbang"

# The order has to name exactly what pack.sh packed: a component added there
# and not here would otherwise never be uploaded.
packed=$(cd "$DIST" && ls -- *_"$VERSION".tgz | sed "s/_$VERSION\.tgz\$//" | sort)
listed=$(printf '%s\n' $ORDER | sort)
if [ "$packed" != "$listed" ]; then
    echo "upload.sh: the archives in $DIST and the upload order differ:" >&2
    diff <(echo "$packed") <(echo "$listed") >&2 || true
    exit 1
fi

for c in $ORDER; do
    echo "== $NS/$c $VERSION"
    compote component upload --namespace "$NS" --name "$c" \
        --archive "$DIST/${c}_$VERSION.tgz" --allow-existing "$@"
done
echo "done: $(echo $ORDER | wc -w) components at $VERSION"
