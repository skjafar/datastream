#!/usr/bin/env python3
"""Test client for the datastream stream feature (UDP, docs/stream-protocol.md).

Commands:
  describe [SOURCE]          list the sources, or the channels of one source
  status                     subscribers, source states and counters
  lease SOURCE [MS]          subscribe with a lease of MS ms (default 1000) and send no RENEW;
                             report when the data stopped and whether the board dropped the stream
  probe SOURCE [MASK]        subscribe once, print the reply, then unsubscribe
                             (from a second host while a stream runs: FULL)
  stream SOURCE [options]    subscribe, renew the lease, receive and check the data

The stream command checks each packet: sequence jumps (packets lost on the
network or dropped at the board), gap_frames (frames lost on the board), and
the continuity of first_index. It prints one report line each second and a
summary at the end. With --require-clean the exit code is 1 when anything
was lost.

Examples:
  test_stream.py 10.1.22.208 describe
  test_stream.py 10.1.22.208 describe 1
  test_stream.py 10.1.22.208 stream 1 --seconds 600 --require-clean
  test_stream.py 10.1.22.208 stream 1 --mask 0x0F --decimation 48 --mode mean --csv adc.csv --eng
"""

import argparse
import csv
import json
import socket
import struct
import sys
import time

MAGIC = 0x54535344          # "DSST"
VERSION = 1
REPLY = 0x80
K_DESCRIBE, K_SUBSCRIBE, K_RENEW, K_UNSUBSCRIBE, K_STATUS, K_DATA = 1, 2, 3, 4, 5, 16
STATUS_NAMES = {0: "OK", 1: "BAD_SOURCE", 2: "BAD_MASK", 3: "FULL", 4: "BAD_VERSION",
                5: "NOT_SUBSCRIBED", 6: "BAD_DECIMATION", 7: "BAD_REQUEST"}
TYPE_NAMES = {2: "I32", 3: "F32", 4: "U32"}
STATE_NAMES = {0: "RUNNING", 1: "FROZEN", 2: "STOPPED"}
FLAG_DESCRIPTOR, FLAG_FROZEN = 1, 2
HDR = struct.Struct("<IBBH")
DATA_HDR = struct.Struct("<BBHIHHIQI")        # after the common header (28 bytes)
SRC_ENTRY = struct.Struct("<BBBBf16s")
CH_ENTRY = struct.Struct("<12s8sB3xff")
STATUS_ENTRY = struct.Struct("<BBHIIII")


def cstr(b):
    return b.split(b"\0", 1)[0].decode(errors="replace")


