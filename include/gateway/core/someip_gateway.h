// M3.2.7b core：SOME/IP 网关应用核心（单线程事件循环）
//
// ===========================================================================
//  职责（详见 docs/M3.2.7_core与TCP整合讨论.md）
// ===========================================================================
//
//  拥有全部 SOME/IP 运行期状态：
//    - ServiceServer / EventPublisher 两张服务版本表（init() 内唯一写入点同时写两张表）
//    - 每 Peer 一个 Framer（TCP 字节流分帧）
//    - 信号 → 事件映射 + 最新 payload 缓存 + 周期调度
//    - 静态订阅（M3.2.7 无 SD 的部署形态；M3.2.9 接 SD 动态订阅）
//
//  **不拥有线程、不碰 socket、不 include net/**：
//    输入  PeerEvent / CanFrame / now_ms
//    输出  Outbound{PeerId, bytes}（已编码的完整 SOME/IP 报文）与 close 请求
//    由 app 主线程驱动；IO/CAN 线程只入队。
//
// 依赖：base、can（DbcDatabase / CanFrame）、someip（message / service / event / framer / sd）。
// 线程：**单线程调用**，非线程安全；运行期状态由 core 独占（ARCHITECTURE §2）。
//
// ===========================================================================
//  与 app 的契约（主循环顺序固定）
// ===========================================================================
//
//  1. drain PeerEvent（最多 N 条）→ handle_peer_event
//  2. drain CanFrame（最多 N 条）→ handle_can_frame
//  3. on_tick(now_ms)
//  4. take_outbound() 发送 / take_peer_closes() 关闭
//  5. 统计与空闲退避
//
//  顺序不固定会导致"字段齐全后第一个 tick 发布"的时序在不同实现下差一拍。
//
// ===========================================================================
//  M3.2.7b 状态：已实现（src/core/someip_gateway.cpp），test_gateway_core 299/0
// ===========================================================================

#pragma once

#include "gateway/base/peer_id.h"
#include "gateway/can/can_frame.h"
#include "gateway/can/dbc.h"
#include "gateway/someip/event.h"
#include "gateway/someip/framer.h"
#include "gateway/someip/message.h"
#include "gateway/someip/sd.h"
#include "gateway/someip/service.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gateway::core {

// ---------------------------------------------------------------------------
//  信号 → 事件映射配置
// ---------------------------------------------------------------------------

/// 字段在线路上的类型。整型字段只能用 ValueSource::Raw（见下）。
enum class FieldType : std::uint8_t {
    F32 = 0, // 4 字节大端 IEEE-754；Physical 或 Raw 都可以
    U32 = 1, // 4 字节大端无符号；仅 Raw，且 DBC 必须 !is_signed && length <= 32
    I32 = 2, // 4 字节大端有符号；仅 Raw，且 DBC 必须 is_signed && length <= 32
    U8 = 3,  // 1 字节无符号；仅 Raw，且 DBC 必须 !is_signed && length <= 8
};

/// 字段取值来源。
enum class ValueSource : std::uint8_t {
    Physical = 0, // DBC 换算后的物理值（DecodedSignal::physical）
    Raw = 1,      // 符号扩展后的原始整数值（DecodedSignal::raw）
};

/// 一个事件字段：来自哪帧的哪个信号、按什么类型/来源写入 payload。
struct SignalField {
    std::uint32_t can_id = 0;
    std::string signal_name;
    FieldType type = FieldType::F32;
    ValueSource source = ValueSource::Physical;
};

/// 一条事件规则：某个事件按 period_ms 周期发布，payload 按 fields 顺序拼接。
struct EventRule {
    someip::MessageId event{};
    std::uint16_t eventgroup = 0;
    std::uint32_t period_ms = 0; // 必须 > 0
    std::vector<SignalField> fields; // 非空；所有字段都至少收到一次后才开始发布
};

struct ServiceConfig {
    std::uint16_t service = 0;
    std::uint8_t interface_version = 0;
    
};

