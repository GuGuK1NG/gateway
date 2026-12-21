# 架构总纲

> **这是稳定文档，不是步骤指引。** 步骤和需求看 `docs/M3.2.x_*.md`，这里只写不随功能变化的结构性结论。
> 新增模块、改依赖方向、改线程模型时，必须同步更新本文。
> 设计/规划/学习文档统一在 `docs/`（已入 git）。

最后更新：2026-12-18（M3.2.6 协议返工前）

---

## 1. 分层与依赖规则

```
┌──────────────────────────────────────────────────────┐
│ app/      CLI、线程启动、传输适配器胶水、打印            │
└───────────────────────┬──────────────────────────────┘
                        │
┌───────────────────────▼──────────────────────────────┐
│ core/     单线程事件循环：拥有全部 SOME/IP 运行期状态    │
│           ServiceServer / EventPublisher / SD /       │
│           每-Peer Framer / 信号→事件映射               │
└───────────────────────┬──────────────────────────────┘
                        │
┌───────────────────────▼──────────────────────────────┐
│ someip/   协议逻辑（纯逻辑，不碰 socket、不碰线程）      │
│           message / service / client / event /        │
│           framer / sd                                 │
└───────────────────────┬──────────────────────────────┘
                        │
        ┌───────────────┴───────────────┐
        │                               │
┌───────▼────────┐            ┌─────────▼────────┐
│ can/  采集+解码 │            │ net/  TCP/UDP 传输│
└───────┬────────┘            └─────────┬────────┘
        └───────────────┬───────────────┘
                ┌───────▼────────┐
                │ base/  基础设施 │
                │ 队列/线程池/PeerId│
                └────────────────┘
```

### include 规则矩阵（谁能包含谁）

| 模块 | 允许依赖 | **禁止依赖** |
|---|---|---|
| `base/` | 无 | 一切上层 |
| `can/` | base | net, someip, core, app |
| `net/` | base | can, someip, core, app |
| `someip/` | **base** | **net, can, core, app** |
| `core/` | base, can, someip | **net**（传输由 app 注入） |
| `app/` | 全部 | — |

**两条最容易违反、必须人工检查的规则**：

1. **`someip/` 不得 include `net/`**
   —— 协议层不知道字节从哪来。`PeerId` 放在 `base/` 正是为了这条。
2. **`core/` 不得 include `net/`**
   —— core 只产出 `Outbound{PeerId, bytes}`，由 app 决定走 TCP 还是 UDP。
   否则将来加 UDP 时要改 core。

---

## 2. 线程归属（**最重要的一节**）

### 原则

> **全部 SOME/IP 运行期状态由 core 独占，只在主线程被访问。零锁。**

这不是"约定"，是结构约束：其他线程**拿不到** core 的对象，只能通过队列投递事件。

### 线程表

| 线程 | 拥有的东西 | **禁止做的事** |
|---|---|---|
| **主线程** | core 全部状态、can 采集器、事件循环 | 直接读写 socket |
| **TCP IO 线程** | `TcpServer` 内部（由 M3.1 保证） | **碰任何 core 状态** |
| **CAN 采集线程** | CAN socket、`SpscQueue` 生产者端 | **碰任何 core 状态** |
| **UDP 线程**（M3.2.8） | UDP socket | **碰任何 core 状态** |

### 跨线程通信：只允许通过队列

| 方向 | 队列 | 元素 |
|---|---|---|
| TCP IO → core | MPMC | `PeerEvent{PeerId, kind: Connected/Data/Closed, bytes}` |
| CAN 采集 → core | SPSC（已有） | `CanFrame` |
| UDP → core | MPMC | `PeerEvent` |
| core → 传输 | 出站队列 / 直接调用 | `Outbound{PeerId, bytes}` |

**为什么这样设计**：

- 队列元素**有序**，天然保证 `connect → data → close` 不乱序
- core 内零锁，不需要"记得加锁"
- **MPMC / SPSC / 线程池从"只在测试里用"变成产品链路的一部分**

### 传输层的约束

`TcpServer::send()` 由文档保证线程安全（内部有锁），所以 core 产出的 `Outbound` 可以由主线程直接调用发送。
**但反方向不成立**：`on_frame` / `on_stream` 回调跑在 IO 线程，回调里**只能入队**，不能碰 core。
`on_close` 正常也在 IO 线程，但 **`TcpServer::stop()` 会在调用 `stop()` 的线程（主线程）里回调 `on_close`**——
app 的回调必须线程安全，且停机期队列满时允许丢弃控制事件（否则与主线程等待 `stop()` 形成死锁）。

