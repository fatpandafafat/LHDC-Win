# 0.8.8-r24：媒体线程减负、统计查询不再排队、MTU 679 来源

2026-12-14，OPPO Enco X4，Intel 蓝牙适配器，48 kHz / 24 bit，固定 800 kbps。组件 0.8.8-r24（传输驱动包 0.8.8.22，音频驱动包 0.8.8.15，测试签名）。Release 构建与 12 项 CTest 全部通过，传输驱动带 WDK 代码分析构建通过。**尚未在本机部署**：本机账户不是管理员，`C:\Program Files\LHDC-Win` 对普通用户只读，服务以 SYSTEM 运行，无法替换服务或驱动，因此没有改动后的实机数据。

## 1. 现状基线（改动前，当前 r23 服务）

用 `service.jsonl` 按会话统计（工具：`scripts/analyze_glitches.py`）。

| 会话 | 时长 | 包/秒 | 恢复次数 | 每分钟 | 丢弃音频 | `max_log_us` | `brb_max` |
|---|---:|---:|---:|---:|---:|---:|---:|
| A | 1208 s | 199.3 | 24 | 1.19 | 4.2 s | 125 ms | 303 ms |
| B（拥塞） | 490 s | 182.5 | 243 | 29.7 | 42.8 s | **841 ms** | 401 ms |
| C（拥塞） | 604 s | 189.7 | 178 | 17.7 | 31.3 s | **442 ms** | 401 ms |
| D | 1290 s | 199.4 | 22 | 1.02 | 3.9 s | 130 ms | 401 ms |
| E（本次实时会话） | 1071 s | 200.0 | **0** | 0 | 0 | 66 ms | 401 ms |

同一档位、同一台机器，会话之间差了两个数量级，说明主导因素是无线环境；软件能做的是不在拥塞时再给自己添堵。

### 找到的两个软件阻塞

1. **统计查询排在媒体发送后面**。`driver_pending` 在所有会话里从未超过 3，而在途上限是 4。原因是服务每秒发一次 `IOCTL_LHDC_QUERY_INFO`，驱动把它转发进媒体队列，媒体队列一次只交出 4 个请求、每个请求要等蓝牙完成才释放名额。查询于是排在之前所有发送后面，期间媒体线程整个停住：拥塞会话里这一步最长 841 ms，远超 200 ms 的 PCM 队列。同样的问题也存在于信令通道：顺序队列里挂着一个 3 秒超时的读请求时，信令通道的查询要等它完成。
2. **事件日志在媒体线程上同步落盘**。服务把 `std::cout`/`std::cerr` 直接接到 `ofstream`，`media_timeline_resync`、`codec_bitrate_changed`、`media_send_stall` 等事件在媒体线程上 `WriteFile` + flush；`osyncstream` 又让所有线程（含信令监视线程的 tx/rx 记录）共用同一把锁。只有每秒进度在 r23 之前已经异步。

其余几项：

- **HFP 查询已在后台**（`HfpWatcher`，早于本次）。`max_hfp_check_us` 的 105–155 ms 是监视线程自身一次轮询的耗时，不阻塞媒体线程，本次不改，只在进度里补 `hfp_poll_failures`。
- 空间音效策略（COM，最长 14 ms）和三次注册表读取原来也在媒体线程的每秒报告里。

## 2. 改动

### 服务（`lhdc-service.exe`）

- `src/service/async_log.hpp`（新）：`AsyncLogBuffer`，接管服务的 `cout`/`cerr`。写入方只在内存里追加，完整的行交给写线程；未完成的行等到换行再交出，所以行不会被拆开或交错。队列上限 1 MB，磁盘长时间卡住时丢整行并计数，恢复后写一条 `{"event":"log_dropped","lines":N}`。退出时排空。
- `src/service/main.cpp`：`run_logged` 用 `AsyncLogBuffer` 包住日志文件。
- `src/service/stream.cpp`：新增 `StreamHousekeeping` 线程，每秒读取驱动统计、码率设置（`Profile`、`AdaptiveBitrate`、`CapabilityRevision`），每 2 秒执行空间音效策略，结果放进快照。媒体线程每秒只在短锁下复制快照。设置读取失败时快照带上异常，由媒体线程重新抛出，会话结束方式与原来一致。
- 进度新增字段：`window_send_us` / `window_pending_age_us`（本秒内最大值，每次报告清零，便于把恢复对到具体那一秒）、`max_link_query_us`、`max_spatial_us`、`max_settings_us`（后台线程的耗时，不再算在媒体线程上）、`hfp_poll_failures`。原有字段不变，`Measure-Media.ps1` 无需改。
- 驱动没换时这些改动同样有效：查询仍可能在驱动里排队，但排队的是后台线程，媒体线程不再等它。

### 传输驱动（`lhdc-transport.sys`，DriverVer 0.8.8.22）

音频驱动源码未改；重建后的二进制字节不同，DriverVer 同步升到 0.8.8.15，让 Windows 安装新包。

- `IOCTL_LHDC_QUERY_INFO` 在 `RouteControl`（并行默认队列）里直接答复：自旋锁下复制通道状态，不进通道队列，不占媒体在途名额，也不等信令通道的读请求。`AclModeWork` 的后台刷新逻辑原样搬过去。ABI 不变（仍为 4）。
- 新增仅供实验的 `HKLM\SOFTWARE\LHDC-Win\MediaRequiredOutMtu`（DWORD，默认不存在），见第 3 节。每次打开媒体通道时读取，删掉即恢复，不需要重启。
- 打开通道时用 WPP 记录双方 MTU 与 flush timeout。
- 注册表读取抽成 `ReadSettingDword`，`MediaInflightBrbs` 行为不变。

