# gateway

RK3568 车载 CAN-以太网网关。当前进度：**M3.2.7 整合进行中（7a/7b/7c app + E2E 完成；Wireshark 截图待重做）**；下一步 M3.2.8 UDP / M3.2.9 SD 状态机。

> 架构见 [ARCHITECTURE.md](ARCHITECTURE.md)；设计/学习文档在 [docs/](docs/)；已完成/未完成能力见文末「已实现矩阵」。

---

## 目录结构

```
gateway/
├── CMakeLists.txt
├── ARCHITECTURE.md              分层 / 线程归属 / 依赖规则 / ADR（稳定文档）
├── docs/                        设计、规划、学习文档（全部入 git）
├── cmake/toolchain-aarch64.cmake
├── include/gateway/
│   ├── base/                    无锁队列、线程池、PeerId
│   ├── can/                     SocketCAN、采集管线、DBC
│   ├── net/                     TcpServer（epoll）
│   ├── someip/                  message / service / client / event / framer / sd
│   └── core/                    SomeIpGateway（单线程事件循环，无 socket）
├── src/{can,net,someip,core}/   对应实现
├── app/                         demo_can_gateway（文本分发）+ demo_someip_gateway（SOME/IP，7c）
├── tests/                       check.h + 14 个套件
├── scripts/                     check.sh、E2E、抓包、vcan 配置
└── bench/                       SPSC 吞吐基准
```

> 学习文档与逐步需求在 `docs/`：`M1.1…M3.2.x` 系列。
> 项目总纲见 [ARCHITECTURE.md](ARCHITECTURE.md)，进度与「已实现/未实现」见文末。

---

## 构建

```bash
cd /mnt/project/gateway

# 本机构建（日常，x86_64）
cmake -B ~/build/debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build ~/build/debug -j$(nproc)

# 跑测试
ctest --test-dir ~/build/debug --output-on-failure
# 或直接跑，看更详细的输出
~/build/debug/tests/test_spsc_queue

# 交叉编译（上板前）
cmake -B ~/build/arm \
      -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/toolchain-aarch64.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/arm -j$(nproc)
```

**注意构建目录在 `~/build/`，不在共享文件夹里**——hgfs 上编译慢 5–20 倍。

### 线程检测（写无锁代码必跑）

```bash
cmake -B ~/build/tsan -DGATEWAY_SANITIZER=tsan -DCMAKE_BUILD_TYPE=Debug
cmake --build ~/build/tsan -j$(nproc)
~/build/tsan/tests/test_spsc_queue
```

TSan 不报 race 不等于写对了（TSan 看不到所有内存序问题），但报了 race 就一定有问题。

---

## 运行 demo（整条链路）

```bash
# 1. 建虚拟 CAN（只需一次，重启后要重建）
sudo ./scripts/setup_vcan.sh

# 2. 编译
cmake -B ~/build/debug -S . && cmake --build ~/build/debug -j4

# 3. 跑：内置模拟 ECU 发帧
~/build/debug/app/demo_can_gateway \
    --iface vcan0 --dbc tests/data/sample.dbc --simulate --duration 5
```

输出：

```
DBC 已加载: tests/data/sample.dbc（2 个报文）
接口已打开: vcan0 (ifindex=3)
采集线程已启动
模拟 ECU 已启动（每 10 ms 发 2 帧）
--------------------------------------------------------------
  0x3E8 EngineSpeed=1165.00rpm CoolantTemp=-60.00degC
[  1s] rx=198/s  total=198  decoded=198  unknown=0  dropped=0  q=2
  0x400 WheelSpeed=19.80km/h BrakeActive=0.00
[  2s] rx=200/s  total=398  decoded=398  unknown=0  dropped=0  q=4
  0x400 WheelSpeed=39.80km/h BrakeActive=0.00
[  3s] rx=204/s  total=602  decoded=602  unknown=0  dropped=0  q=2
--------------------------------------------------------------
总计: rx=800 delivered=800 dropped=0 wakeups=287 idle=1
```

**带 TCP 分发**（把解码结果推给多个客户端）：

```bash
~/build/debug/app/demo_can_gateway \
    --iface vcan0 --dbc tests/data/sample.dbc --simulate --tcp-port 9000 &

# 另开终端（可以开多个，每个都能收到）
nc 127.0.0.1 9000
```

TCP 上每帧一行，格式固定（无前导/尾随空格、无换行）：

```
0x3E8 EngineSpeed=1165.00rpm CoolantTemp=-60.00degC
0x400 WheelSpeed=19.80km/h BrakeActive=0.00
```

