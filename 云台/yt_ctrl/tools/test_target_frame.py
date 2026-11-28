# -*- coding: utf-8 -*-
"""Faithful transcription of protocol_target.c (3-segment) for host testing."""
LINE_MAX = 64
N = 3
SRC_B, SRC_F, SRC_C, SRC_N = "B", "F", "C", "N"


def gen(targets, width=640, height=480):
    """K230 side."""
    if not targets:
        return None
    slots = [None, None, None]
    grouped = [t for t in targets if "rel" in t]
    if grouped:
        grps = cluster_groups([t["rel"] for t in grouped])
        ngrp = max(grps) + 1
        for t, gi in zip(grouped, grps):
            size = 1 if ngrp == 1 else (1 - gi if ngrp == 2 else 2 - gi)
            if 0 <= size < N:
                slots[size] = t
    for t in targets:
        if "rel" in t:
            continue
        for i in range(N):
            if slots[i] is None:
                slots[i] = t
                break
    segs = []
    for i in range(N):
        t = slots[i]
        if t is None:
            segs.append("%d,,,N" % i)
        else:
            segs.append("%d,%d,%d,%s" % (
                i, int(max(0, min(width - 1, t["bull"][0]))),
                int(max(0, min(height - 1, t["bull"][1]))),
                t.get("src", "F")))
    body = "P," + "|".join(segs)
    cs = 0
    for c in body:
        cs ^= ord(c)
    return "$%s*%02X" % (body, cs)


def cluster_groups(ratios):
    import math
    n = len(ratios)
    if n <= 1:
        return [0] * n
    idx = sorted(range(n), key=lambda i: ratios[i])
    logs = [math.log(ratios[i] + 1e-6) for i in idx]
    cuts = []
    for i in range(n - 1):
        gap = logs[i + 1] - logs[i]
        mid = (logs[i + 1] + logs[i]) / 2.0
        if gap / (abs(mid) + 1e-6) > 0.12:
            cuts.append((gap / (abs(mid) + 1e-6), i))
    cuts.sort(reverse=True)
    cuts = sorted([c[1] for c in cuts[:2]])
    lab = [0] * n
    for k, c in enumerate(cuts):
        for j in range(c + 1, n):
            lab[j] = k + 1
    out = [0] * n
    for pos, i in enumerate(idx):
        out[i] = lab[pos]
    return out


def parse_uint(s, i):
    v, any_ = 0, False
    while i < len(s) and "0" <= s[i] <= "9":
        v = min(0xFFFF, v * 10 + (ord(s[i]) - 48))
        i += 1
        any_ = True
    return (v if any_ else None), i


def hexval(c):
    if "0" <= c <= "9":
        return ord(c) - 48
    if "A" <= c <= "F":
        return ord(c) - 65 + 10
    if "a" <= c <= "f":
        return ord(c) - 97 + 10
    return 0xFF


def parse_segment(seg):
    """Returns (sz, detected, x, y, src) or None."""
    i = 0
    sz, i = parse_uint(seg, i)
    if sz is None or sz >= N or i >= len(seg) or seg[i] != ",":
        return None
    i += 1
    # x
    has_x = i < len(seg) and seg[i] != ","
    x = 0
    if has_x:
        x, i = parse_uint(seg, i)
        if x is None or i >= len(seg) or seg[i] != ",":
            return None
    if i >= len(seg) or seg[i] != ",":
        return None
    i += 1
    # y
    has_y = i < len(seg) and seg[i] != ","
    y = 0
    if has_y:
        y, i = parse_uint(seg, i)
        if y is None or i >= len(seg) or seg[i] != ",":
            return None
    if i >= len(seg) or seg[i] != ",":
        return None
    i += 1
    src = seg[i] if i < len(seg) else ""
    if src == SRC_N:
        return (sz, 0, 0, 0, SRC_N)
    if src not in (SRC_B, SRC_F, SRC_C):
        return None
    if not (has_x and has_y):
        return None
    return (sz, 1, x, y, src)


