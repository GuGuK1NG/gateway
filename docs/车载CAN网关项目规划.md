# 车载 CAN-以太网边缘网关（RK3568）— 项目规划

> 面向 **2027 届校招 / 嵌入式软件（Linux 应用 & 中间件方向）** 的简历项目
> 定位：一条真实数据流把「并发基础设施 + SocketCAN + IPC 中间件 + 协议栈调优」全部串起来
> 建议节奏：**10 周出可写简历版本**（骨架 + 你填实现，每周 15–20h），12–14 周出完整版
> 开发环境：VMware Ubuntu（见 [开发环境与协作模式.md](开发环境与协作模式.md)）

---

## 0. 结论先行

| 项 | 内容 |
|---|---|
| 项目名 | 基于 RK3568 的车载 CAN-以太网边缘网关 |
| 一句话 | CAN 采集 → DBC 信号解析 → 无锁队列/线程池 → SOME/IP 事件组播 → 双千兆以太网，全链路可压测、有量化数据 |
| 技术栈 | C++17 / Linux / SocketCAN / epoll / SOME/IP / ZeroMQ / CMake / GTest / perf |
| 硬门槛 | 一块 RK3568（**1 路 CAN 就够**）+ 1 个 USB-CAN 适配器（见 §1.2，采购细节见 [采购清单.md](采购清单.md)） |
| 预算 | 约 ¥200–500（板子已有，只需补 USB-CAN + 线材） |
| 简历价值 | 能讲透「为什么这么设计」的工程级项目，而不是教程复现 |

**为什么选这个场景**：你列的四个学习点单独做都是 demo。只有绑在有真实数据流的场景里，每个模块才有存在的理由，面试官才有东西可问，你才有数据可写。

### 0.1 你的学习内容 → 项目落点对照

| 核心学习内容 | 项目里的落点 | 简历关键词 |
|---|---|---|
| C++ 多线程高并发框架 | M1 自研基础库 | 无锁队列 / 内存序 / 线程池 / 拒绝策略 |
| 日志库 | M1.3 异步日志 | 双缓冲 / 无锁前端 / 轮转 / CRASH 兜底 |
| 异步队列 | M1.1 + M3.3 | SPSC / MPMC / 有界背压 / HWM |
| 网络协议栈调优 | M3.4 + M5 | epoll ET / RPS / 中断亲和 / 缓冲区调优 |
| CAN 总线 / SocketCAN | M2 采集层 | raw socket / recvmmsg / bus-off 自恢复 / CAN FD |
| SOME/IP | M3.2 协议层 | 报文头 / 序列化 / 事件订阅 / SD 服务发现 |
| ZeroMQ | M3.3 进程间 | PUSH-PULL / ipc / 背压 |
| ROS2 概念 | 面试对比项，不落地 | pub-sub / DDS 与 SOME/IP 差异 |

> ⚠️ ROS2 不要硬塞进项目。你投的是车载方向，SOME/IP 才是主线；ROS2/DDS 只在面试被问「你了解其他中间件吗」时做对比回答，写进简历反而显得方向不清。

---

## 1. 硬件：怎么配最划算

### 1.1 为什么 i.MX6ULL 不能当主力板

| | i.MX6ULL（你现有） | RK3568（主力） |
|---|---|---|
| CPU | 单核 Cortex-A7 @528/792MHz | 4×Cortex-A55 @2.0GHz |
| 网口 | 百兆 ×1 | 千兆 ×2（原生 GMAC） |
| CAN | 2×FlexCAN（看底板是否引出收发器） | CAN-FD 控制器（核心板 ≤3 路，底板通常引出 1 路） |
| 能讲的故事 | 「单线程收帧转发」 | 「高并发 + 双千兆吞吐」 |

结论：**i.MX6ULL 可以留着当第二个 CAN 节点**（前提是底板焊了 CAN 收发器并引出），主力平台是 RK3568。

### 1.2 为什么必须有第二个 CAN 节点（最容易踩的坑）