端到端测试：

```bash
python3 scripts/test_integration.py
```

**没有模拟器时**（自己用 cansend 发，最接近上板）：

```bash
~/build/debug/app/demo_can_gateway --iface vcan0 --dbc tests/data/sample.dbc --duration 10 &
cansend vcan0 3E8#3412EC0000000000    # EngineSpeed=1165rpm CoolantTemp=-60
cansend vcan0 400#1234000000000000    # WheelSpeed=46.6km/h
```

**上板后**（只改接口名，去掉 --simulate）：

```bash
./demo_can_gateway --iface can0 --dbc vehicle.dbc
```

### 参数

| 参数 | 说明 |
|---|---|
| `--iface <名>` | CAN 接口，默认 `vcan0`；上板改 `can0` |
| `--dbc <路径>` | DBC 文件（必填） |
| `--simulate` | 内置模拟 ECU，不需要第二节点 |
| `--period <ms>` | 模拟器发帧周期，默认 10 |
| `--sample-every <N>` | 每 N 帧打一次解码样例，默认 100 |
| `--duration <秒>` | 运行时长，0 = 一直跑（Ctrl+C 停） |

### 健康度指标

| 字段 | 正常值 | 异常说明 |
|---|---|---|
| `rx/s` | ≈ 200（10ms 周期 × 2 帧） | 显著偏低 → 采集线程卡住或总线没数据 |
| `decoded` | = `total` | 小于 total → 有未知 ID（DBC 不匹配） |
| `dropped` | 0 | > 0 → 下游处理不过来，队列满 |
| `q` | 0–10 | 持续接近 1024 → 消费端太慢 |

---

## SOME/IP over TCP（M3.2.7c）

> 链路：CAN → DBC 解码 → `SomeIpGateway`（core）→ `TcpServer` Raw（SOME/IP `Length` 分帧）→ TCP 客户端。
> **没有 4 字节长度前缀**；静态订阅用 `--static-subscribe`（演示便利 / 无 SD 的静态服务连接，SWS_CM_02201/02202/02203），SD 动态订阅在 M3.2.9。
> 7a/7b/7c app + E2E 已完成并经真实 vcan0 验证；**Wireshark 截图待重做**（旧图未启用 SOME/IP dissector，不作 A36 证据）。

固定配置（`--dbc tests/data/sample.dbc`）：

| 项 | 值 |
|---|---|
| 服务 / 版本 / 实例 | `0x1234` / `1` / `1` |
| EngineData 事件 | `0x1234:0x8001`，组 1，周期 20ms，payload = f32 rpm + f32 degC；金标 `44 91 A0 00 C2 70 00 00`（`3E8#3412EC0000000000`） |
| VehicleStatus 事件 | `0x1234:0x8002`，组 2，周期 50ms，payload = f32 km/h + u8 brake；金标 `42 3A 66 66 01`（`400#1234100000000000`） |
| 方法 | `0x0001 GetEngineData`、`0x0002 GetVehicleStatus` → 返回最近一次事件 payload；未发布过 → `RESPONSE + NotReady` |

### 启动与手工请求

```bash
# 1) 建 vcan（只需一次）
sudo ./scripts/setup_vcan.sh
# 2) 编译
cmake --build ~/build/debug -j4
# 3) 启动 SOME/IP 网关（--simulate 自己发帧；去掉则用 cansend 手工注入）
~/build/debug/app/demo_someip_gateway \
    --iface vcan0 --dbc tests/data/sample.dbc --tcp-port 30501 \
    --simulate --static-subscribe --duration 30 &

# 4) 另开终端：发 GetEngineData 并听 2s 通知
python3 scripts/someip_client.py --port 30501 --method 0x0001 --listen 2
```

手工 `cansend`（确定性金标）：

```bash
cansend vcan0 3E8#3412EC0000000000     # EngineSpeed=1165.0rpm, CoolantTemp=-60.0degC
cansend vcan0 400#1234100000000000     # WheelSpeed=46.60km/h, BrakeActive=1
# 随后用 someip_client.py 请求 0x0001 / 0x0002
```

### 端到端测试（A30–A44）

```bash
python3 scripts/test_someip_e2e.py                 # 全部场景
python3 scripts/test_someip_e2e.py golden events   # 只跑指定场景
python3 scripts/test_someip_e2e.py --list
```

