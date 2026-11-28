# yt_ctrl — 云台主控（STM32F407VGT6 / 立创天空星豪华版）

K230 通过 USB 把靶心坐标传给 STM32，STM32 通过 USART2 读取 Emm_V5 闭环步进电机实时位置。
工程按 **硬件驱动层（BSP）/ 通信层（Protocol）/ 应用层（Application）** 三层组织，
Keil 工程分组与目录一一对应。

---

## 1. 硬件连接

| 方向 | STM32 侧 | 对端 | 说明 |
|------|----------|------|------|
| 接收坐标 | USB_OTG_FS（PA11/PA12）**Host** | K230（USB-CDC 从机） | STM32 作 USB Host，K230 只当摄像头 |
| 读电机位置 | USART2（PA2/PA3，115200 8N1） | Emm_V5 闭环步进驱动器 | 独占，不做它用 |
| 状态指示 | LED1 | — | 收到圆靶心坐标亮，丢失 500ms 后灭 |

> USB 用的是 **Host_Only + Communication Host Class (Virtual Port Com)**，
> 不是 Device/CDC。`USB_DEVICE/` 目录与 `stm32f4xx_hal_pcd.c` 已从工程移除。

---

## 2. 目录结构

```
yt_ctrl/
├── Core/                     CubeMX 生成（时钟/GPIO/DMA/USART2/USB Host 初始化）
├── BSP/                      硬件驱动层
│   ├── bsp_uart_ring.c/.h   通用 UART 接收环形缓冲句柄 UartRxRing_t
│   ├── bsp_usart2.c/.h      USART2 = 电机专用（128B DMA + 256B 环形缓冲）
│   └── bsp_usb_cdc.c/.h     USB Host CDC 接收（512B 环形缓冲 + DTR 拉高）
├── Protocol/                 通信层
│   ├── protocol_emmV5.c/.h  Emm_V5 帧：读实时位置（0x36 0x6B）
│   └── protocol_target.c/.h K230 靶心坐标帧解析（$P,...,*CS）
├── Application/              应用层
│   ├── app_motor.c/.h       电机位置轮询（非阻塞 tick 状态机）
│   └── app_target.c/.h      坐标帧接收 + LED1 状态机
├── USB_HOST/                 CubeMX 生成的 USB Host 应用与配置
├── Middlewares/              ST USB Host Library + HAL
└── MDK-ARM/yt_ctrl.uvprojx   Keil 工程
```

---

## 3. 环形缓冲句柄

`bsp_uart_ring.h` 里的 `UartRxRing_t` 把「哪个串口、DMA 缓冲、环形缓冲」打包成一个句柄，
换外设只需再定义一个句柄，逻辑复用：

```c
typedef struct {
  UART_HandleTypeDef *huart;
  uint8_t  *dma_buf;  uint16_t dma_size;  uint16_t dma_last_pos;
  uint8_t  *ring_buf; uint16_t ring_size;
  volatile uint16_t head, tail, count;
  uint8_t   started;
} UartRxRing_t;
```

- 接收方式：`HAL_UARTEx_ReceiveToIdle_DMA()`（DMA 循环 + 空闲中断）
- 增量计算：用 `__HAL_DMA_GET_COUNTER()`（NDTR）推算本次新到字节，只搬新增部分
- 接口：`UartRxRing_Init / Start / OnRxEvent / Pop / Available / Flush`
- 最多注册 4 个句柄，`HAL_UARTEx_RxEventCallback` 里按 `huart` 反查分发

USART2 用 128B DMA + 256B 环形缓冲；USB-CDC 用 64B 包缓冲 + 512B 环形缓冲。

---

## 4. K230 → STM32 通讯协议（心跳帧 + 坐标帧）

两种帧走同一条 USB-CDC，都以 `$` 开头、`*<CS>` 结尾，`CS` 算法相同
（`$` 之后到 `*` 之前所有字符逐字节异或，2 位大写十六进制）。