> **通道 ≠ 节点，这是最容易混的一对概念。** 板子只有 1 个 CAN 通道（`can0`），但 CAN 网络只需要**同一条总线上有 2 个设备**就能通信。所以「1 路 CAN + 1 个 USB-CAN」就是完整链路，**不需要第二路 CAN**。详见 [采购清单.md](采购清单.md) §0。

CAN 是「边发边听」的总线：发送方在 ACK 位必须收到**至少一个其他节点**的应答，否则每帧都判 ACK Error，TEC 累加到 255 直接进入 **bus-off**。

- 单板自测只能用 `loopback` 模式（`ip link set can0 type can loopback on`），但那是自发自收，**不算真实链路**，延迟和丢帧数据都不能写进简历。
- 所以：`RK3568(节点A) ↔ USB-CAN(节点B)` 是标配，两条线 CANH/CANL + 共地，两端 120Ω 终端电阻。

### 1.3 采购总览

> 完整可下单版（型号、搜索关键词、避坑表、接线图、实测确认步骤）见 [采购清单.md](采购清单.md)。下表只是总览。

| 物品 | 作用 | 预算 | 备注 |
|---|---|---|---|
| RK3568 开发板 | 主力平台 | **已有** | 你手上这块：底板 1 路 CAN + 双千兆 + USB2.0×2 |
| USB-CAN 适配器 | 第二 CAN 节点 + PC 侧发帧 | ¥100–250 | 认准 Linux socketcan 驱动（gs_usb/candleLight） |
| 双绞线/杜邦线 + 120Ω | CAN 接线 | ¥20 | |
| 网线 ×2、小交换机（可选） | 双千兆压测 | ¥0–100 | 直连 PC 也行，但双口同时测要交换机 |
| **合计** | | **约 ¥200–500** | 板子已有，只补 USB-CAN 和线材 |

**你已经有的板子**：迅为 iTOP-RK3568（4×A55 @2GHz / 双千兆 RJ45 / 底板 CAN 1 路 / USB2.0×2 + USB3.0×1 / 内核 4.19）。核心板规格是 `CAN ≤3，支持 CAN-FD 到 8Mbps`，底板只引出 1 路——**不影响项目**，原因见 §1.2。

**不需要再买的**：RK3588、树莓派、NanoPi R5S/R5C、第二块 RK3568、ZLG/Kvaser 分析仪。理由见 [采购清单.md](采购清单.md) §3.3。

**上手前确认两件事**（各 5 分钟）
1. 双千兆是否为 SoC 原生 GMAC——`ethtool -i eth0` 的 driver 不能是 `ax88179`/`r8152` 这类 USB 网卡驱动，否则跑不满千兆、压测数据失真；
2. 板子内核有没有 `gs_usb` 模块——`modprobe gs_usb`，决定将来能不能把 USB-CAN 插板子扩出 `can1`。

### 1.4 开发顺序

板子已经在手，但 M1 基础库和 M2 的大部分逻辑仍建议**先在虚拟机里写**：`modprobe vcan` → `ip link add dev vcan0 type vcan` → `ip link set up vcan0`，代码里设备名走配置，上板只改一行。

**先把基础设施压出数据，再上板**——否则你会在「板子上跑不动」和「代码写错了」之间反复折腾，而这两件事的排查手段完全不同。

---

## 2. 系统架构

### 2.1 v1：单进程多线程（先跑通这个）

```
 PC / 虚拟机侧                          RK3568 (Linux, 4×A55)
┌────────────────┐              ┌──────────────────────────────────────────────┐
│ CAN 帧发生器    │  USB-CAN     │  can0 ─┐                                     │
│ (python-can)   ├─────────────►│  can1 ─┤  ← 可选，1 路也完整              │
└────────────────┘              │        ▼                                     │
                                │  ┌───────────────┐                           │
┌────────────────┐              │  │  CAN RX 线程   │  epoll + recvmmsg 批量收  │
│ SOME/IP 压测端  │   eth0/eth1  │  └───────┬───────┘                           │
│ (C++ 多线程)    ├─────────────►│          │ SPSC 无锁队列                     │
└────────────────┘              │          ▼                                   │
                                │  ┌───────────────┐    ┌──────────────────┐   │
                                │  │ worker 线程池  │───►│ SOME/IP 编码/事件组│   │
                                │  │ DBC 解码 + 路由 │    └────────┬─────────┘   │
                                │  └───────┬───────┘             │             │
                                │          │                     ▼             │
                                │          │            ┌──────────────────┐   │
                                │          │            │ IO 线程 主从Reactor│   │
                                │          │            │ epoll ET + 写队列  │   │
                                │          │            └────────┬─────────┘   │
                                │          ▼                     │             │
                                │  ┌───────────────┐      eth0 ──┴── eth1      │
                                │  │ 异步日志后端   │                            │
                                │  └───────────────┘                            │
                                │  统计线程 → /metrics (Prometheus 文本)         │
                                └──────────────────────────────────────────────┘
```

