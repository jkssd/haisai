"""Live USB-link / target-detection monitor for yt_ctrl, over SWD.

Reads the firmware's state straight out of RAM, so it works on a running board
without stopping it (HOTPLUG connect: no reset, no interruption of the USB link).

Symbol addresses are taken from MDK-ARM/yt_ctrl/yt_ctrl.map, so the tool keeps
working after the firmware is rebuilt -- just re-run it.

Usage:
    python tools/usb_state.py                # 10 samples, 2 s apart
    python tools/usb_state.py 60 3           # 60 samples, 3 s apart

Requires STM32CubeProgrammer's cube.exe (shipped with the STM32 VS Code
extension) and an attached ST-Link.
"""
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
MAP = os.path.join(HERE, "..", "MDK-ARM", "yt_ctrl", "yt_ctrl.map")

CUBE_CANDIDATES = [
    os.path.expandvars(
        r"%USERPROFILE%\.vscode\extensions"
        r"\stmicroelectronics.stm32cube-ide-core-1.6.0-win32-x64"
        r"\resources\binaries\win32\x86_64\cube.exe"),
]

APPLI = {0: "IDLE", 1: "START", 2: "READY", 3: "DISCONNECT"}


def find_cube():
    for p in CUBE_CANDIDATES:
        if os.path.isfile(p):
            return p
    # fall back to any installed version
    base = os.path.expandvars(r"%USERPROFILE%\.vscode\extensions")
    if os.path.isdir(base):
        for name in sorted(os.listdir(base)):
            if name.startswith("stmicroelectronics.stm32cube-ide-core-"):
                p = os.path.join(base, name, "resources", "binaries",
                                 "win32", "x86_64", "cube.exe")
                if os.path.isfile(p):
                    return p
    raise SystemExit("cube.exe not found (install the STM32 VS Code extension)")


def load_syms():
    """Pick the symbols we care about out of the linker map."""
    want = ("s_rx_armed", "s_dtr_state", "s_link_gen", "s_dtr_fails",
            "s_recoveries", "s_rx_bytes", "s_detected", "uwTick",
            "Appli_state", "g_target_diag")
    found = {}
    with open(MAP, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"\s+(\w+)\s+0x([0-9A-Fa-f]{8})\s+\w+\s+(\d+)", line)
            if not m:
                continue
            name = m.group(1)
            if name in want and name not in found:
                found[name] = (int(m.group(2), 16), int(m.group(3)))
    missing = [w for w in want if w not in found
               and w not in ("s_link_gen",)]   # appears twice; first wins
    if missing:
        raise SystemExit("symbols missing from map: %s" % ", ".join(missing))
    return found


def read_block(cube, addr, n):
    p = subprocess.run(
        [cube, "programmer", "-c", "port=SWD mode=HOTPLUG",
         "-r32", hex(addr), str(n), "-q"],
        capture_output=True, text=True, timeout=60)
    out = (p.stdout or "") + (p.stderr or "")
    bs = {}
    for line in out.splitlines():
        m = re.match(r"\s*0x([0-9A-Fa-f]{8})\s*:\s*(.+)$", line)
        if not m:
            continue
        a = int(m.group(1), 16)
        for i, w in enumerate(m.group(2).split()):
            try:
                v = int(w, 16)
            except ValueError:
                continue
            for k in range(4):
                bs[a + i * 4 + k] = (v >> (8 * k)) & 0xFF
    return bs or None


def value(bs, addr, size):
    v = 0
    for k in range(size):
        b = bs.get(addr + k)
        if b is None:
            return None
        v |= b << (8 * k)
    return v


def hb_fields(bs, addr):
    """Decode g_target_diag: [0]=alive [1..4]=age_ms LE32 [5]=hb count."""
    if bs is None or addr not in bs:
        return None, None
    alive = bs.get(addr)
    age = 0
    for k in range(4):
        b = bs.get(addr + 1 + k)
        if b is None:
            age = None
            break
        age |= b << (8 * k)
    count = bs.get(addr + 5)
    return alive, (age, count)


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    gap = float(sys.argv[2]) if len(sys.argv) > 2 else 2.0
    cube = find_cube()
    syms = load_syms()

    lo = min(a for a, _ in syms.values())
    hi = max(a + s for a, s in syms.values())
    diag_addr = syms["g_target_diag"][0]

    print("appli: 0=IDLE 1=START 2=READY 3=DISCONNECT   "
          "dtr: 0=idle 1=busy 2=done 3=fail")
    print("hb: 1=心跳新鲜(K230 正常) 0=心跳超时(K230 异常，不处理坐标)")
    prev = None
    for i in range(count):
        bs = read_block(cube, lo, hi - lo)
        if bs is None:
            print("[%2d] SWD read failed" % i)
        else:
            d = {n: value(bs, a, s) for n, (a, s) in syms.items()}
            alive, hb = hb_fields(bs, diag_addr)
            age = hb[0] if hb else None
            hbn = hb[1] if hb else None
            note = ""
            if prev:
                if d["s_link_gen"] != prev["s_link_gen"]:
                    note += " LINK-RESYNC"
                if d["s_rx_bytes"] is not None and prev["s_rx_bytes"] is not None:
                    delta = d["s_rx_bytes"] - prev["s_rx_bytes"]
                    if delta:
                        note += " +%dB" % delta
                if d["s_detected"] != prev["s_detected"]:
                    note += " LED-%s" % ("ON" if d["s_detected"] else "OFF")
            print("[%2d] appli=%d(%-10s) gen=%s rx=%-7s recov=%-2s "
                  "hb=%s age=%-6s n=%-3s led=%s%s"
                  % (i, d["Appli_state"], APPLI.get(d["Appli_state"], "?"),
                     d["s_link_gen"], d["s_rx_bytes"], d["s_recoveries"],
                     alive, age, hbn, d["s_detected"], note))
            prev = d
        if i != count - 1:
            time.sleep(gap)


if __name__ == "__main__":
    main()
