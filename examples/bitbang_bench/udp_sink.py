#!/usr/bin/env python3
"""Receive the device's UDP blast and report what actually arrived.

The device reports what it handed to the socket, which on UDP is not what got
delivered -- the gap is the point. Run this on a host on the same LAN:

    python3 udp_sink.py [port]

Datagrams are bucketed by size, so the device's size sweep shows up without
any coordination. The first four bytes are a sequence number, which is what
loss and reordering are counted from.
"""

import socket
import sys
import time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 9999
IDLE_DONE = 3.0     # seconds of quiet that means the sweep is over


def main():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    s.bind(("0.0.0.0", PORT))
    s.settimeout(1.0)
    print(f"listening on udp/{PORT}, ctrl-c to stop")

    buckets = {}        # size -> [count, bytes, first_ts, last_ts, min_seq, max_seq]
    reordered = 0
    last_seq = -1
    last_rx = None

    while True:
        try:
            data, _ = s.recvfrom(65535)
        except socket.timeout:
            if last_rx and time.monotonic() - last_rx > IDLE_DONE and buckets:
                report(buckets, reordered)
                buckets, reordered, last_seq, last_rx = {}, 0, -1, None
            continue
        except KeyboardInterrupt:
            break

        now = time.monotonic()
        last_rx = now
        n = len(data)
        if n < 4:
            continue
        seq = int.from_bytes(data[:4], "little")
        if seq < last_seq:
            reordered += 1
        last_seq = seq

        b = buckets.get(n)
        if b is None:
            buckets[n] = [1, n, now, now, seq, seq]
        else:
            b[0] += 1
            b[1] += n
            b[3] = now
            b[4] = min(b[4], seq)
            b[5] = max(b[5], seq)

    if buckets:
        report(buckets, reordered)


def report(buckets, reordered):
    print()
    total_rx = total_sent = 0
    for size in sorted(buckets):
        count, nbytes, first, last, lo, hi = buckets[size]
        secs = last - first
        rate = (nbytes / 1024 / secs) if secs > 0 else 0
        pps = (count / secs) if secs > 0 else 0
        sent = hi - lo + 1
        lost = sent - count
        total_rx += count
        total_sent += sent
        print(f"{size:>6} B  {count:>6} pkts  {rate:>6.0f} KB/s  "
              f"{pps:>6.0f} pkt/s  lost {lost} ({100*lost/sent if sent else 0:.1f}%)")
    print(f"totals: {total_rx} received, {total_sent} sent, "
          f"{total_sent - total_rx} lost, {reordered} out of order")


if __name__ == "__main__":
    main()
