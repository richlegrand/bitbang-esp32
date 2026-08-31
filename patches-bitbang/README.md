# Local patches to the vendored SDK

`app_webrtc.c.orig` is the file as it came from `beta-reference-esp-port`.
The patch is applied in the working tree already; the copy is here so the
change can be reproduced against a fresh checkout, or dropped when upstream
takes it.

## 0001-create-data-channel-before-offer

The SDK has `create_data_channel` in the peer-connection vtable, has an
implementation of it in `kvs_webrtc`, and calls it from nowhere. The two
examples that ship with the port are media-only, and `streaming_only` gets
its channel because the remote creates one. A data-channel-only device
offering to a browser gets neither: the offer carries no `m=application`
line, so no channel ever opens.

The patch creates one named `bitbang` in `app_webrtc_trigger_offer`, after
`create_session` and before `set_callbacks`, and only when no video or audio
capture is configured -- media builds are untouched.

Written up for upstream in ~/bitbang/espressif-kvs-datachannel-issue.md.