**线程模型**（每个线程的职责要能一句话说清，面试必问）

| 线程 | 数量 | 职责 | 关键点 |
|---|---|---|---|
| CAN RX | 1 / 网卡 | epoll 等数据 → recvmmsg 批量收 → 打时间戳 → 入队 | 非阻塞、批量、不当场解析 |
| CAN TX | 1 | 从发送队列取帧 → write | 与业务解耦，EAGAIN 走 EPOLLOUT |
| worker | = 物理核数 | DBC 解码、路由、SOME/IP 序列化 | CPU 亲和到 core2-3 |
| IO | 1 + N | 主从 Reactor，每线程独立 epoll | EPOLLONESHOT |
| 日志后端 | 1 | 批量取日志 → 格式化 → 落盘 | 独占一个核或降优先级 |
| 定时器/统计 | 1 | 周期事件推送、指标聚合 | 时间轮或最小堆 |

### 2.2 v2：多进程（进阶，面试加分）

```
can_collector 进程 ──ZMQ PUSH/PULL (ipc://)──► gateway 进程 ──► eth0/eth1
   (独占 CAN，可设 SCHED_FIFO)                  (CPU 隔离到 core2-3)
```

**拆进程的理由（这三条要背下来）**：
1. **故障隔离**：CAN 侧异常（bus-off 风暴、驱动卡死）不拖垮网络侧；
2. **独立重启**：采集进程挂了只重启它，连接不掉；
3. **CPU 隔离**：把实时性要求高的 CAN 采集绑到独占核，避免被协议栈软中断抢占。

代价：多一次跨进程拷贝（约 +5–20µs），以及要处理背压和重连。**先做 v1，v2 有时间再做**——但「为什么拆」的答案必须能讲。

---

## 3. 模块拆解

> 每个模块给：目标 / 关键技术点 / 验收标准。验收标准就是面试时你说「我做完了」的依据。

### M0 环境与工具链（2–3 天）

- 交叉编译：`aarch64-linux-gnu` 工具链 + CMake `toolchain.cmake`；第三方库（ZMQ/fmt/gtest）交叉编译或静态链接
- 部署：`scp`/`rsync` 推文件到板子，systemd unit 托管开机自启
- 调试：`gdbserver` + `gdb-multiarch`；`perf`（最好用带符号的内核）
- CAN 工具：`can-utils`（`candump` / `cansend` / `cangen` / `canbusload`）、`iproute2`
- 虚拟总线（虚拟机内）：`modprobe vcan; ip link add dev vcan0 type vcan; ip link set up vcan0`

**验收**：板上 `can0` 配成 500kbps，能收到 USB-CAN 发来的帧并打印。

```bash
ip link set can0 type can bitrate 500000 restart-ms 100
ip link set can0 up
candump -ta can0
```

---

### M1 高并发基础库（1.5–2 周）★ 技术含量最高

> 这一块决定你简历的「深度」上限。别抄，要能白板画出来。

#### M1.1 有界无锁队列
- **SPSC**：2 个原子游标 + 容量取 2 的幂 + 位掩码取模；`alignas(64)` 把 head/tail 分到不同 cache line 消除 **false sharing**；`memory_order_acquire/release` 而非 seq_cst
- **MPMC**：Vyukov bounded queue（每槽一个 sequence 号）
- **基线对比**：`mutex + condition_variable` 有界队列，同场景跑 benchmark
- **要能回答**：为什么 release 够用？为什么需要 padding？为什么容量要 2 的幂？

