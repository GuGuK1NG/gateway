// SOME/IP 事件发布：订阅表 + NOTIFICATION 生成
//
// ===========================================================================
//  M3.2.6c 返工要点（相对旧版）
// ===========================================================================
//
//  1. **NOTIFICATION 的 Client ID 必须是 0x0000**
//     规范 SWS_CM_10291：事件报文不使用 Client ID。
//     旧版把"订阅者的 client_id"写进这个字段——是错的，Wireshark 一抓就露。
//     因此 subscribe() 不再需要 client_id 参数：它唯一的用途就是填这个字段。
//     Session ID 恒为 0x0000（inactive session handling）。
//
//  2. **订阅键带 service / instance**
//     eventgroup 是"某服务某实例的" eventgroup。只按一个 uint16 作键时，
//     服务 A 与服务 B 用同一个 group ID 会互相串台，而且是静默的。
//
//  3. **接口版本按服务绑定，不是按事件绑定**
//     一个 Service ID 只有一个 Interface Version。若允许逐事件绑版本，
//     同一服务的两个事件就可能带不同版本——和旧的"版本绑方法"是同一个病。
//
//  4. **对端标识用 base::PeerId，不是裸 uint64**
//     TCP 与 UDP 的对端要能统一指代，且 PeerId 定义在 base/ 层，
//     本文件因此不会反向依赖 net/（见 ARCHITECTURE.md §1）。
//
// 依赖：只依赖 base 与 message。**不得 include net/ 或 can/**。
// 线程：单线程调用，非线程安全。运行期状态由 core 独占（见 ARCHITECTURE.md §2）。

#pragma once

#include "gateway/base/peer_id.h"
#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  订阅键
// ---------------------------------------------------------------------------
//
// 语义：订阅"服务 service 的实例 instance 上的 eventgroup 组"。
//
// 比较键顺序固定为 (service, instance, eventgroup)——写进 operator<，
// 保证不同实现下订阅表的遍历顺序一致（否则"按 PeerId 升序投递"的测试会飘）。
struct SubscriptionKey {
    std::uint16_t service = 0;
    std::uint16_t instance = 0;
    std::uint16_t eventgroup = 0;
};