def parse(line):
    """STM32 C parser equivalent."""
    if len(line) < 16 or len(line) >= LINE_MAX:
        return None
    if not line.startswith("$P,"):
        return None
    star = line.find("*")
    if star < 0 or star + 2 >= len(line):
        return None
    hi, lo = hexval(line[star + 1]), hexval(line[star + 2])
    if hi == 0xFF or lo == 0xFF:
        return None
    cs = (hi << 4) | lo
    calc = 0
    for k in range(1, star):
        calc ^= ord(line[k])
    if calc != cs:
        return None
    segs = line[3:star].split("|")
    if len(segs) != N:
        return None
    return [parse_segment(s) for s in segs]




def parse_heartbeat(line):
    """Parse '$H,<seq>[,<gap_ms>[,<phase>]]*<CS>' -> (seq, gap, phase) or None.

    Mirrors ParseHeartbeat in C: 1..3 numeric fields, last one flush against '*'.
    """
    if len(line) < 7 or len(line) >= LINE_MAX:
        return None
    if not line.startswith("$H,"):
        return None
    star = line.find("*")
    if star < 0 or star + 2 >= len(line):
        return None
    hi, lo = hexval(line[star + 1]), hexval(line[star + 2])
    if hi == 0xFF or lo == 0xFF:
        return None
    calc = 0
    for k in range(1, star):
        calc ^= ord(line[k])
    if calc != ((hi << 4) | lo):
        return None
    fields = line[3:star].split(",")
    if not (1 <= len(fields) <= 3):
        return None
    for f in fields:
        if not f or not f.isdigit():
            return None
    vals = [int(f) for f in fields] + [0, 0]
    return (vals[0], vals[1], vals[2])


class StreamParser(object):
    """Byte-for-byte equivalent of protocol_target.c (ParseByte + ParseLine).

    Mirrors the '$' resync rule: a '$' always starts a new frame, so whatever
    was buffered before it is discarded. Returns coordinate-frame tuples or the
    HB marker.
    """

    def __init__(self):
        self.buf = ""

    def feed(self, byte):
        if byte in "\r\n":
            line, self.buf = self.buf, ""
            if not line:
                return None
            if line.startswith("$H,"):
                return parse_heartbeat(line)
            return parse(line)
        if byte == "$":
            self.buf = "$"
            return None
        if " " <= byte < "\x7f":
            if len(self.buf) < LINE_MAX - 1:
                self.buf += byte
            else:
                self.buf = ""
        else:
            self.buf = ""
        return None

    def feed_str(self, text):
        """Feed a whole chunk; return everything completed inside it."""
        out = []
        for ch in text:
            r = self.feed(ch)
            if r is not None:
                out.append(r)
        return out

    def feed_frames(self, text):
        """Same as feed_str but only coordinate frames (drop heartbeats)."""
        return [r for r in self.feed_str(text) if not isinstance(r, tuple)]


