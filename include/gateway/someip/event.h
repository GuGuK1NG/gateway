// SOME/IP 事件订阅与发布
//
// 职责：
//   1. 维护 eventgroup -> 订阅者（连接 + SOME/IP Client ID）的订阅表
//   2. 维护 event(MessageId) -> eventgroup 的归属关系
//   3. 发布事件时，为每个订阅者生成一份 NOTIFICATION 报文
//
// 本文件不涉及任何 socket 操作：publish() 只返回「该发给谁、发什么」，
// 具体发送由传输层（M3.2.5）负责。
//
// 三层结构：
//
//   event (MessageId) ──属于──► eventgroup (uint16)
//                                     ▲
//                                     │ 订阅
//                               connection (uint64)
//                               + client_id (uint16)
//
// NOTIFICATION 的 request_id 约定：
//   client  = 订阅者的 client_id（让客户端认出"这是给我的"）
//   session = 0（事件不是请求-响应，用 0 明确区分）
//
// 分工：
//   本头文件（接口 + 契约）    已完成
//   src/someip/event.cpp       待实现
//   tests/test_someip_event.cpp 已完成，现在是红的

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  SubscribeEventgroup 的固定 Message ID
// ---------------------------------------------------------------------------

inline constexpr std::uint16_t kSubscribeEventgroupService = 0xFFFF;
inline constexpr std::uint16_t kSubscribeEventgroupMethod = 0x0001;

/// 订阅请求的 MessageId
inline constexpr MessageId kSubscribeEventgroupId{kSubscribeEventgroupService,
                                                  kSubscribeEventgroupMethod};

// 从 SubscribeEventgroup 请求的 payload 里取出 Eventgroup ID。
//
// payload 布局（Eventgroup Entry）：
//   偏移 0..1   Eventgroup ID
//   偏移 2..4   TTL（秒，0xFFFFFF = 永久）
//   偏移 5      Reserved
//   偏移 6..    Option Arrays
//
// payload 不足 2 字节 -> 返回 std::nullopt
std::optional<std::uint16_t> parse_subscribe_eventgroup(
    const std::vector<std::uint8_t>& payload) noexcept;

// ---------------------------------------------------------------------------
//  事件发布器
// ---------------------------------------------------------------------------

// 非线程安全：约定单线程调用。
class EventPublisher {
public:
    EventPublisher() = default;

    // ---- 事件归属 ----

    // 把一个事件绑定到某个 eventgroup。
    // 重复绑定同一个事件：以最后一次为准，返回 true。
    bool bind_event(MessageId event, std::uint16_t eventgroup);

    // 解除绑定；未绑定过返回 false
    bool unbind_event(MessageId event);

    // 查询事件属于哪个组；未绑定返回 nullopt
    std::optional<std::uint16_t> eventgroup_of(MessageId event) const noexcept;

    // ---- 订阅 ----

    // 订阅。幂等：已经订阅过也返回 true，且不重复计数。
    bool subscribe(std::uint64_t connection, std::uint16_t client_id,
                   std::uint16_t eventgroup);

    // 退订；不存在返回 false
    bool unsubscribe(std::uint64_t connection, std::uint16_t eventgroup);

    // 清理某个连接的全部订阅（连接断开时调用）。
    // 返回被清理的订阅条数。
    std::size_t unsubscribe_all(std::uint64_t connection);

    bool is_subscribed(std::uint64_t connection, std::uint16_t eventgroup) const noexcept;

    // 某个组当前的订阅者数量
    std::size_t subscriber_count(std::uint16_t eventgroup) const noexcept;

    // 总订阅条数（所有组合计）
    std::size_t total_subscriptions() const noexcept;

    // ---- 发布 ----

    // 一次投递：发给哪条连接，发什么报文
    struct Delivery {
        std::uint64_t connection = 0;
        Message message;
    };

    // 发布一个事件。
    //
    // 返回：每个订阅者一份 Delivery，按 connection 升序。
    //
    // 返回空 vector 的情况：
    //   - 该事件没有 bind_event
    //   - 该事件所属的组没有任何订阅者
    //
    // const：发布不修改订阅表。
    //
    // 生成的 NOTIFICATION：
    //   message_id         = event
    //   request_id.client  = 订阅者的 client_id
    //   request_id.session = 0
    //   protocol_version   = kProtocolVersion
    //   interface_version = interface_version（参数）
    //   message_type       = Notification
    //   return_code        = Ok
    //   payload            = payload
    std::vector<Delivery> publish(MessageId event, std::uint8_t interface_version,
                                  const std::vector<std::uint8_t>& payload) const;

    struct Stats {
        std::uint64_t published = 0;  // 调用 publish 并且真的产生了投递的次数
        std::uint64_t delivered = 0;  // 产生的 Delivery 总数
        std::uint64_t dropped = 0;    // publish 时没有订阅者 / 未绑定
    };

    Stats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    // eventgroup -> { connection -> client_id }
    std::map<std::uint16_t, std::map<std::uint64_t, std::uint16_t>> groups_;

    // event（MessageId::value()）-> eventgroup
    std::map<std::uint32_t, std::uint16_t> event_group_;

    mutable Stats stats_{};
};

}  // namespace gateway::someip