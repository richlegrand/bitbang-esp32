# Local patches to the vendored SDK

`app_webrtc.c.orig` is the file as it came from `beta-reference-esp-port`.
`app_webrtc.patch` is applied in the working tree already; both are here so
the changes can be reproduced against a fresh checkout, or dropped when
upstream takes them.

    cd <kvs-webrtc-esp>/esp_port
    git apply /path/to/app_webrtc.patch

## 1. Create a data channel before the offer

The SDK has `create_data_channel` in the peer-connection vtable, has an
implementation of it in `kvs_webrtc`, and calls it from nowhere. The two
examples that ship with the port are media-only, and `streaming_only` gets
its channel because the remote creates one. A data-channel-only device
offering to a browser gets neither: the offer carries no `m=application`
line, so no channel ever opens.

The patch creates one named `bitbang` in `app_webrtc_trigger_offer`, after
`create_session` and before `set_callbacks`, and only when no video or audio
capture is configured -- media builds are untouched.

## 2. Route answers to the session they belong to

`WEBRTC_MESSAGE_TYPE_ANSWER` took `webrtcSessionList[0]` regardless of which
peer sent the answer. The correct session is already resolved a hundred
lines earlier, from a hash of `peer_client_id`; the answer case overwrote it.

With one session at a time index 0 happens to be right, which is why this
hides completely until two peers connect at once. With two, every answer
lands on the oldest session: it gets a stranger's answer, fails ICE on the
12-second timeout and is destroyed, while the session the answer was meant
for waits for one that never comes. Each subsequent connection is then one
behind, so the failure keeps going after the second peer leaves.

Both written up for upstream in ~/bitbang/espressif-kvs-datachannel-issue.md.