覆盖：`golden`（NotReady→cansend→金标、无静态订阅不收通知）、`events`（`--simulate --static-subscribe` 下
RESPONSE+NOTIFICATION 交错、双客户端、一个断开另一个继续、`[stats]`）、`framing`（半包/粘包/坏内容跳过/错误码/
非法 Length 只断该连接）、`exit`（`--duration` 与 SIGTERM 返回 0、5s 内退出）。

前提：`vcan0` 已建、demo 已编译、有 `cansend`。E2E 期望 demo 使用上表的 20ms/50ms 周期；脚本按 0.5×–2× 容差断言。

### 抓包与 Wireshark（A35/A36/A44）

```bash
# 需要 root（tcpdump 抓 loopback）；固定端口 30501 便于 Decode As
sudo ./scripts/capture_someip.sh --port 30501 --out docs/capture_someip.pcap
# sudo 会重置 HOME；脚本用 SUDO_USER 的 home 找 demo，也可显式指定：
# sudo ./scripts/capture_someip.sh --port 30501 --out docs/capture_someip.pcap \
#     --bin "$HOME/build/debug/app/demo_someip_gateway"
# 若装了 tshark：自动用 `-d tcp.port==30501,someip` 校验 REQUEST/RESPONSE/NOTIFICATION
# 与 0x12348001/0x12348002；没有 tshark：脚本打印 Wireshark 手动步骤
```

Wireshark 手动验证：

1. 打开 `docs/capture_someip.pcap`（`.pcap` 已加入 `.gitignore`，不入源码库）；
2. 首选项 → Protocols → **SOME/IP** 启用；或右键报文 → **Decode As → SOME/IP**（TCP 端口 30501）；
3. 显示过滤器输入 `someip`；
4. 预期看到 REQUEST / RESPONSE / NOTIFICATION（`0x1234:0x8001`、`0x1234:0x8002`），payload 与上表金标对照；
5. 前置检查：`tshark -G protocols | grep -i someip`；SOME/IP dissector 默认不启用端口/启发式，必须先启用/Decode As；
6. pcap 在 loopback 抓取；**没有 SD 的 Offer/Subscribe 是预期**（M3.2.7 是静态订阅演示模式）。

### Wireshark 截图（A36，待重做）

> ⏳ **旧截图未启用 SOME/IP dissector**：Protocol 列仍是 TCP、Info 是 `[ACK]/PSH`、详情树只有 TCP Data，
> 不能作为 A35/A36 证据，已移除。
> pcap 本身是好的（`docs/capture_someip.pcap`，173 包；已核对含 `0x12348001`/`0x12348002` 与
> REQUEST/RESPONSE/NOTIFICATION），只需在 Wireshark 里真正启用 SOME/IP 后重截。

**重做步骤（Windows Wireshark，pcap 不用重抓；约 30 秒）**：

1. 打开 `docs/capture_someip.pcap`；窗口保持/恢复**三窗格**（包列表 + 详情 + 字节），并让**显示过滤器栏露出**（View → Reset Layout 可恢复）；
2. **右键任意帧 → Decode As…** → 左侧选 `TCP port 30501`（或类似端口项）→ 右侧选 **SOME/IP** → OK；
   （或首选项 → Protocols → SOME/IP 启用并把 30501 加进 TCP 端口）
3. 显示过滤器输入 `someip`；确认 Protocol 列变成 **SOME/IP**。
   Info 列会显示 `SOME/IP (Service ID: 0x1234, Method ID: …, Length: …)`——**不会出现 Request/Notification 字样**；
   报文类型看展开树里的 **Message Type**，或右键列头加一列自定义字段 `someip.messagetype`
   （Wireshark 官方字段名；`someip.messageid`/`someip.clientid`/`someip.sessionid`/`someip.interfaceversion` 等同理无下划线）。
4. 选 **第 14 帧**：`Method ID: 0x8002`、`Length: 13`、payload **`41 10 00 00 00`**（= 9.0 km/h + brake=0）；
   （或第 20 帧 = `41 20 00 00 00` 10.0 km/h、第 28 帧 = `41 30 00 00 00` 11.0 km/h；任意 0x8002/Length 13 均可）
   **点开 SOME/IP Protocol 节点**，整窗截图需同时可见：
   - 包列表：`someip` 过滤器、Protocol=SOME/IP、帧 10（REQUEST `0x1234:0x0001` Length 8）与帧 12（RESPONSE Length 16）、以及 0x8002 帧；
   - 详情树：Message ID `0x1234:0x8002`、Length、Client ID=0x0000、Session ID=0x0000、Protocol Version=1、
     Interface Version=1、**Message Type=Notification (0x02)**、Return Code=0x00；
   - 底部字节窗：该帧 payload `41 10 00 00 00`。
