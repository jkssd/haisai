# -*- coding: utf-8 -*-
"""K230 脱机三合一：YOLO 靶心识别 + TFT 本地显示 + WebRTC WebRTC stream。

关键点（踩过的坑）：
  * `Display.init(..., to_ide=True)` 会和 VENC 抢资源，导致 snapshot 阻塞 ——
    必须用 `to_ide=False`，否则取帧循环直接卡死；
  * 不要用 `MediaManager.link` 把 VENC 绑到传感器，那样多通道 snapshot 会被饿死；
    改用 `snapshot(chn=0, dump_frame=True)` + `encoder.SendFrame()` 手动喂帧；
  * 三个通道分辨率必须一致（都是 640x480），否则传感器侧会出问题。

通道分配：
  chn0 YUV420SP  -> 编码器（WebRTC 推流）
  chn1 RGB565    -> 画检测结果 + 显示到 TFT
  chn2 RGBP888   -> AI 推理输入
"""
import os
import sys
import time

sys.path.insert(0, "/sdcard")

import nncase_runtime as nn
import network
import ulab.numpy as np
import uctypes

from media.sensor import *
from media.display import *
from media.media import *
from media.vencoder import *
from libs.AI2D import Ai2d

import webrtc
import webrtc_stream as ws
from nonai2d import CSC

CFG = ws.CFG

KMODEL = CFG.get("kmodel") or "/sdcard/kmodel/target_pose_v12_448_int8.kmodel"
# 采集/显示/编码统一用同一个分辨率（画框和编码共用同一帧）。
# 低分辨率能显著降低带宽和 CPU 开销，是 2.4G 链路卡顿时最有效的手段。
W = int(CFG.get("width") or 640)
H = int(CFG.get("height") or 480)
W = W // 16 * 16
H = H // 16 * 16
IN = 448
NCLS, NKPT = 2, 7
CONF_BOX, CONF_CIRCLE = 0.25, 0.18
NMS_IOU = 0.55
MAX_CAND = 40
MAX_DET = 12
MIN_HITS, MAX_MISSES = 3, 2
CIRCLE_W = 0.8
# AI 各阶段累计（纳秒），每统计周期清零；n = 跑了多少次
AI_T = {"ai2d": 0, "kpu": 0, "numpy": 0, "nms": 0, "n": 0}
BIT_RATE = int(CFG.get("bit_rate") or 1000)

# 识别框刷新频率（Hz）。用「时间节拍」控制，而不是「每 N 帧」——
# 帧间隔本来就会抖，按帧数算出来的 Hz 会跟着飘（28.5fps÷2 = 14.3Hz 而不是 15）。
# 板端实测 kpu≈36ms，所以 AI 频率和帧率此消彼长：
#   16Hz -> 约 26fps     14Hz -> 约 28fps     11Hz -> 约 34fps
AI_HZ = int(CFG.get("ai_hz") or 16)
if AI_HZ < 1:
    AI_HZ = 1
elif AI_HZ > 30:
    AI_HZ = 30