**版本单一写入点**：`ServiceServer` 与 `EventPublisher` 各有一张服务版本表；**只有 core 的 `init()` 内唯一写入点（`configure_service(service, version)` 语义，当前内联）可以同时写两张表**，其余模块不得分别注册同一服务。

---

## 3. 三条数据流

### 流 1：CAN → SOME/IP 事件（主战场）

```
CAN 总线
  → can/CanCollector（采集线程）→ SpscQueue
  → core 主循环取帧 → can/DbcDatabase::decode → vector<DecodedSignal>
  → core/SignalEventTable：信号 → 事件 MessageId + 序列化方式 + 周期
  → someip/PayloadWriter 序列化 → someip/EventPublisher::publish
  → vector<Delivery{PeerId, Message}>
  → 编码（someip/encode_message）→ Outbound
  → app 按 PeerId 的传输类型发出去
```

### 流 2：TCP 方法调用（诊断/查询）

```
TCP IO 线程 recv → 入队 PeerEvent{Data}
  → core：per-Peer Framer 分帧 → decode_message
  → 若 MessageId == SD 报文 → someip/sd 解析（控制面）
  → 否则 someip/ServiceServer::handle → RESPONSE/ERROR
  → 编码 → Outbound → app 发回原 Peer
```

### 流 3：SD 订阅（M3.2.9）

```
UDP 30490 收到 SD 报文（NOTIFICATION, 0xFFFF:0x8100）
  → core：someip/sd 解析出 entries
  → 订阅类 entry → EventPublisher::subscribe(PeerId, SubscriptionKey)
  → Offer/Find 类 entry → SD 状态机（M3.2.9）产生动作
```

---

## 4. 模块契约入口

| 想知道什么 | 先读哪个头 |
|---|---|
| 无锁队列怎么用 | `base/spsc_queue.h` / `base/mpmc_queue.h` |
| 对端标识 | `base/peer_id.h` |
| CAN 帧结构 | `can/can_frame.h` |
| DBC 解码 | `can/dbc.h` |
| SOME/IP 报文格式 | `someip/message.h`（**16 字节头 + Length 语义在这里**） |
| 方法路由 | `someip/service.h` |
| 请求生命周期 | `someip/client.h` |
| 事件订阅/发布 | `someip/event.h` |
| 字节流分帧 | `someip/framer.h` |
| SD 报文解析 | `someip/sd.h` |
| TCP 传输 | `net/tcp_server.h` |
| 应用核心 | `core/someip_gateway.h` |

---

## 5. 词汇表

| 术语 | 含义 | 注意 |
|---|---|---|
| `PeerId` | 跨传输的对端标识（不透明） | **不要**把它当 ConnectionId 用 |
| `MessageId` | Service ID(16) + Method/Event ID(16) | 32 位值 |
| `SubscriptionKey` | {service, instance, eventgroup} 三元组 | eventgroup **属于**某个服务实例 |
| `eventgroup` | 一组事件的订阅单元 | 不是全局命名空间 |
| `instance` | 服务实例 ID | `0xFFFF` 通配**只属于 FindService** |
| `interface_version` | 服务的**主**版本号 | **服务级**，一个 Service ID 只有一个 |
| TTL | SD entry 的有效期（秒） | `0xFFFFFF` 永久；`0` = 停止/退订 |
| `Delivery` | 一次投递 {PeerId, Message} | 事件层产出，传输层消费 |
| `Outbound` | {PeerId, 已编码字节} | core 产出，app 消费 |

---

## 6. 传输规则

| 项 | 规则 |
|---|---|
| **TCP** | 字节流，**必须分帧**；用 SOME/IP 自己的 `Length` 字段（不走额外长度前缀） |
| **UDP** | 一个数据报 = 一条 SOME/IP 报文，**不需要分帧** |
| **SD** | **只走 UDP，端口 30490**；Message ID `0xFFFF:0x8100`；类型 NOTIFICATION |
| 事件报文 | Client ID 必须 `0x0000`；Session ID `0x0000` |
| 方法报文 | Client ID / Session ID 由客户端分配，服务端原样回显 |
| **PeerId 编码** | TCP：`make_peer_id(TransportKind::Tcp, ConnectionId)`；UDP：`make_peer_id(TransportKind::Udp, endpoint_key)`。**裸 `ConnectionId` 不得当 `PeerId`**（`is_valid_peer_id` 会拒绝） |
| **ID 范围** | service `0x0001..0xFFFE`；instance 本地 `0x0001..0xFFFE`（`0xFFFF` 通配仅 FindService）；method `0x0001..0x7FFF`；event `0x8000..0xFFFE`；eventgroup `0x0001..0xFFFE`（常量见 `someip/message.h`） |
| 事件订阅（M3.2.7） | 无 SD 时用**静态订阅**（`Config::static_subscriptions`）：每个 Peer 连接即订阅配置的 key；SD 动态订阅在 M3.2.9，两条路径并存（SD 是规范可选的） |

