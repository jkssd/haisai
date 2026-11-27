# -*- coding: utf-8 -*-
"""
K230 -> PC -> STM32 target-frame bridge.

The K230 sends 3-segment "$P,..." lines on its USB-CDC (COM5).
STM32 listens on its own USB-CDC COM port.
This bridge forwards only valid "$P," lines and drops everything else.

Protocol: $P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>
  sz   : 0=big 1=medium 2=small
  x/y  : bullseye pixel coords (empty when not detected)
  src  : B/F/C/N
  CS   : XOR of all chars between '$' and '*' (2-digit uppercase HEX)

Usage:
  python k230_to_stm32_bridge.py --list
  python k230_to_stm32_bridge.py COM5 COM19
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

PREFIX = "$P,"
MAX_LINE = 64


def list_ports_cmd():
    print("Ports:")
    for p in list_ports.comports():
        print("  %-8s %-40s [VID:PID=%04X:%04X]" %
              (p.device, p.description, p.vid or 0, p.pid or 0))


def verify_line(line):
    """Validate a 3-segment $P frame; return list of segments or None."""
    if not line.startswith(PREFIX) or "*" not in line:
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
    if len(segs) != 3:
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


def main():
    ap = argparse.ArgumentParser(description="K230->STM32 bridge (ASCII)")
    ap.add_argument("k230_port", nargs="?")
    ap.add_argument("stm32_port", nargs="?")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    if args.list or not (args.k230_port and args.stm32_port):
        list_ports_cmd()
        if not (args.k230_port and args.stm32_port):
            return

    k230 = serial.Serial(args.k230_port, args.baud, timeout=0.05)
    stm32 = serial.Serial(args.stm32_port, args.baud, timeout=0.05)
    print("Bridge: %s (K230) -> %s (STM32)" % (args.k230_port, args.stm32_port))
    print("Forwarding only valid '$P,...' lines")

    buf = b""
    n_ok = 0
    try:
        while True:
            chunk = k230.read(512)
            if chunk:
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    if len(buf) > MAX_LINE * 4:
                        buf = b""
                    line = raw.decode("ascii", "ignore").strip("\r\n ")
                    if not line.startswith(PREFIX):
                        continue
                    v = verify_line(line)
                    if not v:
                        print("[BAD] %s" % line[:60])
                        continue
                    stm32.write((line + "\r\n").encode("ascii"))
                    n_ok += 1
                    desc = " ".join(
                        ("%d:%s" % (s[0], "off" if s[3] == "N"
                                    else "%d,%d,%s" % (s[1], s[2], s[3])))
                        for s in v)
                    print("[%d] %-42s %s" % (n_ok, line[:42], desc))
            else:
                time.sleep(0.005)
    except KeyboardInterrupt:
        print("\nStopped: %d frames forwarded" % n_ok)
    finally:
        k230.close()
        stm32.close()


if __name__ == "__main__":
    main()