### 4.1 心跳帧 `$H,<seq>` —— 持续发送

```
$H,<seq>*<CS>\n          例： $H,7*53
```

只要 K230 的脚本还活着就每 **500ms** 发一次，**与有没有识别到目标无关**。
`seq` 是 0..99 循环序号，STM32 不拿它做逻辑，但它在动说明对方没卡在死循环里
重复吐同一行。

### 4.2 坐标帧 `$P,...` —— 只在识别到目标时发送

```
$P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\n
```

| 字段 | 含义 |
|------|------|
| `sz` | 0=大圆 1=中圆 2=小圆（同图按 `r/(边/2)` 比例聚类） |
| `x`,`y` | 靶心像素坐标 |
| `src` | `B`=框+圆，`F`=仅框，`C`=仅圆，`N`=未识别到 |
| `CS` | 同上 |

未识别到的段写成 `<sz>,,,N`。示例：

```
$P,0,320,240,B|1,,,N|2,150,120,B*4E
```

### 4.3 为什么需要心跳

坐标帧是「识别到才发」的，所以**「没有数据」既可能是没识别到目标，也可能是
K230 崩了 / 脚本挂了 / 链路断了**——两者在字节流上完全一样，STM32 无从区分。
心跳把这两件事分开：

| 心跳状态 | STM32 行为 |
|----------|-----------|
| 新鲜（≤ `TARGET_HEARTBEAT_TIMEOUT_MS` = 1500ms） | 链路正常 → 处理坐标帧，允许点灯 |
| 超时 | 判定 K230 异常 → **丢弃坐标逻辑**、复位解析器、强制灭灯 |

所以 **LED1 亮 == 链路活着 且 真的拿到了圆心坐标**，不会因为恢复瞬间的
残留半截帧或脏数据误亮。

超时取 1500ms（漏 3 次心跳）而不是贴着 500ms：K230 跑 AI/编码时主循环偶尔会被
推迟几十到几百毫秒，卡太紧会误判成掉线并闪灯。

其他约定：
- 全 ASCII，**不要输出中文**（串口助手里会乱码）
- 单行上限 `TARGET_LINE_MAX = 64`
- 坐标帧亮灯条件：任一段 `detected && (src=='B' || src=='C')`，即真的拿到了圆心坐标
- 目标层面另有 500ms 超时（`TARGET_TIMEOUT_MS`）：链路正常但一直没新坐标帧则灭灯

---

## 5. 主循环

```c
MX_USB_HOST_Process();   /* USB Host 状态机，必须每圈调用 */
BSP_USB_CDC_Task();      /* 收 USB-CDC 字节进环形缓冲 */
APP_Target_Task();       /* 解析坐标帧 + 更新 LED1 + 超时灭灯 */
APP_Motor_Task();        /* 非阻塞 tick：每 200ms 发一次读位置请求 */
```

**应用层必须非阻塞**：USB Host 在主循环里跑，任何 `HAL_Delay` 都会让 K230 的 IN 端点堵住、
导致图传掉帧。`APP_Motor_Task()` 因此改成 tick 状态机（发请求 → 等回复 → 收字节），
只有 `APP_Motor_Init()` 里有一次性 `HAL_Delay(500)` 等驱动器上电。

---

## 6. K230 复位后的链路自愈

K230 会自己复位（硬件看门狗、supervisor、掉电重启）。复位会重建 CDC 实例，
主机这边所有挂在这个实例上的东西（未完成的 IN 传输、DTR 状态、收到一半的字节）
全部作废。处理不好就会出现「K230 一复位，STM32 再也不响应坐标」。