/// LatestMethod：收到该方法请求时返回指定事件最近一次发布的 payload。
/// 约定：事件从未发布过 → RESPONSE + ReturnCode::NotReady + 空 payload；
///       发布过 → RESPONSE + Ok + 最近一次 payload（逐字节相同）。
struct LatestMethodConfig {
    someip::MessageId method{};
    someip::MessageId event{};
};

/// SomeIpGateway 配置（C++ 静态配置；JSON 在 M4）。
///
/// 生命周期：`db` 是裸指针，**必须比 SomeIpGateway 活得长**；init 之后销毁 db 会导致 UAF。
struct Config {
    std::uint16_t local_instance = 1; // 1..0xFFFE；本网关所有服务共用同一实例
    const can::DbcDatabase *db = nullptr;

    std::vector<ServiceConfig> services;
    std::vector<EventRule> events;
    std::vector<LatestMethodConfig> latest_methods;
    std::vector<someip::SubscriptionKey> static_subscriptions;

    someip::Framer::Options framer{};
};

// ---------------------------------------------------------------------------
//  线程间传递的类型
// ---------------------------------------------------------------------------

/// app 传输适配器 → core 的事件（由 MPMC 队列传递，值语义；data 移动入队）。
struct PeerEvent {
    enum class Kind : std::uint8_t {
        Connected = 0, // 新对端建立（重复 Connected 视为重置）
        Data = 1,      // 一坨原始字节（TCP）或一条完整报文（UDP，M3.2.8）
        Closed = 2,    // 对端断开
    };

    Kind kind = Kind::Data;
    base::PeerId peer = base::kInvalidPeerId;
    std::vector<std::uint8_t> data; // 仅 Data 使用
};

/// core → app 的出站报文（已编码的完整 SOME/IP 报文；**Raw 模式不加长度前缀**）。
struct Outbound {
    base::PeerId peer = base::kInvalidPeerId;
    std::vector<std::uint8_t> bytes;
};

// ---------------------------------------------------------------------------
//  应用核心
// ---------------------------------------------------------------------------

class SomeIpGateway {
public:
    struct Stats {
        std::uint64_t peer_events = 0;        // 处理的 PeerEvent 总数（含被拒绝的）
        std::uint64_t invalid_peer_events = 0; // 非法 PeerId 或 Data/Closed 指向未知 Peer 的次数
        std::uint64_t peers_active = 0;       // 当前有 Framer 的 Peer 数
        std::uint64_t can_frames = 0;         // 处理的 CAN 帧总数（含未匹配任何字段的）
        std::uint64_t messages_in = 0;        // 成功解码的报文数（Framer::next 返回 true；含 SD/请求/通知）；内容非法被 Framer 跳过的不计、长度非法不计
        std::uint64_t messages_sd = 0;        // 其中被识别为 SD 的报文数（M3.2.7 只计数、不动作）
        std::uint64_t messages_out = 0;       // 产出的 outbound 报文数（响应 + 通知）
        std::uint64_t broken_streams = 0;     // 因长度非法而损坏的流数
        std::uint64_t events_published = 0;   // = EventPublisher::Stats::published
        std::uint64_t events_delivered = 0;   // = EventPublisher::Stats::delivered
    };

    explicit SomeIpGateway(Config config);
    ~SomeIpGateway();

    SomeIpGateway(const SomeIpGateway &) = delete;
    SomeIpGateway &operator=(const SomeIpGateway &) = delete;
    SomeIpGateway(SomeIpGateway &&) = delete;
    SomeIpGateway &operator=(SomeIpGateway &&) = delete;