bool operator<(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept;
bool operator==(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept;
bool operator!=(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept;

// ---------------------------------------------------------------------------
//  事件发布器
// ---------------------------------------------------------------------------

class EventPublisher {
public:
    struct Options {
        /// 本端实例 ID。**本网关的所有服务共用这一个实例**（M3.2.6c 的约束；
        /// 若将来需要 per-service instance，要把 instance 移到 bind_service 参数）。
        /// 必须在 kMinInstanceId..kMaxInstanceId（0x0001..0xFFFE）；
        /// 禁止 0x0000（保留）和 0xFFFF（FindService 通配，不属于发布端）。
        std::uint16_t local_instance = 1;
    };

    EventPublisher() : EventPublisher(Options{}) {}
    explicit EventPublisher(Options options);

    // ---- 服务级绑定 ----

    // 绑定一个服务的接口版本。
    //
    // 返回 false（且不修改状态）：
    //   - service 不在 kMinServiceId..kMaxServiceId（0x0000 保留；0xFFFF 保留给 SD）
    //   - 该 Service ID 已绑定（**无论版本是否相同**）
    //   - options.local_instance 不在 kMinInstanceId..kMaxInstanceId
    //     （0x0000 保留；0xFFFF 是 FindService 的通配语义，不属于发布端）
    //
    // version 必须来自 ServiceServer::service_version(service)；
    // core 应通过单一 configure_service(service, version) 同时注册两边。
    bool bind_service(std::uint16_t service, std::uint8_t interface_version);

    std::optional<std::uint8_t> service_version(std::uint16_t service) const noexcept;
    std::size_t service_count() const noexcept;

    // ---- 事件绑定 ----

    // 把一个事件绑到它所属服务的某个 eventgroup。
    //
    // 返回 false（且不修改状态）：
    //   - 该事件的 service 未 bind_service
    //   - event.member 不在 kMinEventId..kMaxEventId（0x8000..0xFFFE）
    //   - eventgroup 不在 kMinEventgroupId..kMaxEventgroupId（0x0001..0xFFFE；
    //     0x0000 保留，0xFFFF = All Eventgroups 不是具体组）
    //   - 该事件已绑到**别的** eventgroup（改绑不允许，先 unbind_event）
    //
    // 幂等：同一 (event, eventgroup) 重复绑定返回 true，不改变绑定（A25）。
    //
    // 成功时记录 (instance, eventgroup)，instance 取服务绑定的值。
    bool bind_event(MessageId event, std::uint16_t eventgroup);

    // 解除事件绑定。不存在返回 false。
    // **不删除服务绑定**——否则"全部解绑再重绑新版本"就绕过了版本不可变的不变量。
    bool unbind_event(MessageId event);

    // 返回 {instance, eventgroup}；未绑定返回 nullopt。
    std::optional<std::pair<std::uint16_t, std::uint16_t>>
    eventgroup_of(MessageId event) const noexcept;

    // ---- 订阅 ----

    // 登记 peer 对 key 的订阅。
    //
    // 返回 false（且不修改状态）：
    //   - peer 不是合法 PeerId（未编码传输类型 / 等于 kInvalidPeerId）
    //   - key.service 未 bind_service（不能订阅未发布的服务）
    //   - key.instance != 该服务绑定的实例（0xFFFF 通配只属于 FindService；
    //     0x0000 保留。订阅必须指向**本地具体实例**，否则是永不投递的死订阅）
    //   - key.eventgroup 不在 kMinEventgroupId..kMaxEventgroupId
    //     （0x0000 保留；0xFFFF = All Eventgroups 不是具体组）
    //   - 没有任何事件绑定在 (key.service, key.instance, key.eventgroup) 上
    //     （组不存在 → 同样是死订阅）
    //
    // 幂等：同一 (peer, key) 重复订阅返回 true，订阅总数不变。
    bool subscribe(base::PeerId peer, const SubscriptionKey &key);

    // 取消订阅。不存在返回 false。
    bool unsubscribe(base::PeerId peer, const SubscriptionKey &key);

    // 清空该 peer 的所有订阅，返回被清除的条数。
    std::size_t unsubscribe_all(base::PeerId peer);

    bool is_subscribed(base::PeerId peer, const SubscriptionKey &key) const noexcept;

    // 某个 key 的订阅者数
    std::size_t subscriber_count(const SubscriptionKey &key) const noexcept;

    // 全部订阅条数（所有 key 的订阅者之和）
    std::size_t total_subscriptions() const noexcept;

    // ---- 发布 ----

    struct Delivery {
        base::PeerId peer = base::kInvalidPeerId;
        Message message;
    };

    // 生成并返回要投递的 NOTIFICATION 列表。
    //
    // 返回空 vector 的情况：
    //   - event 未 bind_event（此时 stats.dropped += 1）
    //   - 没有 peer 订阅该 (service, instance, eventgroup)
    //
    // 每条 Delivery 的 message 契约：
    //   message_id        = event
    //   request_id.client = **0x0000**（事件报文不使用 Client ID）
    //   request_id.session= 0x0000（inactive session handling）
    //   protocol_version  = kProtocolVersion
    //   interface_version = **该服务绑定的版本**（不是调用方每次传）
    //   message_type      = Notification
    //   return_code       = Ok
    //   payload           = 传入的 payload
    //
    // 顺序：按 peer 的数值升序返回，保证可测。
    std::vector<Delivery> publish(MessageId event,
                                  const std::vector<std::uint8_t> &payload) const;

    // ---- 统计 ----
    struct Stats {
        std::uint64_t published = 0;   // publish 调用且事件已绑定的次数（每调用 +1，不随订阅者数增长）
        std::uint64_t delivered = 0;   // 产出的 Delivery 总数
        std::uint64_t dropped = 0;     // 未能投递：事件未绑定
    };

    Stats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    struct ServiceBinding {
        std::uint8_t version = 0;
        std::uint16_t instance = 0;
    };

    struct EventBinding {
        std::uint16_t instance = 0;
        std::uint16_t eventgroup = 0;
    };

    Options opts_;
    std::map<std::uint16_t, ServiceBinding> services_;
    std::map<std::uint32_t, EventBinding> events_;
    std::map<SubscriptionKey, std::set<base::PeerId>> subscribers_;
    mutable Stats stats_{};
};

}  // namespace gateway::someip