#### M1.2 线程池
- 固定 / 动态两种；任务队列有界
- **拒绝策略三选一**：阻塞调用者 / 丢弃并计数 / 调用者执行（要说清各自适用场景）
- 优雅关闭：停止接入 → drain 队列 → join
- **异常隔离**：单个任务抛异常不能带走 worker 线程
- 工程细节：`pthread_setname_np` 命名、`pthread_setaffinity_np` 绑核、栈大小、线程本地存储

#### M1.3 异步日志库
- **前端**（业务线程）：只做 memcpy 结构化头部 + 参数进**每线程 SPSC ring**，绝不在业务线程做格式化
- **后端**：批量取 → 格式化 → `writev` 落盘；双缓冲或 ring + 水位告警
- 轮转：按大小/按天，保留 N 个，异步删除
- **兜底**：同步模式开关；FATAL 级别直接 `write(2)` 保证崩溃前落盘
- 对比基线：`spdlog` async / `glog`，同场景压测

#### M1.4 定时器（便宜且有用）
- 时间轮或最小堆；用于周期事件推送、SOME/IP-SD 的 TTL 递减、超时重传

#### M1.5 工程化
- GTest 单测（队列边界、池关闭、日志轮转）
- Google Benchmark 出数据表
- ASan / TSan 各跑一遍（**TSan 跑无锁代码是面试加分项**）

**验收**：README 里有一张 benchmark 表格（线程数 × 吞吐 × P99），并附「无锁 vs mutex」对比结论。

---

### M2 SocketCAN 采集层（1 周）

| 技术点 | 具体做法 |
|---|---|
| 套接字 | `socket(PF_CAN, SOCK_RAW, CAN_RAW)` + `ioctl(SIOCGIFINDEX)` + `bind(sockaddr_can)` |
| 过滤 | `CAN_RAW_FILTER` 只收关心的 ID（降 CPU，别全收） |
| 错误帧 | `CAN_RAW_ERR_FILTER` 收错误帧 → 统计 error-warning / error-passive / **bus-off** |
| CAN FD | `CAN_RAW_FD_FRAMES`，`struct canfd_frame`（先确认板子驱动支持） |
| 批量收 | `recvmmsg()` 一次 16–32 帧，显著减少 syscall 次数 |
| 时间戳 | `SO_TIMESTAMPNS` 拿**内核收包时刻**算延迟，而不是用户态读到的时刻 |
| bus-off 恢复 | `restart-ms` 自动恢复，或 netlink 监听后 `ip link set can0 up`；统计恢复次数 |
| 发送 | 有界发送队列 + 独立 TX 线程；`EAGAIN` → 注册 `EPOLLOUT`；`ENOBUFS` 重试策略 |
| 丢帧统计 | `/sys/class/net/can0/statistics/rx_dropped`、`rx_over_errors` |

**DBC 解析（自己写最小实现，很加分）**
- 解析 `BO_`（报文）与 `SG_`（信号）行，得到 start bit / length / factor / offset / 字节序
- 字节序：Intel（小端）/ Motorola（大端）位提取不同，这里是经典坑
- 物理值 = `raw * factor + offset`
- 别追求完整 DBC 规范，支持你用的那 10 个信号就够

**验收**：500kbps、1000 帧/s 连续跑 1 小时零丢帧；拔掉对端能检测 bus-off 并自动恢复；错误计数器与 `ip -s -d link show can0` 对得上。

---

### M3 网络与协议层（1.5–2 周）

#### M3.1 epoll Reactor
- 主从 Reactor：1 个 accept 线程 + N 个 IO 线程，每线程一个 epoll
- **ET 模式三件事**：fd 必须非阻塞、必须循环读到 `EAGAIN`、多线程共享时用 `EPOLLONESHOT`
- 写缓冲：注册/注销 `EPOLLOUT`，避免忙等
- 粘包：SOME/IP 头里自带 Length，直接定长解析
- 连接管理：心跳、空闲超时、最大连接数、优雅关闭（先 `shutdown(SHUT_WR)` 再关）

