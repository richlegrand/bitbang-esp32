#pragma once

/* Configure the data channel and take over SWSP streams. Call before
 * app_webrtc_init: the channel's delivery settings have to be declared
 * before the offer is built. */
void bitbang_bench_start(void);

/* Record the handle when a channel opens. Called for every channel; the
 * benchmark only keeps the one it sends on. */