5. 覆盖保存为 `docs/wireshark_someip.png`（并删除临时的 `docs/wire_shark2.png`）；交回核对后再把本行/矩阵 Wireshark 改为 ✅。

> **关于金标**：这份 `capture_someip.pcap` 是 `--simulate` 抓的，payload 是模拟器当拍值（不是固定金标）；
> 例如帧 14 的 VehicleStatus 是 `41 10 00 00 00`（9.0 km/h, brake=0），帧 12 的 RESPONSE 是动态 EngineData；
> 确定性金标 `44 91 A0 00 C2 70 00 00` / `42 3A 66 66 01` 由 E2E `golden` 场景（`cansend` 注入）与 core 用例覆盖。
> 截图里的 payload 按字段解码对照即可（`0x8001` = 4B f32 rpm + 4B f32 degC；`0x8002` = 4B f32 km/h + 1B u8 brake）。
>
> pcap 已 `.gitignore` 不入源码库；截图入库。本机无 `tshark`，`capture_someip.sh` 走 A44 允许的 fallback（打印 Wireshark 手动步骤）。

---

## 基准数据

```bash
cmake -B ~/build/release -S . -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/release -j4
taskset -c 0,1 ~/build/release/bench/bench_spsc 50000000 5   # 5000万条 × 5 轮
```

**2026-12-13 实测**（4 vCPU VMware / 宿主 i7-13650HX / gcc 13.3 / `-O2` / 容量 1024 / 双线程绑 core0-core1）

| 配置 | min | 中位数 | max | 波动 |
|---|---|---|---|---|
| `SpscQueue`（aligned_storage） | 116.2 | **119.5** | 124.3 | 6.8% |
| `MutexRingQueue`（同结构 + mutex） | 5.63 | **5.70** | 5.76 | 2.2% |
| 倍率 | | **21.0×** | | |

同一份代码在宿主负载 1.23 时复测：SPSC 中位数掉到 105，波动 53%，倍率 17.9×。

> **绝对数不可跨环境比较，倍率才是稳定指标**：多次测量得到 13×–21×，保守说法是「一个数量级以上」。

### 存储方案的收益

`std::optional<T>` 版 → `aligned_storage` + placement new 版：**59 → 119 Mops/s（≈2×）**。

optional 的代价：每格多一个 bool，`emplace`/`reset` 多一次状态判断。这个提升是真的，不是测量噪声——两次独立测量都在 2 倍量级。

### 测量纪律

- 用 **5000 万条以上**，别用 1000 万（单次只跑 0.2 秒，噪声盖过信号）
- 至少 5 轮，看 min/median/max 三者的差距
- **波动 > 25% 的数字不能写进简历**——bench 会直接标 `← 噪声大，别用这个数`
- 开测前看 `load average`：>1 说明有别的进程在抢 CPU（VSCode 的 cpptools、mysqld、redis 都算）
- 真正可信的数字应该到 RK3568 板子上测——那才是目标平台

> M1.1 的思考题与常见报错已归档到 [`docs/README历史_M1.1思考题.md`](docs/README历史_M1.1思考题.md)。

---

## 已实现 / 未实现（诚实对照）

| 能力 | 状态 |
|---|---|
| SOME/IP 报文编解码（16 字节头、大端序、Length 语义） | ✅ |
| 服务端方法路由（**服务级** Interface Version） | ✅ |
| 客户端请求生命周期（Session/超时/匹配） | ✅ |
| 事件订阅与发布（三元组订阅键、Client ID=0、服务级版本） | ✅ |
| 流式分帧（粘包/半包/长度损坏不可恢复） | ✅ |
| SOME/IP-SD 报文解析（两种 Entry 分流） | ✅（状态机待 M3.2.9） |
| TcpServer Raw 帧模式 + 跨线程 close（M3.2.7a） | ✅（195 checks；旧 LengthPrefix 89 checks 保持全绿） |
| SomeIpGateway core：配置校验 / 静态订阅 / 周期事件 / LatestMethod（M3.2.7b） | ✅（299 checks；单线程、不碰 socket） |
| demo_someip_gateway + can_source + peer_bridge（M3.2.7c） | ✅（E2E 4 场景通过；ASan/UBSan 下 E2E 通过） |
| TCP 上承载 SOME/IP（demo + E2E） | ✅（真实 vcan0 E2E：golden/events/framing/exit；静态订阅演示模式，无 SD） |
| **UDP 传输 / 组播** | ❌ 未实现（M3.2.8） |
| **SOME/IP-SD 服务发现（Offer/Find/订阅状态机）** | ❌ 未实现（M3.2.9） |
| **序列化 4 字节对齐** | ❌ 未实现（SOME/IP 基础类型默认紧凑排列，无填充） |
| **数组(array) 序列化** | ❌ 未实现（只有 string/bytes） |
| Wireshark 抓包验证 | ⏳ M3.2.7c（pcap 已产出并核对；截图未启用 SOME/IP，待重做 A36） |