#### M3.2 SOME/IP 子集实现

**16 字节报文头**

| 字段 | 长度 | 说明 |
|---|---|---|
| MessageID | 4B | ServiceID(2B) + MethodID(2B) |
| Length | 4B | 从 RequestID 起算的长度 |
| RequestID | 4B | ClientID(2B) + SessionID(2B) |
| ProtocolVersion | 1B | 通常 0x01 |
| InterfaceVersion | 1B | 服务接口版本 |
| MessageType | 1B | 0x00 REQUEST / 0x02 NOTIFICATION / 0x80 RESPONSE / 0x81 ERROR |
| ReturnCode | 1B | 0x00 OK |

**实现范围（务实版）**
1. 序列化：大端序、4 字节对齐、string/array 长度前缀
2. 方法调用：REQUEST → RESPONSE（TCP 或 UDP 单播）
3. 事件：客户端 `SubscribeEventgroup` → 服务端按周期推 `NOTIFICATION`（UDP）
4. **SOME/IP-SD（进阶）**：UDP 30490，`OfferService` / `FindService` / `SubscribeEventgroup`，TTL 与 reboot flag

> **硬证据**：用 Wireshark 的 SOME/IP dissector 抓包，能正确解析出你的字段——这比你说一百句「实现了 SOME/IP」都管用，把截图放 README。

#### M3.3 进程间中间件（v2）
- ZMQ `PUSH/PULL` over `ipc://` 做采集→网关；`PUB/SUB` 做多消费者
- 背压：`ZMQ_HWM` 设上限，满了的行为要观察并记录
- **对比实验**（面试神器）：裸 `socketpair` vs ZMQ vs 共享内存 ring，各测延迟/吞吐

#### M3.4 网络协议栈调优

| 层次 | 手段 |
|---|---|
| Socket 选项 | `TCP_NODELAY`、`SO_REUSEPORT`（每核一个 listener）、`SO_RCVBUF/SNDBUF`、`TCP_QUICKACK`、`SO_BUSY_POLL`（可选）、`IP_TOS` 打 QoS |
| 内核参数 | `net.core.rmem_max/wmem_max`、`netdev_max_backlog`、`somaxconn`、`tcp_max_syn_backlog` |
| 多核分发 | **RPS/RFS**（`/sys/class/net/eth0/queues/rx-0/rps_cpus`）、**XPS**、**IRQ 亲和**（`/proc/irq/N/smp_affinity`） |
| 隔离 | 把 CAN 硬中断、网卡硬中断分到不同核，worker 再绑另外的核 |
| 双网口 | 单路 CAN 输入按 CAN ID / 客户端 hash 分流到 `eth0`/`eth1`；有 `can1` 时按通道绑定网口 |

> 注意：`SO_RCVBUF` 超过 `rmem_max` 会被内核静默截断到上限——这是经典坑，要写进文档。

**验收**：压测报告 v1（吞吐 / P50-P99-P999 / CPU / 丢包）。

---

### M4 可靠性与可观测性（1 周）

- **配置**：JSON/YAML 启动加载；`SIGHUP` 热重载（只重载可热更的项，说清哪些不能热更）
- **优雅退出**：`SIGTERM` → 停接入 → drain → flush 日志 → 明确退出码
- **进程守护**：systemd unit，`Restart=always` + `WatchdogSec`
- **指标**：`/metrics` 文本端点（Prometheus 格式）：`rx_frames` / `tx_frames` / `dropped` / `queue_depth` / 延迟直方图分桶
- **故障注入**（必须做，面试超加分）：
  - CAN：拔线、断开对端、CANH/CANL 短接（制造 bus-off）
  - 网络：拔网线、对端不响应、慢客户端
  - 资源：磁盘写满、`stress-ng` 抢 CPU、`ulimit -n` 卡 fd
- **长稳**：8h → 24h，盯 RSS 曲线、fd 数、线程数

**验收**：24h 零崩溃；RSS 波动 < 5MB；bus-off 自恢复次数与注入次数一致。