    /// 校验并注册配置。
    ///
    /// 行为：
    ///   - 只能成功调用一次：成功后再次调用返回 false（不重复注册）
    ///   - 校验失败返回 false，对象保持未初始化、**不可重试**（需销毁并重建）
    ///   - 未初始化成功前：handle_*/on_tick 全部 no-op，take_* 返回空，stats() 为 0
    ///
    /// 校验清单（全部满足才成功；详见 docs/M3.2.7 §1 A12/A12b）：
    ///   - db 非空；local_instance 在 0x0001..0xFFFE
    ///   - services：ID 在 0x0001..0xFFFE 且不重复
    ///   - events：service 已配置；event.member 在 0x8000..0xFFFE；eventgroup 在
    ///     0x0001..0xFFFE；period_ms > 0；fields 非空；MessageId 不重复
    ///   - 字段：can_id 在 DBC 中存在；signal_name 在该报文里存在；
    ///     type/source 与 DBC 的 is_signed/length 匹配（见 FieldType 注释）
    ///   - latest_methods：method 的 service 已配置、且与 event 的 service 相同；
    ///     method.member 在 0x0001..0x7FFF；event 已配置；method 不重复
    ///   - static_subscriptions：service 已配置；instance == local_instance；
    ///     eventgroup 合法且该组至少有一个事件
    ///
    /// 注：method（0x0001..0x7FFF）与 event（0x8000..0xFFFE）的 ID 范围不相交，
    ///     因此不需要额外校验"method 与 event 的 MessageId 冲突"。
    bool init();

    bool initialized() const noexcept;

    /// 处理一个 PeerEvent（按值：app 从 MPMC 队列 move 进来）。
    ///
    /// 行为：
    ///   - 非法 PeerId → 忽略，invalid_peer_events++
    ///   - Connected：建立/重建该 Peer 的 Framer；按 static_subscriptions 订阅；
    ///                重复 Connected 先清掉旧 Framer/订阅再重建
    ///   - Data：喂 Framer；依次处理切出的报文；未知 Peer → invalid_peer_events++
    ///           Content 非法由 Framer 自己跳过；长度非法 → 清理 Peer（订阅/Framer/计数）
    ///           + 记录一次 close 请求（去重）+ broken_streams++；后续该 Peer 的 Data 忽略
    ///   - Closed：清 Framer、unsubscribe_all、peers_active--；未知 Peer → invalid_peer_events++
    ///   - SD 报文（someip::is_sd_message）：只 messages_sd++，不进 ServiceServer
    ///   - 其它报文：ServiceServer::handle；有响应则 encode 进 outbound（messages_out++）
    ///   - 未 init → no-op（不计数）
    void handle_peer_event(PeerEvent event);

    /// 处理一帧 CAN：DBC 解码，匹配规则字段并更新最新值。
    /// 未 init → no-op；未匹配任何字段的帧只计 can_frames。
    /// 某个字段的信号在后续帧里缺失（例如 DLC 不够、decode 没返回该信号）时**保留上次值**，
    /// 字段不会失效；`has_value`/`all_present` 只增不减（"至少收到过一次 + 重复最新值"语义）。
    void handle_can_frame(const can::CanFrame &frame);

    /// 周期调度：now_ms 为单调时钟毫秒（由 app 传入；测试可瞬间推进）。
    ///
    /// 行为：
    ///   - 规则所有字段都收到过才可能发布
    ///   - 第一次满足条件时**下一个 on_tick** 立即发布
    ///   - 之后 now_ms - last_publish_ms >= period_ms 时发布（重复最新值）
    ///   - now_ms 回退：视为到期并重置基准
    ///   - 每次发布：payload 按 fields 顺序大端紧凑写入（无对齐填充）；
    ///     调 EventPublisher::publish；每个 Delivery 编码为 Outbound；并缓存为 latest
    void on_tick(std::uint64_t now_ms);

    /// 取走并清空累计的出站报文（顺序 = 处理/发布顺序；Delivery 已按 PeerId 升序）。
    std::vector<Outbound> take_outbound();

    /// 取走并清空需要 app 关闭的 Peer 列表（去重；同一 Peer 只出现一次）。
    std::vector<base::PeerId> take_peer_closes();

    Stats stats() const noexcept;
    someip::ServiceServer::Stats service_stats() const noexcept;
    someip::EventPublisher::Stats event_stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace gateway::core