**根因（板上有实测确认）**：`USBH_CtlReq()` 是两段式状态机——第一次调用把
`RequestState` 置为 `CMD_WAIT` 并挂上 SETUP，后续每次调用把它推进一格，**只有正常
完成才会把 `RequestState` 复位成 `CMD_SEND`**。如果挂上请求后自己走开（DTR 请求超时
放弃就是这种情况），`RequestState` 会永久停在 `CMD_WAIT`。此后整个栈里**所有**控制
传输（SET_ADDRESS、GET_DESCRIPTOR、SET_CONFIGURATION…）都会走错分支、去"推进一个
已经死掉的旧请求"，枚举再也不可能前进：`device.address` 停在 0、`EnumState` 停在
IDLE、主机明明看到设备在位却永久收不到数据。

现在的防护分四层：

| 层 | 机制 | 位置 |
|----|------|------|
| 控制管道 | `ResetControlPath()`：超时/失败放弃请求时，以及链路丢失时，把 `RequestState`/`Control.state` 显式复位；**只在栈自己没有在用控制管道时才动**（`HOST_DEV_ATTACHED`…`HOST_CLASS_REQUEST` 期间 `CMD_WAIT` 是正常的，这里清掉反而会让枚举每轮重来、永远走不完） | `bsp_usb_cdc.c` |
| 链路 | 每次 READY 边沿清空队列 + 递增 `s_link_gen` | `bsp_usb_cdc.c` |
| 传输 | 每秒重发 `SET_CONTROL_LINE_STATE`（DTR/RTS），唤醒静默复位的对端；连续失败 3 次判链路已死 | `bsp_usb_cdc.c` |
| 解析 | 收到 `$` 就丢弃缓冲重新起帧，启动日志/半截帧不会污染后续帧 | `protocol_target.c` |
| 应用 | 发现 `BSP_USB_CDC_LinkGen()` 变化就 Reset 解析器、清队列、灭 LED | `app_target.c` |

重试策略是**指数退避、永不放弃**（10s→20s→40s→60s 封顶）。不要设硬上限：一次
"对端还在重启"就用光配额会让板子永久变聋；也不要设太急——`USBH_ReEnumerate()`
在 `PortEnabled == 0` 时是空操作，而强行重启 HCD 会在 K230 启动过程中反复打断枚举。
**从未连上过的链路一律不干预**（K230 在 bootloader 阶段就拉高 D+，那时它的 USB 栈
还不会应答），只在"曾经连上过、后来掉了"时才介入。

注意**不能**用「多久没收到数据」当故障判据：K230 没识别到目标时本来就不发任何东西，
CDC bulk IN 那时一直回 NAK，是正常空闲状态。

**K230 端**配合的改动：
- `send_target_line()` 遇到发送超时只暂停 2 秒再试探，不再像以前那样永久关闭坐标发送；
- `verbose_log` 默认 false，启动日志/HTTP 报错/traceback 不再挤进坐标帧那条 USB-CDC；
- WiFi 掉线时 `_pick_ssid()` 不再调阻塞的 `w.scan()`（一次扫描会卡住整个网络栈，
  表现为掉线时画面卡顿），重连失败按 5s→30s 退避；
- supervisor 只在**有客户端在看**时才把低帧率当故障复位，没人连的时候帧率低是正常的，
  以前不区分，网络一掉就 reset，等于主动制造断链。

## 6.1 在线观察链路状态（不用串口）

固件把 USB 链路状态发布到 `g_usb_diag[]`，可以直接用 ST-Link 读，不影响板子运行：

```bash
python tools/usb_state.py            # 10 次采样，间隔 2s
python tools/usb_state.py 60 3       # 60 次采样，间隔 3s
```

输出形如：

```
[ 0] appli=2(READY     ) gen=1 rx=3841 recov=0  hb=1 age=137   n=42  led=1 +115B LED-ON
[ 9] appli=3(DISCONNECT) gen=1 rx=3841 recov=0  hb=0 age=2104  n=42  led=0
[12] appli=3(DISCONNECT) gen=1 rx=3841 recov=1  hb=0 age=5106  n=42  led=0
```