---

### M5 性能调优与报告（1 周）

1. `perf record -g` + flamegraph 找热点（大概率在 syscall、memcpy、日志格式化、锁竞争）
2. 优化清单：批量收包 → 减少线程切换 → 用户态零拷贝 ring → 日志降级 → 锁消除 → CPU 亲和 → `SO_REUSEPORT`
3. **每次只改一个变量**，记录前后数据
4. 出图（gnuplot/matplotlib）：吞吐-延迟曲线、CPU-线程数曲线

**验收**：`docs/perf-report.md`，含 baseline vs optimized 对照表和原始数据。

---

## 4. 排期

### 4.1 十周版（你选的模式：骨架 + 自己实现）

> 自己写实现比抄代码慢 60%–80%。下面是**诚实的时间**，不是画饼。

| 周 | 任务 | 周末必须有的产出 |
|---|---|---|
| W1 | M0 环境（交叉编译上板 + vcan）+ M1.1 SPSC 队列 | 板子上跑通 hello world；SPSC 单线程测试全绿 |
| W2 | M1.1 MPMC + mutex 基线 + benchmark | 三份队列的 Mops/s 对比表（必须带 `nproc`） |
| W3 | M1.2 线程池（拒绝策略 / 优雅关闭 / 异常隔离） | 线程池测试全绿 + 任务排队 P99 |
| W4 | M1.3 异步日志（前端 ring + 后端落盘 + 轮转） | 日志吞吐 MB/s + 对业务 P99 的影响 |
| W5 | M2 SocketCAN 骨架（raw socket + filter + 非阻塞 + epoll 集成） | 板上 `can0` 收到帧并打印 |
| W6 | M2 完整（recvmmsg / 时间戳 / 错误帧 / bus-off 恢复）+ DBC 解析 | 1 小时零丢帧 + bus-off 自恢复计数对得上 |
| W7 | M3.1 epoll Reactor（主从 + ET + 写缓冲 + 优雅关闭） | 200 连接压测不崩 |
| W8 | M3.2 SOME/IP 头 + 大端序列化 + 方法调用 | Wireshark 能解析你的 REQUEST/RESPONSE |
| W9 | 事件订阅 + 双网口分流 + M3.4 调优 + 压测 v1 | 第一版吞吐/延迟表 |
| W10 | M4 可靠性 + 故障注入 + 简历 + 面试准备 | README + 压测报告 + 4 条 bullet |

**W10 之后还有时间**：SOME/IP-SD、多进程 + ZMQ 对比实验、24h 长稳——每项 +1 周。

### 4.2 五周最小可行版（时间真的很紧时）

砍掉：SOME/IP-SD、多进程 ZMQ、DBC 完整解析、双网口分流。
保留：线程池 + 异步日志 + SocketCAN 采集 + epoll + **自定义 TLV 协议**转发。
代价：简历上不能写「实现 SOME/IP」，只能写「自研 TLV 协议」——含金量明显下降，**不建议**。

### 4.3 十二至十四周完整版（加分）

在十周基础上加：SOME/IP-SD 服务发现、v2 多进程 + ZMQ 对比实验、24h 长稳、eBPF/bpftrace 观测。

---

## 5. 指标表（这些数要你自己实测，别编）

> 校招简历上每个数字都可能被追问「怎么测的」。下面这一列「测量方法」就是你的答案，也是你面试的底气。

| 类别 | 指标 | 目标值 | 测量方法 |
|---|---|---|---|
| CAN 采集 | 帧率 / 丢帧 | 1000 帧/s @500kbps，丢帧 0 | `rx_dropped` + 帧序号连续性校验 |
| 时延 | 网关内处理 P99 | < 1ms | 进程内 `CLOCK_MONOTONIC` 打点 |
| 时延 | 端到端 P99 | < 3ms | 客户端 RTT（同机回环时无时钟偏差） |
| 吞吐 | SOME/IP 事件 | ≥ 20k msg/s | 自研多线程压测客户端 |
| 并发 | 连接数 | ≥ 200 | 压测客户端 + `ss -s` |
| 基础库 | 无锁队列 | ≥ 5 Mops/s @4 线程 | Google Benchmark |
| 基础库 | 日志吞吐 | ≥ 200 MB/s；业务 P99 影响 < 10µs | Benchmark + 对比同步日志 |
| 资源 | CPU（满载） | < 60% | `pidstat -t` / `top -H` |
| 稳定 | 长稳 | 24h 0 崩溃、RSS 波动 < 5MB | 定时采样 RSS/fd/线程数 |
| 可靠性 | bus-off 自恢复 | 注入 N 次恢复 N 次 | 故障注入脚本 |

