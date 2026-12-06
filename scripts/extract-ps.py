#!/usr/bin/env python3
"""Extract the SPS/PPS pair from an Annex-B H.264 stream.

TVA_VA_PS_FILE accepts a whole stream when its parameter sets fall inside the
driver's 1 MiB read window.  When they do not, the driver cannot reach them and
reports ps_nal_truncated; this tool produces the small file that works in that
case.

    scripts/extract-ps.py testdata/h264_baseline.h264 /tmp/ps.bin
    TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/ps.bin ffmpeg ...

NAL payloads are copied byte for byte - nothing is rewritten, merged or
synthesised.  A stream with no SPS, no PPS, or two different definitions of
either is an error, not something to guess about.
"""
import sys

MAX_IN = 64 << 20          # refuse absurd inputs rather than read forever


def nals(buf):
    """Yield (nal_type, payload, start_code_len) for every Annex-B NAL."""
    i, n = 0, len(buf)
    while i + 3 <= n:
        if buf[i] == 0 and buf[i+1] == 0 and buf[i+2] == 1:
            sc = 3
        elif i + 4 <= n and buf[i:i+4] == b"\0\0\0\1":
            sc = 4
        else:
            i += 1
            continue
        h = i + sc
        if h >= n:
            return
        e = h + 1
        while e + 3 <= n:
            if buf[e] == 0 and buf[e+1] == 0 and (
                    buf[e+2] == 1 or (e + 4 <= n and buf[e+2] == 0 and buf[e+3] == 1)):
                break
            e += 1
        if e + 3 > n:
            e = n
        if e > h:
            yield (buf[h] & 0x1F, buf[h:e], sc)
        i = e


def unepb(b):
    """Strip emulation-prevention bytes so the RBSP can be bit-read."""
    out, zeros = bytearray(), 0
    for x in b:
        if zeros >= 2 and x == 3:
            zeros = 0
            continue
        out.append(x)
        zeros = zeros + 1 if x == 0 else 0
    return bytes(out)


class BR:
    def __init__(self, b):
        self.b = b
        self.bit = 0

    def u(self, n):
        v = 0
        for _ in range(n):
            if self.bit // 8 >= len(self.b):
                raise ValueError("truncated")
            v = (v << 1) | ((self.b[self.bit // 8] >> (7 - self.bit % 8)) & 1)
            self.bit += 1
        return v

    def ue(self):
        z = 0
        while True:
            if self.u(1):
                break
            z += 1
            if z > 31:
                raise ValueError("exp-golomb overflow")
        return (1 << z) - 1 + self.u(z)


def sps_id(nal):
    r = BR(unepb(nal[1:]))
    r.u(8), r.u(8), r.u(8)
    return r.ue()


def pps_ids(nal):
    r = BR(unepb(nal[1:]))
    return r.ue(), r.ue()


def main(argv):
    if len(argv) != 3:
        print("usage: extract-ps.py <input.h264> <output-ps.bin>", file=sys.stderr)
        return 2

    with open(argv[1], "rb") as f:
        buf = f.read(MAX_IN + 1)
    if len(buf) > MAX_IN:
        print(f"error: input larger than {MAX_IN} bytes", file=sys.stderr)
        return 1
    if not buf:
        print("error: input is empty", file=sys.stderr)
        return 1

    sps = pps = None
    sps_id_v = pps_ref = None

    for t, payload, _sc in nals(buf):
        if t == 7:
            try:
                i = sps_id(payload)
            except ValueError as e:
                print(f"error: SPS does not parse ({e})", file=sys.stderr)
                return 1
            if sps is not None:
                if payload == sps:
                    continue
                print("error: two different SPS definitions", file=sys.stderr)
                return 1
            sps, sps_id_v = payload, i
        elif t == 8:
            try:
                pi, si = pps_ids(payload)
            except ValueError as e:
                print(f"error: PPS does not parse ({e})", file=sys.stderr)
                return 1
            if pps is not None:
                if payload == pps:
                    continue
                print("error: two different PPS definitions", file=sys.stderr)
                return 1
            pps, pps_ref = payload, si

    if sps is None:
        print("error: no SPS in the stream", file=sys.stderr)
        return 1
    if pps is None:
        print("error: no PPS in the stream", file=sys.stderr)
        return 1
    if pps_ref != sps_id_v:
        print(f"error: PPS references SPS {pps_ref}, stream has SPS {sps_id_v}",
              file=sys.stderr)
        return 1

    out = b"\0\0\0\1" + sps + b"\0\0\0\1" + pps
    with open(argv[2], "wb") as f:
        f.write(out)
    print(f"wrote {len(out)} bytes: SPS {len(sps)}B + PPS {len(pps)}B", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