- `appli` 0=IDLE 1=START 2=READY 3=DISCONNECT（2 才是链路正常）
- `gen` 链路代数，K230 重新枚举后会 +1
- `rx` 累计收到字节数
- `recov` 强制重启次数，持续增长说明链路在反复掉
- **`hb`** 心跳判定：1=新鲜（K230 正常）0=超时（K230 异常，坐标逻辑不执行）
- **`age`** 距上次心跳的毫秒数；**`n`** 心跳累计计数（在涨就说明对端还活着）
- `led` 当前 LED1 状态

注意：**心跳计数 `n` 在涨但 `rx` 不动是正常状态**——说明 K230 活着、只是当前
视野里没有目标，所以不发坐标帧。以前的版本无法区分这件事，只能靠猜。

`g_usb_diag` 里另有一份更细的 `gState / is_connected / PortEnabled / EnumState /
Control.state / device.address`，排查枚举问题时看这几个字段。

### 6.2 用 STM32 当 K230 的调试控制台

K230 插在 STM32 上时没有串口可看，所以心跳帧顺便把 K230 的卡顿诊断带回来：

```
$H,<seq>,<gap_ms>,<phase>*<CS>       例：$H,7,3800,4*6C
```

`gap_ms` = 最近一段里主循环**最慢一轮**的耗时，`phase` = 那一轮最耗时的阶段：

| phase | 阶段 | phase | 阶段 |
|---|---|---|---|
| 1 | 取码流 GetStream | 6 | 画框 |
| 2 | 抓帧 snapshot(chn1) | 7 | RGB→YUV + SendFrame |
| 3 | 转 image | 8 | 刷屏 show_image |
| 4 | 识别 AI（chn2 + KPU） | 9 | 收尾（RSSI/reap/统计） |
| 5 | 发帧（坐标/心跳） | 10 | 其它未计时部分 |

两个字段都可以缺省（`$H,<seq>` 仍然合法），所以老脚本照样能跑。

查看方式（不用接串口）：

```bash
python tools/usb_diag.py
```

会直接打印 `gState / RequestState / Control.state / is_connected / PortEnabled`
以及心跳年龄、最慢一轮的耗时与阶段、>1s 卡顿次数。

实测参考：无客户端连接时主循环约 40ms，最慢 149ms（AI 推理）；若出现几百毫秒
到数秒的 `gap_ms`，`phase` 会直接指出卡在哪一步。


---

## 7. 编译与下载

- Keil MDK-ARM（ARMCC V5.06 update 5），打开 `MDK-ARM/yt_ctrl.uvprojx` 直接 Build
- 命令行：`UV4.exe -b MDK-ARM\yt_ctrl.uvprojx -j0 -o build.log`
- 下载可用 ST-Link（SWD）：`-c port=SWD mode=HOTPLUG` 可避免复位打断 USB 枚举
- 当前资源占用：Code≈18.9KB，RO-data≈460B，RW-data≈124B，ZI-data≈4.8KB

> 改动 `.uvprojx` 或让 CubeMX 重新 Generate Code 之前**先关掉 Keil**，否则 Keil 会用内存里的旧状态覆盖工程文件。

---

## 8. PC 端联调工具

`tools/` 下（需要 `pip install pyserial`）：

| 脚本 | 用途 |
|------|------|
| `pc_target_sender.py` | PC 冒充 K230 往 STM32 发坐标帧，测 LED 亮灭 |
| `k230_to_stm32_bridge.py` | 把 K230 的 COM 口数据过滤后转发给 STM32 的 COM 口 |
| `test_target_frame.py` | 帧生成/解析的纯主机侧自测（含反例 + 复位重同步用例） |

```bash
python tools/pc_target_sender.py --list
python tools/pc_target_sender.py COM19               # auto：3s 发 / 1s 静默
python tools/pc_target_sender.py COM19 --mode hit    # 一直发，LED 常亮
python tools/test_target_frame.py
```