def main():
    ok = True
    print("=== 3 circles ===")
    line = gen([{"bull": (100, 100), "src": "B", "rel": 0.95},
                {"bull": (320, 240), "src": "B", "rel": 0.66},
                {"bull": (500, 400), "src": "B", "rel": 0.42}])
    print("frame:", line)
    r = parse(line)
    print("parsed:", r)
    good = r == [(0, 1, 100, 100, "B"), (1, 1, 320, 240, "B"),
                 (2, 1, 500, 400, "B")]
    ok &= good
    print("  ", "OK" if good else "FAIL")

    print("\n=== 1 circle (defaults to medium) ===")
    line = gen([{"bull": (320, 240), "src": "B", "rel": 0.66}])
    print("frame:", line)
    r = parse(line)
    print("parsed:", r)
    good = r == [(0, 0, 0, 0, "N"), (1, 1, 320, 240, "B"),
                 (2, 0, 0, 0, "N")]
    ok &= good
    print("  ", "OK" if good else "FAIL")

    print("\n=== 2 circles ===")
    line = gen([{"bull": (100, 100), "src": "C", "rel": 0.95},
                {"bull": (500, 400), "src": "F", "rel": 0.42}])
    print("frame:", line)
    r = parse(line)
    print("parsed:", r)
    good = r == [(0, 1, 100, 100, "C"), (1, 1, 500, 400, "F"),
                 (2, 0, 0, 0, "N")]
    ok &= good
    print("  ", "OK" if good else "FAIL")

    print("\n=== bad frames ===")
    bad = ["$P,0,,,N|1,,,N|2,,,N*00", "$P,0,1,1,B|1,,,N*00",
           "$TGT,320,240,1,B*33", "$P,0,100,100,B|1,,,N|2,3,4,N*00", ""]
    for b in bad:
        r = parse(b)
        good = r is None
        ok &= good
        print("  %-40s %s" % (repr(b)[:40], "OK" if good else "FAIL"))

    # --- stream-level tests: the K230 resets mid-frame and spits boot text ---
    print("\n=== resync on '$' (K230 reboot) ===")
    frame = gen([{"bull": (320, 240), "src": "B", "rel": 0.66}])
    expect = [(0, 0, 0, 0, "N"), (1, 1, 320, 240, "B"), (2, 0, 0, 0, "N")]

    cases = [
        ("clean frame", frame + "\r\n"),
        # K230 died half way through a frame, then booted and sent a good one
        ("truncated then good", "$P,0,320,24" + frame + "\r\n"),
        # boot banner glued straight onto a partial old frame
        ("banner between", "$P,0,32" + "CanMV K230 boot ok\r\n" + frame + "\r\n"),
        # boot banner before the frame, no newline in between
        ("banner prefix", "MPY: soft reboot" + frame + "\r\n"),
        # garbage that itself contains a rejected header
        ("old header", "$P,0,1,1,B*00\r\n" + frame + "\r\n"),
    ]
    for name, stream in cases:
        p = StreamParser()
        got = p.feed_frames(stream)
        good = got and got[-1] == expect
        ok &= bool(good)
        print("  %-22s frames=%-2d last=%s" % (name, len(got), "OK" if good else "FAIL"))

    print("\n=== no frame when nothing detected ===")
    p = StreamParser()
    got = p.feed_str("CanMV boot\r\nNet: link down\r\n")
    good = (len(got) == 0)
    ok &= good
    print("  %-22s frames=%d %s" % ("pure boot noise", len(got), "OK" if good else "FAIL"))

    # --- heartbeat frame ($H,<seq>) --------------------------------------
    print("\n=== heartbeat frames ===")

    def hb(seq):
        body = "H,%d" % (seq % 100)
        c = 0
        for x in body:
            c ^= ord(x)
        return "$%s*%02X" % (body, c)

    for seq in (0, 1, 9, 99):
        line = hb(seq)
        good = parse_heartbeat(line) is not None
        ok &= good
        print("  %-22s %-12s %s" % ("hb seq=%d" % seq, line, "OK" if good else "FAIL"))

    bad_hb = [
        "$H,0*00",        # 校验错
        "$H,*54",         # 没有数字
        "$H,1x*00",       # 载荷含非数字
        "$H*4B",          # 缺逗号/太短
        hb(1)[:-1],       # 截断
    ]
    for b in bad_hb:
        good = parse_heartbeat(b) is None
        ok &= good
        print("  %-22s %-12s %s" % ("reject", repr(b)[:12], "OK" if good else "FAIL"))

    print("\n=== heartbeat + coordinates interleaved ===")
    stream = (hb(1) + "\r\n" + hb(2) + "\r\n"
              + frame + "\r\n" + hb(3) + "\r\n" + frame + "\r\n")
    p = StreamParser()
    all_msgs = p.feed_str(stream)
    n_hb = sum(1 for m in all_msgs if isinstance(m, tuple))
    frames = [m for m in all_msgs if not isinstance(m, tuple)]
    good = (n_hb == 3) and (len(frames) == 2) and (frames[-1] == expect)
    ok &= good
    print("  heartbeats=%d frames=%d %s"
          % (n_hb, len(frames), "OK" if good else "FAIL"))

    # 心跳永远不能污染坐标解析：全心跳流不应产出任何坐标帧
    p = StreamParser()
    only_hb = p.feed_frames(hb(0) + "\r\n" + hb(1) + "\r\n" + hb(2) + "\r\n")
    good = (len(only_hb) == 0)
    ok &= good
    print("  %-22s frames=%d %s" % ("heartbeat-only stream", len(only_hb),
                                    "OK" if good else "FAIL"))

    print("\nAll pass" if ok else "\nFAILURES")


if __name__ == "__main__":
    main()