class StreamClient:
    def __init__(self, board, port, timeout=0.5, rcvbuf=4 << 20):
        self.addr = (board, port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.sock.bind(("", 0))
        self.timeout = timeout

    def request(self, kind, body=b"", tries=3):
        """Send a control request and return the body of its reply (data packets are skipped)."""
        msg = HDR.pack(MAGIC, VERSION, kind, 0) + body
        for _ in range(tries):
            self.sock.sendto(msg, self.addr)
            end = time.monotonic() + self.timeout
            while time.monotonic() < end:
                self.sock.settimeout(max(0.01, end - time.monotonic()))
                try:
                    data, _ = self.sock.recvfrom(2048)
                except socket.timeout:
                    break
                if len(data) >= 8:
                    magic, _, k, _ = HDR.unpack_from(data)
                    if magic == MAGIC and k == (kind | REPLY):
                        return data[8:]
        raise TimeoutError("no reply to kind %d from %s:%d" % (kind, *self.addr))

    def describe(self, source=0):
        b = self.request(K_DESCRIBE, bytes([source]))
        status = b[0]
        if status != 0:
            return {"status": STATUS_NAMES.get(status, status)}
        if source == 0:
            n = b[1]
            out = []
            for i in range(n):
                sid, ch, ver, st, rate, name = SRC_ENTRY.unpack_from(b, 4 + i * SRC_ENTRY.size)
                out.append({"id": sid, "name": cstr(name), "channels": ch, "rate_hz": rate,
                            "descriptor_version": ver, "state": STATE_NAMES.get(st, st)})
            return {"status": "OK", "sources": out}
        sid, ch, ver, st, rate, name = SRC_ENTRY.unpack_from(b, 4)
        chans = []
        for i in range(ch):
            n, u, t, sc, off = CH_ENTRY.unpack_from(b, 4 + SRC_ENTRY.size + i * CH_ENTRY.size)
            chans.append({"name": cstr(n), "unit": cstr(u), "type": TYPE_NAMES.get(t, t), "scale": sc, "offset": off})
        return {"status": "OK", "id": sid, "name": cstr(name), "channels": ch, "rate_hz": rate,
                "descriptor_version": ver, "state": STATE_NAMES.get(st, st), "channel": chans}

    def status(self):
        b = self.request(K_STATUS)
        out = {"status": STATUS_NAMES.get(b[0], b[0]), "subscribed": b[1], "sources": []}
        for i in range(b[2]):
            sid, st, _, fr, fg, ps, pd = STATUS_ENTRY.unpack_from(b, 4 + i * STATUS_ENTRY.size)
            out["sources"].append({"id": sid, "state": STATE_NAMES.get(st, st), "frames_read": fr,
                                   "frames_gap": fg, "packets_sent": ps, "packets_dropped_tx": pd})
        return out

    def subscribe(self, source, mask, decimation=1, mode=0, lease_ms=0):
        b = self.request(K_SUBSCRIBE, struct.pack("<BBHIHH", source, mode, decimation, mask, lease_ms, 0))
        status, _, lease, m, dec, maxf = struct.unpack_from("<BBHIHH", b)
        return {"status": STATUS_NAMES.get(status, status), "lease_ms": lease,
                "mask": m, "decimation": dec & 0x7FFF, "mode": dec >> 15, "max_frames": maxf}

    def renew(self):
        """Send RENEW without a wait for the reply (the stream loop reads it)."""
        self.sock.sendto(HDR.pack(MAGIC, VERSION, K_RENEW, 0), self.addr)

    def unsubscribe(self):
        b = self.request(K_UNSUBSCRIBE)
        return STATUS_NAMES.get(b[0], b[0])


def decode_frames(payload, nframes, types):
    """Return the frames of a data packet as lists of numbers (one list for each frame)."""
    fmt = "<" + "".join({"I32": "i", "F32": "f", "U32": "I"}[t] for t in types)
    st = struct.Struct(fmt)
    return [st.unpack_from(payload, i * st.size) for i in range(nframes)]


def run_stream(c, args):
    desc = c.describe(args.source)
    if desc["status"] != "OK":
        print("DESCRIBE:", desc["status"])
        return 2
    mask = args.mask if args.mask is not None else (1 << desc["channels"]) - 1
    mode = 1 if args.mode == "mean" else 0
    sub = c.subscribe(args.source, mask, args.decimation, mode, args.lease)
    print("SUBSCRIBE:", json.dumps(sub))
    if sub["status"] != "OK":
        return 2
    sel = [i for i in range(desc["channels"]) if mask & (1 << i)]
    types = [desc["channel"][i]["type"] for i in sel]
    if mode == 1:
        types = ["U32" if t == "U32" else "F32" for t in types]
    scale = [desc["channel"][i]["scale"] for i in sel]
    offset = [desc["channel"][i]["offset"] for i in sel]

    out = open(args.out, "wb") if args.out else None
    cw = None
    if args.csv:
        cf = open(args.csv, "w", newline="")
        cw = csv.writer(cf)
        cw.writerow(["index"] + [desc["channel"][i]["name"] for i in sel])

    tot = {"packets": 0, "frames": 0, "seq_lost": 0, "gap_frames": 0, "index_errors": 0,
           "descriptor_changes": 0, "frozen_packets": 0, "bad_packets": 0}
    exp_seq = exp_index = None
    t0 = time.monotonic()
    next_renew = t0 + sub["lease_ms"] / 3000.0
    next_report = t0 + 1.0
    sec = {"packets": 0, "frames": 0}
    first_index = last_index = None
    c.sock.settimeout(0.05)
    try:
        while time.monotonic() - t0 < args.seconds:
            now = time.monotonic()
            if now >= next_renew:
                c.renew()
                next_renew = now + sub["lease_ms"] / 3000.0
            if now >= next_report:
                el = now - t0
                print("t=%5.0f s  pkts/s %5d  frames/s %7d  lost pkts %d  gap frames %d  index errors %d" %
                      (el, sec["packets"], sec["frames"] * args.decimation, tot["seq_lost"], tot["gap_frames"], tot["index_errors"]),
                      flush=True)
                sec = {"packets": 0, "frames": 0}
                next_report += 1.0
            try:
                data, _ = c.sock.recvfrom(2048)
            except socket.timeout:
                continue
            if len(data) < 36:
                continue
            magic, ver, kind, flags = HDR.unpack_from(data)
            if magic != MAGIC or kind != K_DATA:
                continue                                    # a RENEW reply, or not ours
            source_id, dver, _, m, dec, nf, seq, fidx, gap = DATA_HDR.unpack_from(data, 8)
            if source_id != args.source or len(data) != 36 + nf * len(sel) * 4:
                tot["bad_packets"] += 1
                continue
            if out:
                out.write(struct.pack("<H", len(data)) + data)
            # Loss checks: the sequence, the frames lost on the board, the index.
            direct = exp_seq is not None and seq == exp_seq     # no packet lost before this one
            if exp_seq is not None and seq != exp_seq:
                tot["seq_lost"] += (seq - exp_seq) & 0xFFFFFFFF
            exp_seq = (seq + 1) & 0xFFFFFFFF
            tot["gap_frames"] += gap
            # The index must continue the previous packet. After a gap it is exact
            # only with decimation 1 (the board starts a new group after a gap).
            if direct and exp_index is not None:
                if (gap == 0 and fidx != exp_index) or (gap > 0 and (dec & 0x7FFF) == 1 and fidx != exp_index + gap):
                    tot["index_errors"] += 1
            exp_index = fidx + nf * (dec & 0x7FFF)
            if flags & FLAG_DESCRIPTOR:
                tot["descriptor_changes"] += 1
            if flags & FLAG_FROZEN:
                tot["frozen_packets"] += 1
            if first_index is None:
                first_index = fidx
            last_index = exp_index
            tot["packets"] += 1
            tot["frames"] += nf
            sec["packets"] += 1
            sec["frames"] += nf
            if cw:
                d = dec & 0x7FFF
                for k, fr in enumerate(decode_frames(data[36:], nf, types)):
                    vals = [v * s + o for v, s, o in zip(fr, scale, offset)] if args.eng else list(fr)
                    cw.writerow([fidx + k * d] + vals)
    except KeyboardInterrupt:
        pass
    el = time.monotonic() - t0
    try:
        c.sock.settimeout(None)
        print("UNSUBSCRIBE:", c.unsubscribe())
    except TimeoutError as e:
        print("UNSUBSCRIBE:", e)
    if out:
        out.close()
    if cw:
        cf.close()
    span = (last_index - first_index) if first_index is not None else 0
    tot.update({"seconds": round(el, 1), "index_span": span,
                "frame_rate_hz": round(span / el, 1) if el > 0 else 0,
                "nominal_rate_hz": desc["rate_hz"]})
    clean = tot["seq_lost"] == 0 and tot["gap_frames"] == 0 and tot["index_errors"] == 0 and tot["bad_packets"] == 0
    print("SUMMARY:", json.dumps(tot), "CLEAN" if clean else "LOSS")
    return 1 if (args.require_clean and not clean) else 0


def run_lease(c, args):
    """Subscribe with a short lease and no RENEW: the board must stop the stream by itself."""
    r = c.subscribe(args.source, 1, 1, 0, args.ms)
    print("SUBSCRIBE:", json.dumps(r))
    if r["status"] != "OK":
        return 2
    t0 = time.monotonic()
    last, n = None, 0
    c.sock.settimeout(0.05)
    while time.monotonic() - t0 < args.ms / 1000.0 + 2.0:
        try:
            d, _ = c.sock.recvfrom(2048)
        except socket.timeout:
            continue
        if len(d) >= 8 and HDR.unpack_from(d)[2] == K_DATA:
            last, n = time.monotonic() - t0, n + 1
    q = StreamClient(*c.addr)                    # a second socket: STATUS from any address
    sub = q.status()["subscribed"]
    ok = last is not None and last <= r["lease_ms"] / 1000.0 + 1.0 and sub == 0
    print("LEASE: %d packets, last at %.3f s, subscribed after %d" % (n, last or -1, sub), "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("board")
    ap.add_argument("--port", type=int, default=2012)
    sp = ap.add_subparsers(dest="cmd", required=True)
    d = sp.add_parser("describe")
    d.add_argument("source", type=int, nargs="?", default=0)
    sp.add_parser("status")
    le = sp.add_parser("lease")
    le.add_argument("source", type=int)
    le.add_argument("ms", type=int, nargs="?", default=1000)
    p = sp.add_parser("probe")
    p.add_argument("source", type=int)
    p.add_argument("mask", type=lambda x: int(x, 0), nargs="?", default=1)
    s = sp.add_parser("stream")
    s.add_argument("source", type=int)
    s.add_argument("--mask", type=lambda x: int(x, 0), default=None, help="channel mask (default: all)")
    s.add_argument("--decimation", type=int, default=1)
    s.add_argument("--mode", choices=["pick", "mean"], default="pick")
    s.add_argument("--lease", type=int, default=0, help="lease in ms (0: board default)")
    s.add_argument("--seconds", type=float, default=10.0)
    s.add_argument("--out", help="record the raw data packets (u16 length + packet)")
    s.add_argument("--csv", help="write one line for each frame")
    s.add_argument("--eng", action="store_true", help="CSV in engineering values (raw * scale + offset)")
    s.add_argument("--require-clean", action="store_true", help="exit code 1 if anything was lost")
    args = ap.parse_args()

    c = StreamClient(args.board, args.port)
    try:
        if args.cmd == "describe":
            print(json.dumps(c.describe(args.source), indent=2))
        elif args.cmd == "status":
            print(json.dumps(c.status(), indent=2))
        elif args.cmd == "lease":
            return run_lease(c, args)
        elif args.cmd == "probe":
            r = c.subscribe(args.source, args.mask)
            print("SUBSCRIBE:", json.dumps(r))
            if r["status"] == "OK":
                print("UNSUBSCRIBE:", c.unsubscribe())
        else:
            return run_stream(c, args)
    except TimeoutError as e:
        print(e)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
