"""Decode the firmware's USB + heartbeat diagnostics from the linker map.

Reads g_usb_diag[] and g_target_diag[] plus a few scalars, and prints them with
the field meanings spelled out. Non-intrusive (HOTPLUG connect, no reset).
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MAP = os.path.join(HERE, "..", "MDK-ARM", "yt_ctrl", "yt_ctrl.map")


def find_cube():
    base = os.path.expandvars(r"%USERPROFILE%\.vscode\extensions")
    for name in sorted(os.listdir(base)):
        if name.startswith("stmicroelectronics.stm32cube-ide-core-"):
            p = os.path.join(base, name, "resources", "binaries",
                             "win32", "x86_64", "cube.exe")
            if os.path.isfile(p):
                return p
    raise SystemExit("cube.exe not found")


def syms():
    want = ("g_usb_diag", "g_target_diag", "uwTick", "Appli_state",
            "s_link_gen", "s_rx_bytes", "s_recoveries", "s_detected")
    out = {}
    with open(MAP, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"\s+(\w+)\s+0x([0-9A-Fa-f]{8})\s+\w+\s+(\d+)", line)
            if m and m.group(1) in want and m.group(1) not in out:
                out[m.group(1)] = (int(m.group(2), 16), int(m.group(3)))
    return out


def read(cube, addr, n):
    p = subprocess.run(
        [cube, "programmer", "-c", "port=SWD mode=HOTPLUG",
         "-r32", hex(addr), str(n), "-q"],
        capture_output=True, text=True, timeout=60)
    bs = {}
    for line in ((p.stdout or "") + (p.stderr or "")).splitlines():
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


def get(bs, addr, size):
    v = 0
    for k in range(size):
        b = bs.get(addr + k)
        if b is None:
            return None
        v |= b << (8 * k)
    return v


GSTATE = {0: "IDLE", 1: "WAIT_ATTACH", 2: "DEV_ATTACHED", 3: "DISCONNECTED",
          4: "DETECT_SPEED", 5: "ENUMERATION", 6: "CLASS_REQUEST",
          7: "INPUT", 8: "SET_CONFIG", 9: "SET_WAKEUP", 10: "CHECK_CLASS",
          11: "CLASS", 12: "SUSPENDED", 13: "ABORT"}
APPLI = {0: "IDLE", 1: "START", 2: "READY", 3: "DISCONNECT"}

# 与 pose_webrtc.py 里的 PH_* 常量保持一致
PHASES = {
    0: "未知/未测量",
    1: "取码流 GetStream",
    2: "抓帧 snapshot(chn1)",
    3: "转 image",
    4: "识别 AI (snapshot chn2 + KPU)",
    5: "发帧 (坐标/心跳)",
    6: "画框",
    7: "RGB->YUV + SendFrame",
    8: "刷屏 show_image",
    9: "收尾 (RSSI/reap/统计)",
    10: "其它未计时部分",
}


def main():
    cube = find_cube()
    s = syms()
    usb_a = s["g_usb_diag"][0]
    tgt_a = s["g_target_diag"][0]

    # Symbols live in two far-apart blocks (.data around 0x20000000 and .bss
    # around 0x200002e0), so read each block separately and merge.
    lo = min(a for a, _ in s.values() if a < usb_a)
    hi = max(a + n for a, n in s.values() if a < usb_a)
    bs = read(cube, lo, hi - lo) or {}
    bs2 = read(cube, usb_a, 16) or {}
    bs.update(bs2)
    # g_target_diag is 12 bytes now; make sure it is present regardless of how
    # the linker laid things out this build.
    bs.update(read(cube, tgt_a, 12) or {})
    if not bs:
        print("SWD read failed")
        return

    def b(a):
        return bs.get(a)

    print("=== USB stack (g_usb_diag) ===")
    print("  gState        = %-2s %s" % (b(usb_a), GSTATE.get(b(usb_a), "?")))
    print("  Appli_state   = %-2s %s" % (b(usb_a + 1),
                                        APPLI.get(b(usb_a + 1), "?")))
    print("  is_connected  = %s" % b(usb_a + 2))
    print("  PortEnabled   = %s" % b(usb_a + 3))
    print("  is_disconnect = %s" % b(usb_a + 4))
    print("  recoveries    = %s" % b(usb_a + 6))
    print("  EnumState     = %s" % b(usb_a + 11))
    print("  Control.state = %s" % b(usb_a + 12))
    print("  dev.address   = %s" % b(usb_a + 13))
    print("  class active  = %s" % b(usb_a + 15))

    print("\n=== heartbeat (g_target_diag) ===")
    alive = b(tgt_a)
    age = get(bs, tgt_a + 1, 4)
    cnt = b(tgt_a + 5)
    print("  link_alive    = %s   (1=心跳新鲜)" % alive)
    print("  hb age        = %s ms" % age)
    print("  hb count      = %s" % cnt)

    print("\n=== K230 主循环卡顿（心跳帧带回）===")
    last_gap = get(bs, tgt_a + 6, 2)
    worst_phase = b(tgt_a + 8)
    worst_gap = get(bs, tgt_a + 9, 2)
    stalls = b(tgt_a + 11)
    print("  最近一轮最慢  = %s ms" % last_gap)
    print("  历史最慢      = %s ms   阶段=%s %s"
          % (worst_gap, worst_phase, PHASES.get(worst_phase, "?")))
    print("  >1s 次数      = %s" % stalls)

    print("\n=== scalars ===")
    print("  uwTick        = %s ms" % get(bs, s["uwTick"][0], 4))
    print("  s_link_gen    = %s" % get(bs, s["s_link_gen"][0], 1))
    print("  s_rx_bytes    = %s" % get(bs, s["s_rx_bytes"][0], 4))
    print("  s_recoveries  = %s" % get(bs, s["s_recoveries"][0], 2))
    print("  s_detected    = %s (LED)" % get(bs, s["s_detected"][0], 1))


if __name__ == "__main__":
    main()