> ⚠️ **简历措辞必须与本表一致。** 不要写「事件组播」「完整实现 SOME/IP over TCP 规范」「支持 4 字节对齐」——TCP 承载已实现，但只是子集：**无 SOME/IP-TP、无 4 字节对齐、无 SD/UDP**，这三项不要写成已实现。
>
> 补充说明：
> - `ServiceClient` 目前只被单元测试使用，**尚未接入产品链路**（M3.2.9 接 SD 客户端 / probe 工具）。
> - M3.2.7 的事件投递用**静态订阅演示模式**（`--static-subscribe`，连接即视为配置好的订阅者）；
>   它是"无 SD 的静态服务连接"部署形态的演示，**不是** SD 动态订阅——SD 在 M3.2.9。
> - 静态订阅的论证依据是 AUTOSAR 静态服务连接（SWS_CM_02201/02202/02203：静态连接绕过服务发现），不是"我们没时间做 SD"。

---

## 进度

- [x] M0 环境（VM + VSCode Remote-SSH + 交叉工具链）
- [x] **M1.1 SpscQueue**（160 checks 全绿 · TSan 零告警 · ≈120 Mops/s）
- [x] **M1.1 MPMC 队列**（178 checks · TSan 零告警 · 4P4C 零丢失零重复）
- [x] **M1.2 线程池**（486 checks · TSan 零告警 · 三种拒绝策略）
- [x] **M2.1 SocketCan**（94 checks · vcan 收发/过滤/批量/扩展 ID）
- [x] **M2.2 采集管线**（93 checks · TSan 零告警 · epoll + recvmmsg + 背压）
- [x] **M2.3 DBC 解析**（74 checks · TSan/ASan 零告警 · Intel/Motorola/符号扩展）
- [x] **M3.1 TCP 网络层**（195 checks · TSan/ASan/UBSan 零告警 · 粘包/半包/背压/超长帧/慢客户端 + M3.2.7a Raw/close 106 checks）
- [x] **整合：CAN → 解码 → TCP 分发**（端到端 3 场景）
- [ ] **M3.2 SOME/IP**（当前）
  - [x] **M3.2.1 报文编解码**（207 checks · ASan/UBSan 零告警 · 大端序/边界检查/四类解码错误）
  - [x] **M3.2.2 服务端方法分发**（193 checks · **服务级** Interface Version · 四步路由/异常隔离 · ID 范围校验）〔6a 返工 + 收尾〕
  - [x] **M3.2.3 客户端请求管理**（141 checks · Session 回绕/超时/响应匹配）
  - [x] **M3.2.4 事件订阅与发布**（196 checks · 三元组订阅键 / Client ID=0 / 服务级版本 / 订阅校验）〔6c 返工 + 收尾〕
  - [x] **M3.2.5 SOME/IP 流式分帧**（106 checks · 粘包/半包/长度损坏不可恢复）
  - [x] **M3.2.6b SOME/IP-SD 解析**（269 checks · 两种 Entry 分流 / 金标 / 四类错误 / 截断扫描）
  - [ ] **M3.2.7 整合：core 层 + TcpServer Raw 模式 + demo + Wireshark**（app/E2E 完成；待 Wireshark 截图重做）
    - [x] **7a TcpServer Raw 模式 + 跨线程 close**（`test_tcp_server` 89 → 195 checks；TSan/ASan/UBSan 干净；默认 LengthPrefix 行为不变）
    - [x] **M3.2.7b core：SomeIpGateway**（299 checks · 配置校验/静态订阅/周期事件/LatestMethod · 不依赖 net/）
    - [x] **7c app + E2E**（`can_source` / `peer_bridge` / `demo_someip_gateway`；`test_someip_e2e.py` 4 场景通过；A28 `test_integration.py` 3 场景通过；ASan/UBSan E2E 通过）
    - [ ] **Wireshark 截图**（A36：旧图未启用 SOME/IP dissector，已移除；按「SOME/IP over TCP」章节步骤重截并覆盖 `docs/wireshark_someip.png`）
- [ ] M4 可靠性
- [ ] M5 性能调优与报告