### 关于发送调度

本次没有改在途上限与发送窗口。`status.md` 的 r12 实测已经证明：在途从 4 提到 16，BRB 中位耗时从 0.5 ms 涨到 86–107 ms，丢弃率从 2.6% 涨到最高 21.7%，瓶颈在空口排队，更多并发只会让每个包多等。本次针对的是两个让媒体线程停住、发送窗口被抽干的软件原因；能否做到 1000 kbps 长时间稳定，要部署后按第 4 节测量，不能从代码推断。

## 3. MTU 679 的来源与可行性

### 证据

| 通道 | 我们提议的接收 MTU | `in_mtu`（我们收） | `out_mtu`（对端收） |
|---|---:|---:|---:|
| 信令 (AVDTP) | 672 | 672 | 672 |
| 媒体 (AVDTP) | 4096 | **4096** | **679** |

- 驱动在 `BRB_L2CA_OPEN_CHANNEL` 里把媒体通道的 `ConfigOut.Mtu` 设为 Preferred/Max 4096，结果 `in_mtu=4096`：**Windows 蓝牙栈和 Intel 适配器都没有把我们压到 679**。
- `out_mtu` 取自耳机自己的 L2CAP Configuration Request 里的 MTU 选项。按 L2CAP 规范（Core Vol 3 Part A §5.1），这个值表示「发送该选项的一方能接收的最大 SDU」，是耳机声明的接收能力，主机不能单方面调高。
- 信令通道上耳机没有给出更大的值（672 是默认值），媒体通道上它明确给了 679，说明这是耳机固件按媒体通道单独设的值。
- 679 恰好是 2-DH5 基带包（EDR 2 Mbps、5 时隙）的最大载荷（3-DH5 为 1021）。**推断**：耳机固件按 2 Mbps EDR 包规划媒体接收缓冲，可能与真无线双耳转发的抗干扰策略有关。这一点没有厂商资料佐证，属于推测。

### 对码率的影响

扣掉 14 B 头剩 665 B，只装整帧。LHDC V5 每帧 5 ms：

| kbps | 单帧包 B | 双帧包 B | 679 下每包帧数 | 包/秒 | 要两帧一包需要的 MTU |
|---:|---:|---:|---:|---:|---:|
| 500 | 328 | 642 | 2 | 100 | 已满足 |
| 800 | 516 | 1018 | 1 | 200 | ≥ 1018 |
| 1000 | 640 | 1266 | 1 | 200 | ≥ 1266 |

1000 kbps 要降到 100 包/秒，耳机需接受 ≥ 1266 B 的 SDU。LHDC 的分片标志只能把一帧拆进多个包，包速率只增不减，帮不上忙。

### 可行方案与结论

1. **主机侧强制（已加实验开关，默认关闭）**：设置 `MediaRequiredOutMtu`（如 1280）后，驱动拒绝小于该值的对端 MTU。规范允许对端随后改报更大的值，也允许它直接放弃。可能结果：
   - 耳机改报 ≥ 1280：`media_channel_open` 的 `out_mtu` 会变大，编码器与降档逻辑自动按新值装两帧，无需其他改动。
   - 耳机仍报 679 或断开：媒体通道打不开，服务每秒重试、没有声音。删掉该值后下一次打开即恢复。
   就 2-DH5 的推断而言，第二种更可能；但这是唯一能在本机直接验证的路径。
2. **在手机上对照**：在 Android 开发者选项里打开 HCI snoop，连接 Enco X4 播放 LHDC，看耳机对 A2DP 媒体通道的 L2CAP Configuration Request。若手机上也是 679，可确认是固件固定值，主机侧没有可做的事。
3. **固件**：只有耳机厂商能改。

**结论**：679 来自耳机固件声明的接收能力，不是 Windows、适配器或本驱动的限制。主机侧唯一可行的尝试是方案 1，成功概率不高；如果失败，1000 kbps 只能在每秒 200 包的前提下靠缓冲与减少软件阻塞来稳定。

### 实验步骤（需要管理员）

```powershell
reg add HKLM\SOFTWARE\LHDC-Win /v MediaRequiredOutMtu /t REG_DWORD /d 1280 /f
# 暂停再播放，让媒体通道重新打开，然后看日志：
Select-String -Path C:\ProgramData\LHDC-Win\service.jsonl -Pattern 'media_channel_open|service_audio_error' | Select-Object -Last 5
# 恢复：
reg delete HKLM\SOFTWARE\LHDC-Win /v MediaRequiredOutMtu /f
```

需要先装 0.8.8.22 传输驱动，旧驱动不读这个值。

## 4. 部署后怎么验收

1. 在 EncoDeck 里安装组件 0.8.8-r24（需要管理员，会替换服务与两个驱动）。
2. 先 800 kbps 后 1000 kbps，每档固定环境连续播放 ≥ 30 分钟，记录：
   - `driver_pending` 应能到 4（证明查询不再占名额）；
   - `max_log_us` / `max_report_us` 应降到个位数毫秒；
   - `max_link_query_us` 可以很大，那是后台线程，与断音无关；
   - 每分钟恢复次数、`window_pending_age_us` 与听感。
3. 在源码根目录运行 `python scripts/analyze_glitches.py C:/ProgramData/LHDC-Win/service.jsonl 3` 按会话汇总，与第 1 节基线对比。注意环境波动很大，同一档位要多跑几次。