AI_GAP_MS = max(1, 1000 // AI_HZ)

# 主循环末尾要不要「补齐到固定帧间隔」。
# 老代码固定补到 gap_for(fps)=33ms，本意是让节奏均匀；
# 但实测非 AI 的那几轮只干 19ms 的活，却被硬睡 14ms —— 白扔 1/4 的 CPU。
# 现在默认 0（不补），让循环跑满；真要均匀节奏可以设成 33 之类。
LOOP_PAD_MS = int(CFG.get("loop_pad_ms") or 0)
GOP = int(CFG.get("gop") or 30)
# 码率硬上限。CBR 在复杂场景会超发，2.4G 上一超发就拥塞丢包 -> 花屏。
# 0 = 不限制（保持老行为）。
BIT_RATE_MAX = int(CFG.get("bit_rate_max") or 0)

# TFT 屏幕刷新间隔（ms）。这里是「显示」节流，和推理、编码都none关。
# 老代码写死 80ms（= 12.5fps），所以串口打印 fps=22 而屏幕只有 12.5fps，
# 看着就是一卡一卡——这就是「帧率和实际不符」的来源。
# 板上实测：本脚本里 Display.show_image 要 ~26ms（和 VENC/CSC 抢显示缓冲，
# 比纯 TFT 脚本里的 ~1ms 慢一个量级），所以不能设得太小，否则会挤掉编码时间。
#   80 -> 屏幕约 11fps（老代码的写死值，肉眼明显卡）
#   40 -> 屏幕约 14fps（刚好等于 loop 周期，抖动一大就隔轮刷，等于没改）
#   20 -> 屏幕约 24fps（低于 loop 周期，保证每轮都刷；实测 show 只要 ~2.7ms，不影响推流）
# 关键：阈值必须明显小于主循环周期（约 40ms），否则会和循环周期"共振"——
# 时间是「每轮累加一次」，阈值贴着周期时，抖动会让它隔一轮才触发一次，帧率直接腰斩。
#   0  -> 每轮都刷（推荐：屏幕帧率 == 主循环帧率，跟手且不会忽快忽慢）
#   20 -> 实测会被循环周期"量化"成隔轮刷一次，屏幕反而只剩一半帧率
# 结论：这里必须用 0，让刷屏节流完全交给循环本身。
TFT_SHOW_MS = int(CFG.get("tft_show_ms") or 0)

# --- 自适应码率（STA 模式读 RSSI 做闭环） ---
ADAPTIVE = bool(CFG.get("adaptive", True))
LOW_RATE = int(CFG.get("bit_rate_low") or max(300, BIT_RATE // 4))
RSSI_LOW = int(CFG.get("rssi_low") or -70)     # 平滑后低于此值 -> 降码率
RSSI_HIGH = int(CFG.get("rssi_high") or -58)   # 平滑后高于此值 -> 升回
RSSI_LOW_N = int(CFG.get("rssi_low_n") or 2)
RSSI_HIGH_N = int(CFG.get("rssi_high_n") or 6)


# USB-CDC 只输出坐标帧：所有诊断日志（含 STAT/AI 统计）永久关闭。
QUIET = True
_LOG_CACHE = {}


def log(*args):
    """统一日志出口：QUIET 模式下不向串口打印任何内容。"""
    if QUIET:
        return
    try:
        print(*args)
    except Exception:
        pass


def iou(a, b):
    ix = min(a[2], b[2]) - max(a[0], b[0])
    iy = min(a[3], b[3]) - max(a[1], b[1])
    if ix <= 0 or iy <= 0:
        return 0.0
    inter = ix * iy
    ua = (a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - inter
    return inter / ua if ua > 0 else 0.0


def line_intersect(p1, p2, p3, p4):
    x1, y1 = p1
    x2, y2 = p2
    x3, y3 = p3
    x4, y4 = p4
    den = (x1 - x2) * (y3 - y4) - (y1 - y2) * (x3 - x4)
    if abs(den) < 1e-6:
        return ((x1 + x3) / 2.0, (y1 + y3) / 2.0)
    a = x1 * y2 - y1 * x2
    b = x3 * y4 - y3 * x4
    px = (a * (x3 - x4) - (x1 - x2) * b) / den
    py = (a * (y3 - y4) - (y1 - y2) * b) / den
    return (px, py)


# --- 靶心坐标 -> STM32 (USB-CDC) -------------------------------------------
# 自定义通讯协议：一帧包含大/中/小三个圆，固定顺序三段；未识别到的段留空。
#
#   $P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\n
#
#   sz   : 0=大圆, 1=中圆, 2=小圆（同图比例聚类 cluster_groups 判定）
#   x/y  : 靶心像素坐标；未识别到的段为空
#   src  : B=框+圆融合  F=仅框  C=仅圆；未识别到的段为 N
#   CS   : '$' 之后到 '*' 前所有字符的逐字节异或，2 位大写十六进制
#   例   : $P,0,320,240,B|1,,,N|2,150,120,B*4E
#
# 没有任何圆时不发送坐标帧；STM32 侧 500ms 无坐标帧 => LED1 灭。
TARGET_TX_ENABLE = bool(CFG.get("target_tx_enable", True))
TARGET_TX_HZ = int(CFG.get("target_tx_hz") or 5)
TARGET_TX_GAP_MS = max(1, 1000 // max(1, TARGET_TX_HZ))
_SRC_BY_CHAR = {"B": "B", "F": "F", "C": "C"}

# --- 心跳帧 -> STM32 -------------------------------------------------------
# 坐标帧是「识别到才发」的，所以 STM32 光看有没有数据分不清「没识别到目标」
# 和「K230 挂了」。心跳帧与目标无关、持续发送，用来证明这条链路和脚本还活着：
#
#   $H,<seq>*<CS>\n
#
#   seq : 0..99 循环递增（STM32 不用它，但它在动说明没卡在死循环里）
#   CS  : 与坐标帧同样算法
#
# 间隔取 500ms：STM32 侧超时门限 1500ms（漏 3 次才判死），
# 检测延迟约 1.5s，而多出来的流量只有每 500ms 十来个字节。
HEARTBEAT_ENABLE = bool(CFG.get("heartbeat_enable", True))
HEARTBEAT_HZ = int(CFG.get("heartbeat_hz") or 2)
HEARTBEAT_GAP_MS = max(100, 1000 // max(1, HEARTBEAT_HZ))

# 诊断阶段编号：心跳帧会把「最近一段里主循环最慢的一轮」的耗时和阶段带回去，
# 这样不用接串口，STM32 侧就能看到 K230 到底卡在哪一步。
PH_NONE = 0        # 未知/未测量到
PH_GET = 1         # 取编码码流 GetStream
PH_SNAP = 2        # 抓帧 snapshot(chn1)
PH_IMG = 3         # 转 image
PH_AI = 4          # 识别（snapshot chn2 + KPU + 后处理）
PH_SEND = 5        # 发坐标帧 / 心跳
PH_DRAW = 6        # 画框
PH_CSC = 7         # RGB->YUV + SendFrame
PH_SHOW = 8        # 刷屏 Display.show_image
PH_TAIL = 9        # RSSI / reap / 统计
PH_OTHER = 10      # 其余未计时部分


def build_heartbeat_line(seq, gap_ms=0, phase=0):
    """打包一帧心跳；后两个字段是诊断信息（可选，STM32 侧允许缺省）。"""
    body = "H,%d,%d,%d" % (int(seq) % 100, int(gap_ms), int(phase))
    chk = 0
    for c in body:
        chk ^= ord(c)
    return "$%s*%02X" % (body, chk)


def build_target_line(targets, width, height):
    """把当前 targets 打包成"大中小"三段帧；无目标返回 None（不发送）。"""
    if not targets:
        return None

    # 按 r/(框半边长) 同图聚类定档；比例最大的簇=大圆(size 0)，最小=小圆(size 2)
    slots = [None, None, None]
    grouped = [t for t in targets if "rel" in t]
    if grouped:
        grps = cluster_groups([t["rel"] for t in grouped])
        # 把聚类档位按"本帧出现的档数"映射到 0=大 1=中 2=小：
        # 只有 1 个圆 -> 无法区分大小，默认放中(size 1)；
        # 2 个圆 -> 比例大的当大(size 0)、小的当中(size 1)；
        # 3 个圆 -> 大/中/小各占一个。
        ngrp = max(grps) + 1
        for t, gi in zip(grouped, grps):
            if ngrp == 1:
                size_code = 1
            elif ngrp == 2:
                size_code = 1 - gi          # 大比例->0(大), 小->1(中)
            else:
                size_code = 2 - gi          # 大->0, 中->1, 小->2
            if 0 <= size_code <= 2:
                slots[size_code] = t
    # 无 rel 的目标（仅框/仅圆）依次填剩余空位
    for t in targets:
        if "rel" in t:
            continue
        for i in range(3):
            if slots[i] is None:
                slots[i] = t
                break

    segs = []
    for size_code in (0, 1, 2):
        t = slots[size_code]
        if t is None:
            segs.append("%d,,,N" % size_code)
        else:
            bx0, by0 = t["bull"]
            src = _SRC_BY_CHAR.get(t.get("src", "F"), "F")
            bx = int(max(0, min(width - 1, bx0)))
            by = int(max(0, min(height - 1, by0)))
            segs.append("%d,%d,%d,%s" % (size_code, bx, by, src))

    body = "P," + "|".join(segs)
    chk = 0
    for c in body:
        chk ^= ord(c)
    return "$%s*%02X" % (body, chk)


# --- telemetry sender (single-threaded, self-healing) ----------------------
# K230 stdout is the SAME USB-CDC link used for telemetry. If the STM32 host
# stops draining the CDC IN endpoint, print() blocks. Because sending happens
# inside the video loop, a blocked print freezes the TFT.
#
# A background thread was tried before and made things worse: concurrent
# print() while VENC/Display runs corrupts the media pipeline on CanMV
# (花屏/闪屏). So we stay single-threaded and instead detect the stall.
#
# IMPORTANT: a stall used to set _tx_off permanently, so a single hiccup (or a
# STM32 reset) silently killed telemetry for the rest of the run -- the host
# then never receives coordinates again even though the link is healthy. Now a
# stall only backs off for a while: after _TX_COOLDOWN_MS we probe again with
# one frame, and resume normally as soon as a send is fast.
#
# 【不变式】冷却期间心跳同样被压住，所以必须保证
#     _TX_COOLDOWN_MS + HEARTBEAT_GAP_MS  <  STM32 的 TARGET_HEARTBEAT_TIMEOUT_MS
# 否则一次打印卡顿就会让 STM32 误判 K230 断联（灭灯、丢弃坐标）。
# 当前 700 + 500 = 1200ms < 1500ms。改这几个数时务必一起核算。
_TX_STALL_MS = 100        # a single frame must never take longer than this
_TX_COOLDOWN_MS = 700     # after a stall, wait this long before probing again
_tx_off_until = 0         # ticks until which sending is suspended (0 = active)


def send_target_line(line):
    """Send one ASCII frame; backs off (but never gives up) if the host stalls."""
    global _tx_off_until
    if line is None:
        return False

    now = time.ticks_ms()
    if _tx_off_until and time.ticks_diff(now, _tx_off_until) < 0:
        return False          # still cooling down, skip this frame
    _tx_off_until = 0

    t0 = time.ticks_ms()
    try:
        print(line)
    except Exception:
        _tx_off_until = time.ticks_add(now, _TX_COOLDOWN_MS)
        return False
    dt = time.ticks_diff(time.ticks_ms(), t0)
    if dt > _TX_STALL_MS:
        # Host is not draining right now (resetting / re-enumerating).
        # Suspend for a while, then probe again -- do NOT disable for good.
        _tx_off_until = time.ticks_add(time.ticks_ms(), _TX_COOLDOWN_MS)
        return False
    return True


def cluster_groups(ratios):
    import math
    n = len(ratios)
    if n <= 1:
        return [0] * n
    idx = sorted(range(n), key=lambda i: ratios[i])
    srt = [ratios[i] + 1e-6 for i in idx]
    logs = [math.log(x) for x in srt]
    cuts = []
    for i in range(n - 1):
        gap = logs[i + 1] - logs[i]
        mid = (logs[i + 1] + logs[i]) / 2.0
        if gap / (abs(mid) + 1e-6) > 0.12:
            cuts.append((gap / (abs(mid) + 1e-6), i))
    cuts.sort(reverse=True)
    cuts = [c[1] for c in cuts[:2]]
    cuts.sort()
    lab = [0] * n
    for k, c in enumerate(cuts):
        for j in range(c + 1, n):
            lab[j] = k + 1
    out = [0] * n
    for pos, i in enumerate(idx):
        out[i] = lab[pos]
    return out


def gap_for(fps):
    """目标帧间隔（毫秒）。

    摄像头给 60fps，比主循环快得多，所以**帧率完全由这个值决定**：
    循环末尾会补睡到该间隔，送帧判定用它的 -3ms 容差。
    以前用「距离上一帧 >= 1000/fps」做节流，而主循环本身只要 ~21ms，
    于是 27ms 的间隔变成「每隔一轮送一次」= 24fps，白白丢掉一半帧。
    """
    return max(1, int(1000.0 / fps)) if fps > 0 else 0


def detect(kpu, ai2d, arr):
    """跑一次推理，返回 (keep, o)。keep = [(score, box, anchor, cls), ...]。"""
    t_a0 = time.time_ns()
    ten = ai2d.run(arr)
    t_a1 = time.time_ns()
    kpu.set_input_tensor(0, ten)
    kpu.run()
    t_a2 = time.time_ns()
    o = kpu.get_output_tensor(0).to_numpy()[0]
    t_a3 = time.time_ns()

    smax = np.maximum(o[4], o[5])
    keep = []
    for _ in range(MAX_CAND):
        i = int(np.argmax(smax))
        # 早退：smax 是「每次取完就清零」的降序序列，一旦当前最大值低于最低阈值
        # （圆的 0.18），后面不可能再有候选过阈值。以前这里会老老实实跑满 40 次
        # argmax（每次要扫 8400 个 anchor），实测单次推理 113ms 里有一大半耗在这。
        if float(smax[i]) < CONF_CIRCLE:
            break
        cls = 0 if float(o[4, i]) >= float(o[5, i]) else 1
        b0 = float(o[4, i]) if cls == 0 else float(o[5, i])
        if b0 < (CONF_BOX if cls == 0 else CONF_CIRCLE):
            smax[i] = 0
            continue
        smax[i] = 0
        cx = float(o[0, i])
        cy = float(o[1, i])
        w2 = float(o[2, i])
        h2 = float(o[3, i])
        box = (cx - w2 / 2, cy - h2 / 2, cx + w2 / 2, cy + h2 / 2)
        dup = False
        for k in keep:
            if k[3] == cls and iou(box, k[1]) >= NMS_IOU:
                dup = True
                break
        if dup:
            continue
        keep.append((b0, box, i, cls))
        if len(keep) >= MAX_DET:
            break
    # 分阶段计时：定位「AI 慢」到底慢在缩放、KPU 还是后处理
    AI_T["ai2d"] += t_a1 - t_a0
    AI_T["kpu"] += t_a2 - t_a1
    AI_T["numpy"] += t_a3 - t_a2
    AI_T["nms"] += time.time_ns() - t_a3
    AI_T["n"] += 1
    return keep, o


def run():
    global AI_GAP_MS
    ip = ws.setup_network()

    # 拿到 STA 网卡句柄（sta / auto 模式连上热点时才有），用来读 RSSI
    link = None
    try:
        _w = network.WLAN(network.STA_IF, ws._wlan_device())
        if _w.isconnected():
            link = _w
            log("RSSI: adaptive rate on (rssi=%s)" % (_w.status("rssi"),))
        else:
            log("RSSI: not STA, adaptive off")
    except Exception as e:
        log("RSSI: WLAN handle failed %s" % (e,))

    # 显示：to_ide 必须是 False，否则和 VENC 抢资源
    try:
        Display.init(Display.ST7701, width=640, height=480, to_ide=False)
        log("Display: ST7701 (to_ide=False)")
    except Exception as e:
        log("Display: ST7701 failed %s, fall back to VIRT" % e)
        Display.init(Display.VIRT, width=640, height=480, to_ide=False)

    # 摄像头帧率必须显式要 60：`Sensor()` 的默认帧率只有 30（甚至更低），
    # 而主循环是「取一帧→干活→再取一帧」的帧锁结构，循环耗时会被量化成
    # 摄像头帧周期的整数倍：周期 33ms 时 22ms 的活会被凑成 66ms，直接腰斩。
    # 厂家基线（sdcard_backup/k230_perf.py）也是 Sensor(id=2, fps=60)，
    # 双通道 640x480 实测能到 57fps，所以采集不是瓶颈。
    SENSOR_FPS = int(CFG.get("sensor_fps") or 60)
    try:
        sen = Sensor(id=2, fps=SENSOR_FPS)
    except TypeError:
        sen = Sensor()          # 老固件 Sensor() 不吃 fps 关键字
    sen.reset()
    # 只用两个通道：chn1 画框+显示+编码（同一帧），chn2 给 AI
    sen.set_framesize(w=W, h=H, chn=CAM_CHN_ID_1)
    sen.set_pixformat(Sensor.RGB565, chn=CAM_CHN_ID_1)
    sen.set_framesize(w=W, h=H, chn=CAM_CHN_ID_2)
    sen.set_pixformat(Sensor.RGBP888, chn=CAM_CHN_ID_2)

    MediaManager.init()

    def make_encoder(rate, fps=30):
        """rate: 目标码率 kbit/s；fps: 实际送帧帧率（同时也是声明的输入帧率）。

        【为什么 src_frame_rate 必须等于真实送帧率】
        VENC 的 CBR 是「每帧预算 = bit_rate / src_frame_rate」再按送进来的帧数累加。
        以前固定写 src_frame_rate=60，而手动 SendFrame 实际只送 ~17 帧/秒，
        于是真实码率只有配置值的 17/60（≈28%）：
            配置 1500 -> 实测 509 kbit/s；配置 1200 -> 实测 305 kbit/s。
        640x480 每帧只剩 3KB 左右，画面全是块状拖影 —— 这就是「花屏」的主因，
        跟丢包没关系（浏览器侧 packetsLost 一直是 0）。
        把 src/dst 都写成真实帧率后，码率才会真的落在配置值附近。
        """
        rate = int(rate)
        if BIT_RATE_MAX > 0 and rate > BIT_RATE_MAX:
            rate = BIT_RATE_MAX
        fps = int(fps) if fps > 0 else 30
        e = Encoder()
        e.SetOutBufs(8, W, H)
        e.Create(ChnAttrStr(Encoder.PAYLOAD_TYPE_H264, Encoder.H264_PROFILE_MAIN, W, H,
                            bit_rate=rate, gopLen=GOP,
                            src_frame_rate=fps, dst_frame_rate=fps))
        e.Start()
        return e

    def swap_encoder(old, rate, fps):
        """换码率/帧率只能重建编码器（约 1 秒毛刺），重建后立刻要一个 IDR。"""
        try:
            old.Stop()
            old.Destroy()
        except Exception:
            pass
        e = make_encoder(rate, fps)
        try:
            e.RequestIDR()
        except Exception:
            pass
        return e

    # 画质档：手机浏览器访问 /near /mid /far /micro 一键切换
    # hz = 该档位的识别框刷新频率（链路越差，AI 也让一点路给编码）
    PROFILES = {
        "near": {"rate": BIT_RATE, "fps": 30, "hz": AI_HZ},
        "mid": {"rate": max(800, BIT_RATE // 2), "fps": 20, "hz": 12},
        "far": {"rate": LOW_RATE, "fps": 15, "hz": 9},
        "micro": {"rate": max(200, LOW_RATE // 2), "fps": 10, "hz": 7},
    }
    cur_fps_cap = int(CFG.get("fps") or 25)
    cur_rate = BIT_RATE
    enc = make_encoder(cur_rate, cur_fps_cap)
    # 喂帧节流：编码器每收到一帧就编一帧，主循环跑多快它就编多快，
    # 只有主动控制送帧节奏才能真正限制帧率（否则码率被摊薄、画质变差）。
    frame_gap_ms = gap_for(cur_fps_cap)
    # 送帧节流：原本是 frame_gap-3（约 30ms）。但主循环周期约 29ms，
    # 30ms 的门槛会让它「隔一轮才送一次」—— 实测循环能跑 34 次/秒，
    # 实际只喂出去 22 帧，白白丢掉三分之一。
    # 设 0 = 每轮都送，喂帧率就等于循环率（约 34fps），
    # 代价是编码器按 30fps 的每帧预算发 34 帧，码率会高约 13%
    # （1400 -> 约 1580 kbit/s；链路弱时自适应会降到 LOW_RATE，不影响）。
    feed_gap_ms = 0
    # feed_all=True：不做软件节流，每一轮都喂给编码器。
    # 【实测结论：别开】VENC 的 dst_frame_rate 只在「声明的输入帧率」上参与码率分配，
    # **不会真的丢帧**：喂 45.7 帧/秒它就编 45.7 帧/秒，码率冲到 1900 kbit/s，
    # 2.4G 链路直接拥塞。所以帧率必须由软件节流控制。
    if CFG.get("feed_all"):
        frame_gap_ms = 0
        feed_gap_ms = 0
    last_feed_ms = 0
    last_show_ms = 0
    next_ai_ms = 0         # 下一次该跑识别的时刻（累加式节拍，锁住设定 Hz）
    t_reap = time.ticks_ms()

    # RGB565 -> YUV420SP，把画好框的帧转给编码器，这样推流画面带识别框
    csc = CSC(CSC.PIXEL_FORMAT_YUV_SEMIPLANAR_420, max_width=W, max_height=H, buf_num=6)

    ai2d = Ai2d(0)
    ai2d.set_ai2d_dtype(nn.ai2d_format.NCHW_FMT, nn.ai2d_format.NCHW_FMT, np.uint8, np.uint8)
    ai2d.resize(nn.interp_method.tf_bilinear, nn.interp_mode.half_pixel)
    ai2d.build([1, 3, H, W], [1, 3, IN, IN])

    kpu = None
    detect_on = False
    try:
        os.stat(KMODEL)
        kpu = nn.kpu()
        kpu.load_kmodel(KMODEL)
        detect_on = True
        log("Model: %s" % KMODEL)
    except Exception as e:
        log("Model unavailable (%s), video only" % e)

    server = ws.SignalingServer(webrtc.CODEC_H264)
    sen.run()
    server.start()
    log("Stream: http://%s:%d/" % (ip, ws.HTTP_PORT))
    log("Enc: h264 %dx%d %d kbit/s, detect %dx%d(%dHz), model %s" %
          (W, H, BIT_RATE, W, H, AI_HZ, KMODEL))
    ws._self_check(ip, ws.HTTP_PORT)

    wd_state = {"stop": False}
    try:
        import _thread
        _thread.start_new_thread(ws._wifi_watchdog, (wd_state,))
        log("Net: watchdog started")
    except Exception as e:
        log("Net: watchdog start failed %s" % (e,))

    # 主循环心跳（不要叫 alive：检测代码里 alive 是跟踪列表）
    hb = {"t": time.ticks_ms(), "fps": 30.0, "low": 0, "cli": 0}

    # 硬件看门狗：能救回多线程在 C 层一起死锁的情况（软件监管线程救不了）
    wdt = None
    if CFG.get("wdt", True):
        try:
            from machine import WDT
            wdt = WDT(1, timeout=30)
            log("Watchdog: HW WDT on (30s)")
        except Exception as e:
            log("Watchdog: WDT unavailable %s" % (e,))

    def _supervisor():
        import machine
        while not wd_state["stop"]:
            time.sleep(3)
            if time.ticks_diff(time.ticks_ms(), hb["t"]) > 15000:
                log("Supervisor: main loop stuck >15s, reset")
                try:
                    machine.reset()
                except Exception:
                    pass
                return
            # 卡到几乎不动的状态（ICE 死会话抢 CPU 时就是这样）也要能自愈。
            # 但只有「有客户端在看」时才把低帧率当成故障：WiFi 断了、没人连的时候
            # 帧率本来就低，那是正常状态，不是死锁。以前不区分，网络一掉就 reset，
            # 每次复位都会打断 USB 链路、并往 CDC 里灌一堆启动日志，
            # STM32 那边看到的就是「坐标突然没了、而且再也收不到」。
            if hb.get("cli", 0) <= 0:
                hb["low"] = 0
            elif hb["fps"] < 8:
                hb["low"] += 1
            else:
                hb["low"] = 0
            if hb["low"] >= 5:
                log("Supervisor: fps <8 sustained, reset")
                try:
                    machine.reset()
                except Exception:
                    pass
                return

    try:
        import _thread as _th
        _th.start_new_thread(_supervisor, ())
        log("Supervisor: loop watchdog on (15s)")
    except Exception as e:
        log("Supervisor: start failed %s" % (e,))

    sx = W / IN
    sy = H / IN
    tracks = []
    data = StreamData()
    parameter_sets = None
    frames = 0
    sent_bytes = 0
    t_stat = time.ticks_ms()
    n_conf_total = 0
    cur_fps = 0.0
    n_hdr = 0
    n_i = 0
    T_SNAP = T_AI = T_DRAW = T_CSC = T_SHOW = T_GET = 0
    T_IMG = T_FEED = T_SEND = 0
    pending_feed = False   # 上一轮喂过帧、还没取流
    gated = 0
    n_show = 0             # 这一统计周期里 TFT 真的刷了几次（= 屏幕实际帧率）
    n_loop = 0             # 主循环跑了多少轮（区分「循环慢」和「喂帧少」）
    gate = 0
    low_streak = 0
    high_streak = 0
    cur_rssi = None
    t_rssi = time.ticks_ms()
    last_states = "-"
    targets_ready = False
    targets = []
    ratios = []
    circles = []
    next_target_tx_ms = 0          # 靶心帧发送节拍
    next_hb_ms = 0                 # 心跳帧发送节拍（独立于坐标帧）
    hb_seq = 0                     # 心跳序号 0..99

    # --- 主循环分段计时（诊断用）---------------------------------------
    # 记录「最近一段里最慢的一轮」是哪个阶段、耗时多久，随心跳帧发回 STM32。
    # 用列表而不是 nonlocal，MicroPython 上更稳且开销极小。
    _lap_t = [time.ticks_ms()]
    _lap_worst = [0, PH_NONE]      # [耗时ms, 阶段]

    def lap(phase):
        """标记一个阶段结束，并更新最慢记录。"""
        now_ms = time.ticks_ms()
        d = time.ticks_diff(now_ms, _lap_t[0])
        _lap_t[0] = now_ms
        if d > _lap_worst[0]:
            _lap_worst[0] = d
            _lap_worst[1] = phase

    try:
        while True:
            os.exitpoint()
            hb["t"] = time.ticks_ms()
            n_loop += 1
            if wdt is not None:
                try:
                    wdt.feed()
                except Exception:
                    pass
            if server.stopping:
                raise RuntimeError("signaling stopped")
            # 定期回收僵尸会话：客户端异常消失后 ICE 会一直停在 COMPLETED，
            # is_connected() 仍为 True，但发送缓冲永远排不空 ——
            # peer.send_video 就会阻塞近 1 秒，把主循环整个卡住，
            # 外部看到的就是「码率/帧率突然掉到 0」。reap_safe 拿不到锁直接跳过。
            if time.ticks_diff(time.ticks_ms(), t_reap) >= ws.PEER_REAP_EVERY_MS:
                t_reap = time.ticks_ms()
                server.reap_safe()
            if server.reboot_at is not None and \
                    time.ticks_diff(time.ticks_ms(), server.reboot_at) >= 0:
                log("OTA: /reboot received, resetting")
                import machine
                machine.reset()

            # 0) 先取「上一轮」喂进去那帧的码流。
            #    编码器是异步的：SendFrame 返回时还没编完，如果紧接着 GetStream，
            #    就是干等满 10ms 超时（实测这正是把 25fps 压到 17fps 的元凶）。
            #    把取流挪到下一轮开头，编码器已经有一整轮的时间，几乎立刻返回。
            _t_loop = time.ticks_ms()
            _t5 = time.ticks_ms()
            _get_budget = 3 if pending_feed else 1
            for _k in range(2 if pending_feed else 1):
                if time.ticks_diff(time.ticks_ms(), _t5) > _get_budget:
                    break
                if enc.GetStream(data, timeout=10 if (_k == 0 and pending_feed) else 1) != 0:
                    break
                try:
                    for index in range(data.pack_cnt):
                        payload = uctypes.bytearray_at(data.data[index], data.data_size[index])
                        stype = data.stream_type[index]
                        ts = data.pts[index]
                        if stype == enc.STREAM_TYPE_HEADER:
                            parameter_sets = bytes(payload)
                            n_hdr += 1
                        else:
                            _ts0 = time.ticks_ms()
                            if stype == enc.STREAM_TYPE_I and parameter_sets:
                                server.send_video(parameter_sets, ts)
                                sent_bytes += len(parameter_sets)
                                n_i += 1
                            server.send_video(payload, ts)
                            T_SEND += time.ticks_diff(time.ticks_ms(), _ts0)
                            sent_bytes += len(payload)
                            frames += 1
                finally:
                    enc.ReleaseStream(data)
            pending_feed = False
            T_GET += time.ticks_diff(time.ticks_ms(), _t5)
            lap(PH_GET)

            # 1) 取一帧（dump_frame 拿到帧对象，to_image 得到可绘制视图，
            #    画完再用 CSC 转成 YUV 送编码器 —— 这样推流画面带识别框）
            _t0 = time.ticks_ms()
            fi = sen.snapshot(chn=CAM_CHN_ID_1, dump_frame=True)
            T_SNAP += time.ticks_diff(time.ticks_ms(), _t0)
            lap(PH_SNAP)
            if fi is None:
                continue
            _ti = time.ticks_ms()
            img = fi.v_frame.to_image()
            T_IMG += time.ticks_diff(time.ticks_ms(), _ti)
            lap(PH_IMG)

            # 新会话连上时立刻请求一个关键帧，并补发 SPS/PPS
            if server.need_keyframe():
                try:
                    enc.RequestIDR()
                except Exception:
                    pass
                if parameter_sets and server.connected_count():
                    server.send_video(parameter_sets, time.ticks_ms())
                log("Session ready: IDR requested")

            gate += 1
            # 按「时间节拍」跑识别：用一个累加的截止时间，而不是 now+间隔。
            # 因为判断只发生在每轮循环，now+间隔 会被量化成循环周期的整数倍
            # （62ms 的间隔 + 20ms 的轮 -> 实际每 80ms 才跑一次，只有 12.5Hz）。
            # 累加截止时间可以自然「补拍」，长期平均才真的是设定的 Hz。
            _t1 = time.ticks_ms()
            _ai_due = (next_ai_ms == 0 or time.ticks_diff(_t1, next_ai_ms) >= 0)
            if detect_on and (not targets_ready or _ai_due):
                if next_ai_ms == 0:
                    next_ai_ms = time.ticks_add(_t1, AI_GAP_MS)
                else:
                    next_ai_ms = time.ticks_add(next_ai_ms, AI_GAP_MS)
                    # 落后超过一个周期就别追了（避免连续补拍把帧率压死）
                    if time.ticks_diff(_t1, next_ai_ms) > AI_GAP_MS:
                        next_ai_ms = time.ticks_add(_t1, AI_GAP_MS)
                gated += 1
                # 2) AI 通道
                arr = sen.snapshot(chn=CAM_CHN_ID_2).to_numpy_ref()
                keep, o = detect(kpu, ai2d, arr) if detect_on else ([], None)

                # --- 多帧一致性 ---
                for tr in tracks:
                    tr["m"] = False
                for v, box, i, cls in keep:
                    cx0 = (box[0] + box[2]) / 2.0
                    cy0 = (box[1] + box[3]) / 2.0
                    bw, bh = box[2] - box[0], box[3] - box[1]
                    lim = max(12.0, 0.6 * max(bw, bh))
                    best = None
                    bd = 1e9
                    for tr in tracks:
                        if tr["cls"] != cls:
                            continue
                        d = ((tr["c"][0] - cx0) ** 2 + (tr["c"][1] - cy0) ** 2) ** 0.5
                        if d < lim and d < bd:
                            best = tr
                            bd = d
                    if best is None:
                        tracks.append({"c": (cx0, cy0), "h": 1, "ms": 0, "m": True,
                                       "i": i, "v": v, "cls": cls})
                    else:
                        best["h"] += 1
                        best["ms"] = 0
                        best["m"] = True
                        best["c"] = (0.5 * best["c"][0] + 0.5 * cx0,
                                     0.5 * best["c"][1] + 0.5 * cy0)
                        best["i"] = i
                        best["v"] = v
                alive = []
                for tr in tracks:
                    if not tr["m"]:
                        tr["ms"] += 1
                    if tr["ms"] <= MAX_MISSES:
                        alive.append(tr)
                tracks = alive[:16]
                confirmed = [tr for tr in tracks if tr["h"] >= MIN_HITS]
                n_conf_total = len(confirmed)

                idx_by_i = {}
                for v, box, i, cls in keep:
                    idx_by_i[i] = (v, box, cls)

                infos = []
                for tr in confirmed:
                    hit = idx_by_i.get(tr["i"])
                    if hit is None:
                        if "pts" not in tr:
                            continue
                        pts = tr["pts"]
                        cls = tr["cls"]
                        v = tr["v"]
                    else:
                        v, box, cls = hit
                        i = tr["i"]
                        pts = []
                        for k in range(NKPT):
                            pts.append((float(o[4 + NCLS + 3 * k, i]) * sx,
                                        float(o[4 + NCLS + 3 * k + 1, i]) * sy))
                        tr["pts"] = pts
                        tr["cls"] = cls
                    if cls == 0:
                        side = 0.0
                        for k in range(4):
                            q = pts[(k + 1) % 4]
                            side += ((q[0] - pts[k][0]) ** 2 + (q[1] - pts[k][1]) ** 2) ** 0.5
                        side /= 4
                        for k in range(4):
                            a1 = pts[k]
                            a2 = pts[(k + 1) % 4]
                            img.draw_line(int(a1[0]), int(a1[1]), int(a2[0]), int(a2[1]),
                                          color=(0, 255, 0), thickness=2)
                        for k in range(4):
                            px, py = int(pts[k][0]), int(pts[k][1])
                            img.draw_circle(px, py, 5, color=(0, 0, 255), fill=True)
                        fc = line_intersect(pts[0], pts[2], pts[1], pts[3])
                        infos.append({"cls": 0, "pts": pts, "side": side, "fc": fc,
                                      "v": v, "h": tr["h"]})
                    else:
                        cx, cy = pts[4]
                        r = (((pts[5][0] - pts[6][0]) ** 2 + (pts[5][1] - pts[6][1]) ** 2) ** 0.5) / 2
                        img.draw_circle(int(cx), int(cy), int(r), color=(255, 0, 255), thickness=2)
                        infos.append({"cls": 1, "c": (cx, cy), "r": r, "v": v, "h": tr["h"]})

                boxes = [x for x in infos if x["cls"] == 0]
                circles = [x for x in infos if x["cls"] == 1]
                ratios = []
                used = [False] * len(circles)
                targets = []
                for bx in boxes:
                    xs = [p[0] for p in bx["pts"][:4]]
                    ys = [p[1] for p in bx["pts"][:4]]
                    host, hd = None, 1e9
                    for j, ci in enumerate(circles):
                        if used[j]:
                            continue
                        if min(xs) <= ci["c"][0] <= max(xs) and min(ys) <= ci["c"][1] <= max(ys):
                            d = abs(ci["c"][0] - bx["fc"][0]) + abs(ci["c"][1] - bx["fc"][1])
                            if d < hd:
                                host, hd = j, d
                    if host is None:
                        targets.append({"bull": bx["fc"], "src": "F"})
                        continue
                    ci = circles[host]
                    used[host] = True
                    rel = ci["r"] / (bx["side"] / 2) if bx["side"] > 1 else 0.0
                    ci["rel"] = rel
                    ratios.append(rel)
                    fc = bx["fc"]
                    bull = (CIRCLE_W * ci["c"][0] + (1.0 - CIRCLE_W) * fc[0],
                            CIRCLE_W * ci["c"][1] + (1.0 - CIRCLE_W) * fc[1])
                    targets.append({"bull": bull, "src": "B", "rel": rel})
                for j, ci in enumerate(circles):
                    if not used[j]:
                        targets.append({"bull": ci["c"], "src": "C"})

                targets_ready = True
            T_AI += time.ticks_diff(time.ticks_ms(), _t1)
            lap(PH_AI)

            # 心跳帧：与有没有识别到目标无关，只要脚本还在跑就一直发。
            # STM32 用它判断 K230 是否正常：心跳新鲜才处理坐标帧、才允许点灯。
            # 放在坐标帧之前，保证链路刚起来时先有心跳、坐标随后才被采纳。
            if HEARTBEAT_ENABLE:
                _now_hb = time.ticks_ms()
                if time.ticks_diff(_now_hb, next_hb_ms) >= 0:
                    next_hb_ms = time.ticks_add(_now_hb, HEARTBEAT_GAP_MS)
                    # 带上「上一段里最慢的一轮」的耗时与阶段，STM32 侧可读
                    send_target_line(build_heartbeat_line(
                        hb_seq, _lap_worst[0], _lap_worst[1]))
                    hb_seq = (hb_seq + 1) % 100
                    _lap_worst[0] = 0
                    _lap_worst[1] = PH_NONE
                    lap(PH_SEND)        # 心跳本身也算一次发送耗时

            # 把靶心坐标（或丢失帧）经 USB-CDC 发给上位机 -> STM32
            if TARGET_TX_ENABLE:
                _now_tx = time.ticks_ms()
                if time.ticks_diff(_now_tx, next_target_tx_ms) >= 0:
                    next_target_tx_ms = time.ticks_add(_now_tx, TARGET_TX_GAP_MS)
                    send_target_line(build_target_line(targets, W, H))
                    lap(PH_SEND)

            _t2 = time.ticks_ms()
            for t in targets:
                bx0, by0 = t["bull"]
                col = (255, 255, 0) if t["src"] == "B" else (
                    (0, 255, 255) if t["src"] == "F" else (255, 0, 255))
                img.draw_cross(int(bx0), int(by0), color=col, size=18, thickness=3)
                img.draw_string_advanced(int(bx0) + 11, int(by0) + 8, 20, t["src"], color=col)
                if t["src"] == "B":
                    img.draw_string_advanced(int(bx0) - 46, int(by0) - 30, 24,
                                             "%.2f" % t["rel"], color=(255, 255, 0))

            if len(ratios) >= 2:
                grp = cluster_groups(ratios)
                for ci, gi in zip([c for c in circles if "rel" in c], grp):
                    img.draw_string_advanced(int(ci["c"][0]) - 10,
                                             int(ci["c"][1]) + int(ci["r"]) + 10, 20,
                                             "G%d" % (gi + 1), color=(0, 255, 255))

            # 屏幕左上角状态行：帧率 / 目标数 / 会话状态
            try:
                img.draw_string_advanced(4, 4, 20,
                                         "F%.0f n%d %s" % (cur_fps, n_conf_total,
                                                           "ON" if server.connected_count() else "IDLE"),
                                         color=(0, 255, 0))
            except Exception:
                pass

            T_DRAW += time.ticks_diff(time.ticks_ms(), _t2)
            lap(PH_DRAW)
            # 3) 画好的这帧转 YUV 后送编码器（推流画面因此带识别框）
            _t3 = time.ticks_ms()
            yuv = None
            fed = False
            try:
                yuv = csc.convert(fi, cvt=False)
            except Exception as e:
                if frames < 3:
                    log("CSC failed: %s" % e)
            if yuv is not None:
                # 按目标帧率节流送帧（编码器来一帧编一帧，挡住多余帧才能控制帧率）
                _now_f = time.ticks_ms()
                if frame_gap_ms <= 0 or time.ticks_diff(_now_f, last_feed_ms) >= feed_gap_ms:
                    last_feed_ms = _now_f
                    _tf = time.ticks_ms()
                    try:
                        enc.SendFrame(yuv)
                        fed = True
                    except Exception as e:
                        if frames < 3:
                            log("SendFrame failed: %s" % e)
                    T_FEED += time.ticks_diff(time.ticks_ms(), _tf)
                    lap(PH_CSC)

            T_CSC += time.ticks_diff(time.ticks_ms(), _t3)
            _t4 = time.ticks_ms()
            # 屏幕刷新：间隔由 TFT_SHOW_MS 控制（默认 55ms≈18fps）。
            # 别再写死 80ms —— 那是 12.5fps，肉眼明显一卡一卡。
            _now_s = time.ticks_ms()
            if time.ticks_diff(_now_s, last_show_ms) >= TFT_SHOW_MS:
                last_show_ms = _now_s
                try:
                    Display.show_image(img)
                    n_show += 1
                except Exception:
                    pass

            if yuv is not None:
                try:
                    csc.release_frame(yuv)
                except Exception:
                    pass
            try:
                fi.v_frame.release()
            except Exception:
                pass

            T_SHOW += time.ticks_diff(time.ticks_ms(), _t4)
            lap(PH_SHOW)
            # 4) 取码流已挪到下一轮开头（见步骤 0）：这里只记账，下一轮去取
            if fed:
                pending_feed = True

            # 一键切换画质档（手机访问 /near 或 /far）
            _pf = server.requested_profile
            if _pf is not None and _pf != server.current_profile:
                server.requested_profile = None
                _p = PROFILES.get(_pf)
                if _p is not None:
                    log("Profile: %s (rate %d, fps cap %d, detect %.0fHz)" %
                          (_pf, _p["rate"], _p["fps"], _p["hz"]))
                    cur_rate = _p["rate"]
                    cur_fps_cap = _p["fps"]
                    frame_gap_ms = gap_for(cur_fps_cap)
                    feed_gap_ms = 0        # 同主初始化：每轮都喂，别被量化掉一半
                    AI_GAP_MS = max(1, 1000 // int(_p["hz"]))
                    server.current_profile = _pf
                    server.current_rate = cur_rate
                    enc = swap_encoder(enc, cur_rate, cur_fps_cap)
                    parameter_sets = None

            # 自适应码率：读 RSSI，越界就换档（换档需重建编码器，约 1 秒毛刺）
            if ADAPTIVE and link is not None and time.ticks_diff(time.ticks_ms(), t_rssi) >= 2000:
                t_rssi = time.ticks_ms()
                try:
                    r = link.status("rssi")
                except Exception:
                    r = None
                if isinstance(r, int):
                    # 指数平滑，抵消 RSSI 的瞬时抖动，避免码率反复横跳
                    cur_rssi = r if cur_rssi is None else (cur_rssi * 3 + r) // 4
                    server.current_rssi = cur_rssi
                    if cur_rssi < RSSI_LOW:
                        low_streak += 1
                        high_streak = 0
                    elif cur_rssi > RSSI_HIGH:
                        high_streak += 1
                        low_streak = 0
                    else:
                        low_streak = 0
                        high_streak = 0
                    if low_streak >= RSSI_LOW_N and cur_rate != LOW_RATE:
                        log("Adaptive: rssi=%d(avg) weak, rate %d -> %d" % (cur_rssi, cur_rate, LOW_RATE))
                        cur_rate = LOW_RATE
                        enc = swap_encoder(enc, cur_rate, cur_fps_cap)
                        parameter_sets = None
                        low_streak = 0
                    elif high_streak >= RSSI_HIGH_N and cur_rate != BIT_RATE:
                        log("Adaptive: rssi=%d(avg) good, rate %d -> %d" % (cur_rssi, cur_rate, BIT_RATE))
                        cur_rate = BIT_RATE
                        enc = swap_encoder(enc, cur_rate, cur_fps_cap)
                        parameter_sets = None
                        high_streak = 0

            now = time.ticks_ms()
            _st = server.session_states()
            if _st != last_states:
                ws._slog("STATE %s -> %s" % (last_states, _st))
                last_states = _st
            if time.ticks_diff(now, t_stat) >= 1000:
                dt = time.ticks_diff(now, t_stat) / 1000.0
                cur_fps = frames / dt
                hb["fps"] = cur_fps
                try:
                    hb["cli"] = server.connected_count()
                except Exception:
                    hb["cli"] = 0
                log("STAT fps=%.1f scr=%.1f tx=%.0f tgt=%d sess=%d st=%s H=%d I=%d rssi=%s/%d"
                      " | snap=%d img=%d ai=%d(/%d) draw=%d csc=%d feed=%d show=%d"
                      " get=%d send=%d ms" %
                      (cur_fps, n_show / dt, sent_bytes * 8 / dt / 1000.0, n_conf_total,
                       server.connected_count(), server.session_states(), n_hdr, n_i,
                       cur_rssi, cur_rate,
                       T_SNAP, T_IMG, T_AI, gated, T_DRAW, T_CSC, T_FEED, T_SHOW,
                       T_GET, T_SEND))
                # AI 拆解：定位到底哪一段慢（缩放 / KPU / 取输出 / 后处理）
                _an = max(1, AI_T["n"])
                _a2d = AI_T["ai2d"] / _an / 1e6
                _kpu = AI_T["kpu"] / _an / 1e6
                _npy = AI_T["numpy"] / _an / 1e6
                _nms = AI_T["nms"] / _an / 1e6
                _hz = AI_T["n"] / dt
                log("   AI ai2d=%.1f kpu=%.1f numpy=%.1f nms=%.1f ms  hz=%.1f loop=%.1f/s"
                      % (_a2d, _kpu, _npy, _nms, _hz, n_loop / dt))
                AI_T["ai2d"] = AI_T["kpu"] = AI_T["numpy"] = AI_T["nms"] = 0
                AI_T["n"] = 0
                n_loop = 0
                # 给 /status 用：不接串口也能远程读这些数
                server.stats = {
                    "fps": cur_fps, "tft_fps": n_show / dt, "ai_hz": _hz,
                    "kbps": sent_bytes * 8 / dt / 1000.0,
                    "sess": server.session_states(),
                    "detail": "snap=%d img=%d ai=%d/%d csc=%d feed=%d get=%d send=%d show=%d H%d I%d" %
                              (T_SNAP, T_IMG, T_AI, gated, T_CSC, T_FEED, T_GET, T_SEND,
                               T_SHOW, n_hdr, n_i),
                }
                T_SNAP = T_AI = T_DRAW = T_CSC = T_SHOW = T_GET = 0
                T_IMG = T_FEED = T_SEND = 0
                gated = 0
                n_show = 0
                t_stat = now
                lap(PH_TAIL)
                sent_bytes = 0
                frames = 0
                n_hdr = 0
                n_i = 0

            # 帧节奏：LOOP_PAD_MS>0 才补齐到固定间隔（默认 0 = 不补，跑满 CPU）
            if LOOP_PAD_MS > 0:
                _left = LOOP_PAD_MS - time.ticks_diff(time.ticks_ms(), _t_loop)
                if _left > 0:
                    time.sleep_ms(_left)
    except KeyboardInterrupt:
        pass
    finally:
        log("Shutting down...")
        wd_state["stop"] = True
        if wdt is not None:
            try:
                wdt.stop()
            except Exception:
                pass
        try:
            server.close()
        except Exception:
            pass
        try:
            sen.stop()
        except Exception:
            pass
        try:
            enc.Stop()
            enc.Destroy()
        except Exception:
            pass
        try:
            Display.deinit()
        except Exception:
            pass
        log("Stopped")


if __name__ == "__main__":
    os.exitpoint(os.EXITPOINT_ENABLE)
    run()