**关于跨机延迟的可信度（必看）**：两台机器时钟不同步，直接相减是错的。三条正确做法，任选其一并在文档里写明：
1. 只报**网关内处理延迟**（进程内打点，绝对可信）；
2. 报**往返 RTT**（客户端单侧计时，不涉及时钟同步），再说明单程约 RTT/2；
3. 有条件上 PTP/gPTP 同步后再测单程（车载场景正好对口，加分）。

---

## 6. 简历写法

### 6.1 项目条目

**车载 CAN-以太网边缘网关** ｜ 个人项目 ｜ C++17 / Linux / RK3568 ｜ 2026.12–2027.02

### 6.2 Bullet（4 条，`XX` 填实测值）

> - 独立设计并实现基于 RK3568 的车载 CAN-以太网网关，打通 **SocketCAN 采集 → DBC 信号解析 → 无锁队列 → SOME/IP 事件组播 → 双千兆转发** 全链路；CAN 侧 500kbps 下 1000 帧/s 采集零丢帧、网关内处理 P99 **XX µs**，网络侧支撑 **XX 个**并发客户端、**XX k msg/s** 事件吞吐。
> - 自研 C++17 高并发基础库：有界**无锁 MPMC 队列**（cache line 对齐 + acquire/release 内存序）、动态线程池、**异步双缓冲日志**；4 线程下队列吞吐 **XX Mops/s**，较 mutex 版本提升 **XX%**，日志写入对主链路 P99 影响 < **XX µs**。
> - 基于 **epoll ET + 主从 Reactor** 实现网络层，配合 `SO_REUSEPORT`、`TCP_NODELAY`、RPS/中断亲和性调优，单连接转发 P99 从 **XX ms** 降至 **XX ms**，吞吐提升 **XX%**。
> - 实现 **SOME/IP 协议子集**（报文头/大端序列化/事件组订阅）并通过 Wireshark dissector 验证；设计 **bus-off 自动恢复**、优雅退出与 Prometheus 指标导出，故障注入 + 24h 长稳压测零崩溃、RSS 波动 < **XX MB**。

### 6.3 写法要点

1. **每条的动词是「设计/实现/优化」，不是「学习/了解」**；
2. **每条至少一个数字**，数字后面能接上「怎么测的」；
3. **只写你真做过的**。面试官会顺着 bullet 往下挖三层，编的东西第三层就崩；
4. 附带 GitHub 链接 + README（架构图、benchmark 表、Wireshark 截图、perf 火焰图）——校招里这比什么都管用。

---

## 7. 面试高频题（提前准备，答案要能白板画）

**并发 / 基础库**
1. 无锁队列为什么用 `acquire/release` 而不是 `seq_cst`？什么情况下必须 seq_cst？
2. 什么是 false sharing？你的 padding 怎么加的？不加会慢多少（有数据吗）？
3. 线程池线程数怎么定？为什么不是「等于 CPU 核数」？
4. 任务队列满了怎么办？三种拒绝策略分别适合什么场景？
5. 异步日志怎么保证崩溃前的日志不丢？
6. TSan 报过什么 race？怎么修的？

**SocketCAN / CAN**
7. CAN 为什么必须有第二个节点才能发帧？
8. bus-off 是怎么产生的？TEC/REC 怎么变化？你怎么恢复的？
9. `recvmmsg` 相比循环 `read` 快在哪？一次收多少帧最优（有实测吗）？
10. CAN FD 和经典 CAN 在 socket 层的区别？
11. 你怎么保证不丢帧？丢了怎么发现？