> **TCP 分帧的现实问题**：M3.1 的 `TcpServer` 用 `[4B 长度][payload]`。
> M3.2.7a 已加 `Options::framing = Raw`（`on_stream` + 跨线程 `close()`），上层用 `Framer` 按 SOME/IP 的 `Length` 分帧；
> 默认值仍为 `LengthPrefix`，M3.1 的 89 checks 保持全绿。

---

## 7. 决策记录（ADR）

| # | 决策 | 理由 | 日期 |
|---|---|---|---|
| 1 | **不做虚基类传输抽象** | TCP 有连接、UDP 没有；统一接口要捏造假概念，实现里全是特例分支。共享的是"Message 进 / Message 出"，已在 someip 层 | 12-18 |
| 2 | **`PeerId` 放 `base/`** | 跨 TCP/UDP 共用；放在 net 会让 someip 反向依赖传输层 | 12-18 |
| 3 | **SD 独立成 `someip/sd.{h,cpp}`** | 控制面 ≠ 数据面；有独立不变量（entry 类型×字段有效性、长度校验）；M3.2.9 会在这里长状态机 | 12-18 |
| 4 | **core 单线程事件循环** | IO 线程、CAN 线程、UDP 线程都会碰 SOME/IP 状态，靠加锁会推翻"纯逻辑层无锁"的设计前提。线程封闭是结构约束，不是纪律 | 12-18 |
| 5 | **Interface Version 服务级** | 规范如此；绑在方法上会让同一服务出现两个版本，客户行为不可预测 | 12-18 |
| 6 | **事件报文 Client ID = 0** | SWS_CM_10291；填订阅者 ID 会被 Wireshark 一眼看出 | 12-18 |
| 7 | **订阅键 = {service, instance, eventgroup}** | eventgroup 属于服务实例，只按 group 做键会跨服务串台且测试难发现 | 12-18 |
| 8 | **不为一行 map 建类** | `StreamDemux` 教训：建类前先问"它有独立的不变量需要守护吗"。per-Peer Framer 的 map 是 core 的成员，不单独成类 | 12-18 |
| 9 | **配置表先用 C++ 静态表，M4 再做 JSON** | M3.2.7 的目标是打通链路；同时引入配置解析和协议实现会让调试分不清是哪边的错 | 12-18 |
| 10 | **M3.2.7 用静态订阅模式** | SOME/IP 的 SD 是规范可选的；无 SD 部署时订阅关系静态配置。先用静态订阅打通数据面，M3.2.9 再接 SD 动态订阅，两条路径并存 | 12-20 |
| 11 | **设计文档入仓 `gateway/docs/`** | 文档在仓库外 → `git diff` 看不到、clone 会丢、契约漂移只能靠人记。入仓后 `check.sh` 可机械检查"docs 被 git 跟踪" | 12-20 |
| 12 | **ID 范围/保留值与订阅校验在 someip 层做** | 0x0000/0xFFFF 等保留值、实例不匹配、组不存在都是"永不投递/不可解释"的状态；在 `ServiceServer`/`EventPublisher` 拒绝，避免 M3.2.9 的 SD 层重复判断 | 12-20 |

---

## 8. 演进路线

| 阶段 | 内容 | 架构影响 |
|---|---|---|
| M3.2.6 | 协议返工（服务级版本、SD 解析、事件报文） | 只动 someip 内部 |
| M3.2.7 | **core 落地** + TcpServer Raw 模式 + demo 整合 | 新增 core 层；MPMC 进入产品链路 |
| M3.2.8 | UDP 适配器 | 新增 `net/udp_server`；app 的路由表按 PeerId 分发 |
| M3.2.9 | SD 状态机 + Option 解析 | 在 `someip/sd` 上长状态机，core 提供 `on_tick` |
| M4 | 上板：真实 CAN、可靠性、JSON 配置 | 配置层进入 core |
| M5 | 性能报告、README 校准 | 无结构性变化 |

---

## 9. 维护规则

1. **改依赖方向 = 改本文**，不允许代码先改、文档后补
2. **新增模块前先问**：它有独立的不变量需要守护吗？（`StreamDemux` 的教训）
3. **涉及外部规范的字节布局，写之前必须查原文**，不得凭记忆（SD 连错两次的教训）
4. **每次架构变更后跑 auditor 体检**