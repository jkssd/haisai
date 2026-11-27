# -*- coding: utf-8 -*-
"""
PC 端靶心坐标模拟发送器（用上位机代替 K230）

协议：$P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\\n
  仅在识别到时发送，未识别到的段写 <sz>,,,N
  sz  : 0=大圆 1=中圆 2=小圆
  x/y : 靶心像素坐标
  src : B=框+圆, F=仅框, C=仅圆, N=未识别到
  CS  : '$' 后到 '*' 前所有字符的逐字节异或（2 位大写 HEX）

依赖： pyserial   (pip install pyserial)

用法：
  python pc_target_sender.py --list
  python pc_target_sender.py COM19                  # auto：3s 发送 / 1s 静默
  python pc_target_sender.py COM19 --mode hit       # 一直发坐标
  python pc_target_sender.py COM19 --mode silent    # 一直不发（测 LED 灭）
"""
import argparse
import sys
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    print("Need pyserial: pip install pyserial")
    sys.exit(1)


N = 3
SEG_ORDER = (0, 1, 2)   # 0=大 1=中 2=小


def build_line(x, y, src, size=1):
    """Build a 3-segment frame with `size` filled and the others marked N."""
    segs = []
    for i in SEG_ORDER:
        if i == size and src != "N":
            segs.append("%d,%d,%d,%s" % (i, int(x), int(y), src))
        else:
            segs.append("%d,,,N" % i)
    body = "P," + "|".join(segs)
    chk = 0
    for c in body:
        chk ^= ord(c)
    return "$%s*%02X" % (body, chk)


def verify_line(line):
    if not line.startswith("$P,") or "*" not in line:
        return None
    star = line.index("*")
    calc = 0
    for ch in line[1:star]:
        calc ^= ord(ch)
    try:
        given = int(line[star + 1:star + 3], 16)
    except ValueError:
        return None
    if calc != given:
        return None
    segs = line[3:star].split("|")
    if len(segs) != N:
        return None
    out = []
    for seg in segs:
        f = seg.split(",")
        if len(f) != 4:
            return None
        try:
            sz = int(f[0])
        except ValueError:
            return None
        if f[3] == "N":
            out.append((sz, None, None, "N"))
        else:
            try:
                out.append((sz, int(f[1]), int(f[2]), f[3]))
            except ValueError:
                return None
    return out


def list_ports_cmd():
    print("Ports:")
    for p in list_ports.comports():
        print("  %-8s %-40s [VID:PID=%04X:%04X]" %
              (p.device, p.description, p.vid or 0, p.pid or 0))


def main():
    ap = argparse.ArgumentParser(description="K230 target sender (ASCII protocol)")
    ap.add_argument("port", nargs="?")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--mode", choices=["auto", "hit", "silent"], default="auto")
    ap.add_argument("--interval", type=float, default=0.1)
    ap.add_argument("--x", type=int, default=320)
    ap.add_argument("--y", type=int, default=240)
    ap.add_argument("--size", type=int, default=1, choices=[0, 1, 2],
                    help="0=big 1=medium 2=small (default medium)")
    args = ap.parse_args()

    if args.list or not args.port:
        list_ports_cmd()
        if not args.port:
            return

    ser = serial.Serial(args.port, args.baud, timeout=0.1)
    print("Open %s @ %d" % (args.port, args.baud))
    line = build_line(args.x, args.y, "B", args.size)
    print("Frame:", line)
    print("       parsed:", verify_line(line))
    print("Modes: hit=LED on, silent=LED off, auto=alternate 3s/1s")

    def send():
        ser.write((line + "\r\n").encode("ascii"))

    try:
        if args.mode == "hit":
            while True:
                send()
                time.sleep(args.interval)
        elif args.mode == "silent":
            print("Silent: no frames sent (LED should be OFF)")
            while True:
                time.sleep(1.0)
        else:
            t0 = time.time()
            sending = True
            while True:
                if sending:
                    send()
                el = time.time() - t0
                if sending and el > 3.0:
                    sending, t0 = False, time.time()
                    print("-> silent (LED OFF)")
                elif not sending and el > 1.0:
                    sending, t0 = True, time.time()
                    print("-> sending (LED ON)")
                time.sleep(args.interval)
    except KeyboardInterrupt:
        print("\nStopped")
    finally:
        ser.close()


if __name__ == "__main__":
    main()