**网络 / 协议**
12. epoll ET 和 LT 的区别？ET 为什么必须非阻塞 + 一次读完？
13. 多线程同时 epoll 同一个 fd 会怎样？`EPOLLONESHOT` 解决什么？
14. SOME/IP 为什么事件用 UDP、方法可以用 TCP？SD 的 TTL 和 reboot flag 干什么？
15. 大端序列化 + 4 字节对齐，你怎么保证跨平台一致？
16. `SO_RCVBUF` 设了 8MB 为什么没生效？（答：被 `rmem_max` 截断）
17. 双网口分流后，单核软中断打满怎么办？（答：RPS/RFS + 中断亲和 + 多队列）

**中间件 / 架构**
18. 为什么要拆成多进程？拆了之后延迟增加多少，你怎么权衡的？
19. ZMQ 的 HWM 是什么？满了之后 PUSH/PULL 两端分别什么行为？
20. SOME/IP 和 ROS2/DDS 的 pub-sub 有什么本质差异？（答：SOME/IP 是面向服务的 RPC + 事件组，服务发现靠 SD 多播；DDS 是纯数据中心的 DCPS，QoS 更丰富）

---

## 8. 避坑清单

| 坑 | 后果 | 规避 |
|---|---|---|
| 只买板子不买 USB-CAN | CAN 根本发不出帧，卡一周 | 第一件事就下单 USB-CAN |
| 用 loopback 模式测出的延迟写进简历 | 面试官一问就穿帮 | 只用真实双节点数据 |
| 压测跑在 USB 网卡上 | 数据全部失真 | 认准原生 GMAC |
| 压测时没关日志 | 吞吐被日志拖死，误判瓶颈 | 压测跑两轮：开日志/关日志 |
| 直接跑 vsomeip 就说「实现了 SOME/IP」 | 追问实现细节立刻崩 | 自己写子集，或老实写「集成 vsomeip」 |
| 端到端延迟跨机直接相减 | 时钟不同步，数字是错的 | 见 §5 三条正确做法 |
| 一上来就做 SOME/IP-SD | 拖两周还没跑通主干 | 先 REQUEST/RESPONSE + 事件，SD 最后做 |
| 追求「无锁」忽略可读性 | 代码自己都讲不清 | 保留 mutex 基线版本做对比，这才是加分点 |
| 没有 git 提交记录 | 无法证明是你写的 | 每天提交，commit message 写清做了什么、为什么 |
| 在虚拟机里吹「双口线速」 | 上行只有 1 个物理网口，数据对不上 | 见 [开发环境与协作模式.md](开发环境与协作模式.md) §3 |
| 试图加 Web UI / 数据库 / Docker | 时间全耗在无关地方 | 简历项目只留一条数据流 |

---

## 9. 加分项（时间够再做，按性价比排序）

1. **PTP/gPTP 时间同步** —— 车载刚需，和你的场景天然契合
2. **eBPF/bpftrace 观测** —— 抓 syscall 延迟、队列深度，比 print 高级一代
3. **CAN 网关路由表 + ID 映射** —— 便宜，20 行配置就能讲「网关」的本职
4. **SOME/IP-SD 服务发现** —— 让「服务」概念闭环
5. **多进程 + ZMQ 对比实验** —— 三种 IPC 的延迟/吞吐对比表，面试极好聊
6. **CI（GitHub Actions）跑单测 + ASan** —— 体现工程素养

---

## 10. 下一步

1. 本周：下单 USB-CAN（[采购清单.md](采购清单.md)），虚拟机里 `vcan` 跑通 M1.1 无锁队列
2. 建仓库：`src/`（`base/` `can/` `net/` `someip/` `app/`）、`tests/`、`bench/`、`docs/`、`cmake/`
3. 先写 `CMakeLists.txt` + 一个 `candump` 等价程序上板，把工具链打通再谈架构

> 硬件到位前，M1 全模块 + M2 逻辑 + M3 的 Reactor 都能在虚拟机里用 vcan 写完，不要等板子。
