// SOME/IP 事件发布测试（M3.2.6c：Client ID=0、订阅键带 service/instance、服务级版本）
//
// 运行：
//   ~/build/debug/tests/test_someip_event
//   ~/build/debug/tests/test_someip_event publish_isolation   # 只跑名字含该子串的用例
//
// 对应验收：docs/M3.2.6_协议层返工讨论.md §1 的 A19–A28、A37–A42、A45–A47

#include "check.h"
#include "gateway/someip/event.h"

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace {

namespace sip = gateway::someip;
namespace base = gateway::base;

sip::MessageId ev(std::uint16_t service, std::uint16_t member) {
    return sip::MessageId{service, member};
}

base::PeerId peer_of(std::uint64_t native) {
    return base::make_peer_id(base::TransportKind::Tcp, native);
}

sip::SubscriptionKey key_of(std::uint16_t service, std::uint16_t instance,
                            std::uint16_t eventgroup) {
    sip::SubscriptionKey k;
    k.service = service;
    k.instance = instance;
    k.eventgroup = eventgroup;
    return k;
}

std::vector<std::uint8_t> bytes_of(std::initializer_list<unsigned> init) {
    std::vector<std::uint8_t> v;
    v.reserve(init.size());
    for (unsigned x : init) {
        v.push_back(static_cast<std::uint8_t>(x));
    }
    return v;
}

// ===========================================================================
//  服务级绑定（A23、A40）
// ===========================================================================

void test_service_bind() {
    if (!check::selected("service_bind")) {
        return;
    }
    check::begin("service_bind");

    sip::EventPublisher ep;
    CHECK_EQ(ep.service_count(), static_cast<std::size_t>(0));
    CHECK_FALSE(ep.service_version(0x1234).has_value());

    CHECK_TRUE(ep.bind_service(0x1234, 3));
    CHECK_EQ(ep.service_count(), static_cast<std::size_t>(1));
    CHECK_TRUE(ep.service_version(0x1234).has_value());
    if (ep.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*ep.service_version(0x1234)), 3u);
    }

    // 同版本重复 -> false
    CHECK_FALSE(ep.bind_service(0x1234, 3));
    // 不同版本重复 -> false，版本保持首次值
    CHECK_FALSE(ep.bind_service(0x1234, 9));
    CHECK_EQ(ep.service_count(), static_cast<std::size_t>(1));
    if (ep.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*ep.service_version(0x1234)), 3u);
    }

    // 保留服务 0x0000 与 0xFFFF
    CHECK_FALSE(ep.bind_service(0x0000, 1));
    CHECK_FALSE(ep.bind_service(0xFFFF, 1));

    // 边界：0xFFFE 是允许的最大 Service ID
    {
        sip::EventPublisher edge{sip::EventPublisher::Options{1}};
        CHECK_TRUE(edge.bind_service(0xFFFE, 1));
        CHECK_EQ(edge.service_count(), static_cast<std::size_t>(1));
    }

    // local_instance 非法
    {
        sip::EventPublisher bad_instance(sip::EventPublisher::Options{0xFFFF});
        CHECK_FALSE(bad_instance.bind_service(0x1234, 1));
        CHECK_EQ(bad_instance.service_count(), static_cast<std::size_t>(0));
    }
    {
        sip::EventPublisher zero_instance(sip::EventPublisher::Options{0x0000});
        CHECK_FALSE(zero_instance.bind_service(0x1234, 1));
    }

    // 多个服务，各自的版本互不影响
    CHECK_TRUE(ep.bind_service(0x5678, 7));
    if (ep.service_version(0x5678).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*ep.service_version(0x5678)), 7u);
    }
    if (ep.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*ep.service_version(0x1234)), 3u);
    }

    check::end("service_bind");
}

// ===========================================================================
//  事件绑定（A23、A24、A25、A38、A39、A40、A41）
// ===========================================================================

void test_event_bind() {
    if (!check::selected("event_bind")) {
        return;
    }
    check::begin("event_bind");

    sip::EventPublisher ep{sip::EventPublisher::Options{5}};

    // A38：服务未绑定 -> false
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    CHECK_FALSE(ep.eventgroup_of(ev(0x1234, 0x8001)).has_value());

    CHECK_TRUE(ep.bind_service(0x1234, 2));

    // A45：Event ID 必须在 0x8000..0xFFFE；0x0000 保留、0x0001..0x7FFF 是方法空间、0xFFFF 保留
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x0000), 0x0001));
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x0001), 0x0001));
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x7FFF), 0x0001));
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0xFFFF), 0x0001));
    CHECK_FALSE(ep.eventgroup_of(ev(0x1234, 0x8001)).has_value());

    // A46：eventgroup 必须是 0x0001..0xFFFE；0x0000 保留、0xFFFF = All Eventgroups
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x8001), 0x0000));
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x8001), 0xFFFF));
    CHECK_FALSE(ep.eventgroup_of(ev(0x1234, 0x8001)).has_value());

    // 正常绑定
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    CHECK_TRUE(ep.eventgroup_of(ev(0x1234, 0x8001)).has_value());
    if (ep.eventgroup_of(ev(0x1234, 0x8001)).has_value()) {
        const auto info = *ep.eventgroup_of(ev(0x1234, 0x8001));
        CHECK_EQ(info.first, 5);        // instance 来自服务绑定 = local_instance
        CHECK_EQ(info.second, 0x0001);  // eventgroup
    }

    // A39：同一事件改绑不同 group -> false，绑定不变
    CHECK_FALSE(ep.bind_event(ev(0x1234, 0x8001), 0x0002));
    // 先存成具名变量再断言，避免在一行里对同一个临时 optional 调两次
    const auto after_rebind = ep.eventgroup_of(ev(0x1234, 0x8001));
    CHECK_TRUE(after_rebind.has_value());
    if (after_rebind.has_value()) {
        CHECK_EQ(after_rebind->second, 0x0001);
    }

    // A25：重复绑定完全相同的参数 -> true（幂等），绑定不变
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    const auto after_same = ep.eventgroup_of(ev(0x1234, 0x8001));
    CHECK_TRUE(after_same.has_value());
    if (after_same.has_value()) {
        CHECK_EQ(after_same->first, 5);
        CHECK_EQ(after_same->second, 0x0001);
    }

    // 同一服务可以有多个事件
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8002), 0x0002));
    CHECK_TRUE(ep.eventgroup_of(ev(0x1234, 0x8002)).has_value());

    // 不同服务的事件
    CHECK_TRUE(ep.bind_service(0x5678, 1));
    CHECK_TRUE(ep.bind_event(ev(0x5678, 0x8001), 0x0001));

    // 解绑
    CHECK_TRUE(ep.unbind_event(ev(0x1234, 0x8001)));
    CHECK_FALSE(ep.eventgroup_of(ev(0x1234, 0x8001)).has_value());
    CHECK_FALSE(ep.unbind_event(ev(0x1234, 0x8001)));

    // A40：解绑事件后服务仍在
    CHECK_TRUE(ep.service_version(0x1234).has_value());

    // A40：解绑不能绕过"版本不可变"——服务绑定还在，重绑服务仍 false
    CHECK_FALSE(ep.bind_service(0x1234, 99));
    if (ep.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*ep.service_version(0x1234)), 2u);
    }

    // 边界：Event ID 0xFFFE / eventgroup 0xFFFE 是允许的最大值
    {
        sip::EventPublisher edge{sip::EventPublisher::Options{1}};
        CHECK_TRUE(edge.bind_service(0x1234, 1));
        CHECK_TRUE(edge.bind_event(ev(0x1234, 0xFFFE), 0xFFFE));
        const auto info = edge.eventgroup_of(ev(0x1234, 0xFFFE));
        CHECK_TRUE(info.has_value());
        if (info.has_value()) {
            CHECK_EQ(info->second, 0xFFFE);
        }
    }

    check::end("event_bind");
}

// ===========================================================================
//  订阅规则（A20、A26、A37）
// ===========================================================================

void test_subscribe_rules() {
    if (!check::selected("subscribe_rules")) {
        return;
    }
    check::begin("subscribe_rules");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1234, 1));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));

    const auto p1 = peer_of(1);
    const auto p2 = peer_of(2);

    // A37：非法 PeerId
    CHECK_FALSE(ep.subscribe(base::kInvalidPeerId, key_of(0x1234, 1, 0x0001)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(0));

    // A37：实例必须等于该服务绑定的本地实例（1）。
    // 0xFFFF 是 FindService 通配、0x0000 保留、其它具体值都不是本地实例 —— 全部拒绝。
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 0xFFFF, 0x0001)));
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 0x0000, 0x0001)));
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 2, 0x0001)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(0));

    // A47：eventgroup 必须是 0x0001..0xFFFE 且已绑定事件（不能是保留值/不存在的组）
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 1, 0x0000)));
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 1, 0xFFFF)));
    CHECK_FALSE(ep.subscribe(p1, key_of(0x1234, 1, 0x0009)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(0));

    // A37：服务未绑定
    CHECK_FALSE(ep.subscribe(p1, key_of(0x9999, 1, 0x0001)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(0));

    // 正常订阅
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0001)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(1));
    CHECK_EQ(ep.subscriber_count(key_of(0x1234, 1, 0x0001)), static_cast<std::size_t>(1));
    CHECK_TRUE(ep.is_subscribed(p1, key_of(0x1234, 1, 0x0001)));

    // A26：幂等
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0001)));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(1));
    CHECK_EQ(ep.subscriber_count(key_of(0x1234, 1, 0x0001)), static_cast<std::size_t>(1));

    // 第二个订阅者
    CHECK_TRUE(ep.subscribe(p2, key_of(0x1234, 1, 0x0001)));
    CHECK_EQ(ep.subscriber_count(key_of(0x1234, 1, 0x0001)), static_cast<std::size_t>(2));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(2));

    // 不同 group 独立计数
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8002), 0x0002));
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0002)));
    CHECK_EQ(ep.subscriber_count(key_of(0x1234, 1, 0x0002)), static_cast<std::size_t>(1));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(3));

    // 未订阅的 key
    CHECK_FALSE(ep.is_subscribed(p2, key_of(0x1234, 1, 0x0002)));
    CHECK_EQ(ep.subscriber_count(key_of(0x1234, 1, 0x0009)), static_cast<std::size_t>(0));

    check::end("subscribe_rules");
}

// ===========================================================================
//  退订（A27、A28）
// ===========================================================================

void test_unsubscribe() {
    if (!check::selected("unsubscribe")) {
        return;
    }
    check::begin("unsubscribe");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1234, 1));
    CHECK_TRUE(ep.bind_service(0x5678, 1));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    CHECK_TRUE(ep.bind_event(ev(0x5678, 0x8001), 0x0001));

    const auto p1 = peer_of(1);
    const auto k1 = key_of(0x1234, 1, 0x0001);
    const auto k2 = key_of(0x5678, 1, 0x0001);

    CHECK_TRUE(ep.subscribe(p1, k1));
    CHECK_TRUE(ep.subscribe(p1, k2));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(2));

    // 退订一个
    CHECK_TRUE(ep.unsubscribe(p1, k1));
    CHECK_FALSE(ep.is_subscribed(p1, k1));
    CHECK_TRUE(ep.is_subscribed(p1, k2));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(1));

    // 重复退订 -> false
    CHECK_FALSE(ep.unsubscribe(p1, k1));

    // A28：unsubscribe_all 返回清除条数
    CHECK_TRUE(ep.subscribe(p1, k1));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(2));
    CHECK_EQ(ep.unsubscribe_all(p1), static_cast<std::size_t>(2));
    CHECK_EQ(ep.total_subscriptions(), static_cast<std::size_t>(0));
    CHECK_FALSE(ep.is_subscribed(p1, k1));
    CHECK_FALSE(ep.is_subscribed(p1, k2));

    // 再清一次 -> 0
    CHECK_EQ(ep.unsubscribe_all(p1), static_cast<std::size_t>(0));

    // 不影响其他 peer
    const auto p2 = peer_of(2);
    CHECK_TRUE(ep.subscribe(p1, k1));
    CHECK_TRUE(ep.subscribe(p2, k1));
    CHECK_EQ(ep.unsubscribe_all(p1), static_cast<std::size_t>(1));
    CHECK_TRUE(ep.is_subscribed(p2, k1));

    // 边界：key 仍在（p2 还订阅着），但 p3 从未订阅过它 ->
    // "不存在返回 false"指的是 (peer, key) 这条关系不存在，不是 key 不存在。
    const auto p3 = peer_of(3);
    CHECK_FALSE(ep.unsubscribe(p3, k1));
    CHECK_TRUE(ep.is_subscribed(p2, k1));
    CHECK_EQ(ep.subscriber_count(k1), static_cast<std::size_t>(1));

    check::end("unsubscribe");
}

// ===========================================================================
//  发布：NOTIFICATION 头字段（A19、A24）
// ===========================================================================

void test_publish_ok() {
    if (!check::selected("publish_ok")) {
        return;
    }
    check::begin("publish_ok");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1234, 3));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));

    const auto p1 = peer_of(1);
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0001)));

    const auto deliveries = ep.publish(ev(0x1234, 0x8001), bytes_of({0xDE, 0xAD}));
    CHECK_EQ(deliveries.size(), static_cast<std::size_t>(1));
    if (deliveries.size() != 1) {
        check::end("publish_ok");
        return;
    }

    CHECK_EQ(deliveries[0].peer, p1);

    const auto &m = deliveries[0].message;
    CHECK_TRUE(m.header.message_id == ev(0x1234, 0x8001));
    CHECK_EQ(m.header.message_id.service, 0x1234);
    CHECK_EQ(m.header.message_id.member, 0x8001);

    // A19：事件报文不使用 Client ID
    CHECK_EQ(m.header.request_id.client, 0x0000);
    CHECK_EQ(m.header.request_id.session, 0x0000);

    CHECK_TRUE(m.header.message_type == sip::MessageType::Notification);
    CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
    // A24：版本来自服务绑定，不是调用方传
    CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 3u);
    CHECK_EQ(static_cast<unsigned>(m.header.protocol_version), sip::kProtocolVersion);

    CHECK_EQ(m.payload.size(), static_cast<std::size_t>(2));
    if (m.payload.size() == 2) {
        CHECK_EQ(static_cast<unsigned>(m.payload[0]), 0xDEu);
        CHECK_EQ(static_cast<unsigned>(m.payload[1]), 0xADu);
    }

    // 空 payload 合法
    const auto empty = ep.publish(ev(0x1234, 0x8001), {});
    CHECK_EQ(empty.size(), static_cast<std::size_t>(1));
    if (empty.size() == 1) {
        CHECK_EQ(empty[0].message.payload.size(), static_cast<std::size_t>(0));
    }

    check::end("publish_ok");
}

// ===========================================================================
//  隔离：跨服务 / 跨实例不能串台（A21、A22）
// ===========================================================================

void test_publish_isolation() {
    if (!check::selected("publish_isolation")) {
        return;
    }
    check::begin("publish_isolation");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1111, 1));
    CHECK_TRUE(ep.bind_service(0x2222, 1));

    // 两个服务用**同一个 eventgroup ID**
    CHECK_TRUE(ep.bind_event(ev(0x1111, 0x8001), 0x0001));
    CHECK_TRUE(ep.bind_event(ev(0x2222, 0x8001), 0x0001));

    const auto pa = peer_of(1);
    const auto pb = peer_of(2);

    CHECK_TRUE(ep.subscribe(pa, key_of(0x1111, 1, 0x0001)));
    CHECK_TRUE(ep.subscribe(pb, key_of(0x2222, 1, 0x0001)));

    // A21：发布服务 B 的事件，只到 pb，不到 pa
    {
        const auto d = ep.publish(ev(0x2222, 0x8001), bytes_of({0x22}));
        CHECK_EQ(d.size(), static_cast<std::size_t>(1));
        if (d.size() == 1) {
            CHECK_EQ(d[0].peer, pb);
        }
    }

    // A21：反向同理
    {
        const auto d = ep.publish(ev(0x1111, 0x8001), bytes_of({0x11}));
        CHECK_EQ(d.size(), static_cast<std::size_t>(1));
        if (d.size() == 1) {
            CHECK_EQ(d[0].peer, pa);
        }
    }

    // A22：订阅非本地实例必须被拒绝（不能登记"永远收不到"的死订阅）
    {
        const auto pc = peer_of(3);
        CHECK_FALSE(ep.subscribe(pc, key_of(0x1111, 2, 0x0001)));   // instance 2，本地实例是 1
        CHECK_FALSE(ep.is_subscribed(pc, key_of(0x1111, 2, 0x0001)));
        const auto d = ep.publish(ev(0x1111, 0x8001), {});
        CHECK_EQ(d.size(), static_cast<std::size_t>(1));            // 仍只投给已订阅的 pa
        if (d.size() == 1) {
            CHECK_EQ(d[0].peer, pa);
        }
    }

    // 同一服务同一 group、本地实例的订阅正常；非本地实例的订阅被拒
    {
        sip::EventPublisher ep2{sip::EventPublisher::Options{1}};
        CHECK_TRUE(ep2.bind_service(0x1111, 1));
        CHECK_TRUE(ep2.bind_event(ev(0x1111, 0x8001), 0x0001));
        const auto x = peer_of(10);
        const auto y = peer_of(11);
        CHECK_TRUE(ep2.subscribe(x, key_of(0x1111, 1, 0x0001)));
        CHECK_FALSE(ep2.subscribe(y, key_of(0x1111, 7, 0x0001)));
        const auto d = ep2.publish(ev(0x1111, 0x8001), {});
        CHECK_EQ(d.size(), static_cast<std::size_t>(1));
        if (d.size() == 1) {
            CHECK_EQ(d[0].peer, x);
        }
    }

    check::end("publish_isolation");
}

// ===========================================================================
//  未绑定事件 / 无订阅者（A42）
// ===========================================================================

void test_publish_unbound() {
    if (!check::selected("publish_unbound")) {
        return;
    }
    check::begin("publish_unbound");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    ep.reset_stats();

    // 事件从未绑定
    const auto d1 = ep.publish(ev(0x1234, 0x8001), bytes_of({0x01}));
    CHECK_EQ(d1.size(), static_cast<std::size_t>(0));
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(1));
    CHECK_EQ(ep.stats().published, static_cast<std::uint64_t>(0));
    CHECK_EQ(ep.stats().delivered, static_cast<std::uint64_t>(0));

    // 绑定了但没订阅者：算 published，delivered 为 0，不算 dropped
    CHECK_TRUE(ep.bind_service(0x1234, 1));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    const auto d2 = ep.publish(ev(0x1234, 0x8001), {});
    CHECK_EQ(d2.size(), static_cast<std::size_t>(0));
    CHECK_EQ(ep.stats().published, static_cast<std::uint64_t>(1));
    CHECK_EQ(ep.stats().delivered, static_cast<std::uint64_t>(0));
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(1));

    // 解绑后再发布 -> dropped 再 +1
    CHECK_TRUE(ep.unbind_event(ev(0x1234, 0x8001)));
    const auto d3 = ep.publish(ev(0x1234, 0x8001), {});
    CHECK_EQ(d3.size(), static_cast<std::size_t>(0));
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(2));

    check::end("publish_unbound");
}

// ===========================================================================
//  投递顺序（A42）
// ===========================================================================

void test_publish_ordering() {
    if (!check::selected("publish_ordering")) {
        return;
    }
    check::begin("publish_ordering");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1234, 1));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));

    // 故意乱序订阅
    const auto p5 = peer_of(5);
    const auto p1 = peer_of(1);
    const auto p3 = peer_of(3);
    CHECK_TRUE(ep.subscribe(p5, key_of(0x1234, 1, 0x0001)));
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0001)));
    CHECK_TRUE(ep.subscribe(p3, key_of(0x1234, 1, 0x0001)));

    const auto d = ep.publish(ev(0x1234, 0x8001), {});
    CHECK_EQ(d.size(), static_cast<std::size_t>(3));
    if (d.size() == 3) {
        CHECK_EQ(d[0].peer, p1);
        CHECK_EQ(d[1].peer, p3);
        CHECK_EQ(d[2].peer, p5);
    }

    check::end("publish_ordering");
}

// ===========================================================================
//  统计口径（A42）
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::EventPublisher ep{sip::EventPublisher::Options{1}};
    CHECK_TRUE(ep.bind_service(0x1234, 1));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8001), 0x0001));
    CHECK_TRUE(ep.bind_event(ev(0x1234, 0x8002), 0x0002));

    const auto p1 = peer_of(1);
    const auto p2 = peer_of(2);
    CHECK_TRUE(ep.subscribe(p1, key_of(0x1234, 1, 0x0001)));
    CHECK_TRUE(ep.subscribe(p2, key_of(0x1234, 1, 0x0001)));

    ep.reset_stats();

    // 一次 publish + 两个订阅者 -> published=1, delivered=2
    ep.publish(ev(0x1234, 0x8001), {});
    CHECK_EQ(ep.stats().published, static_cast<std::uint64_t>(1));
    CHECK_EQ(ep.stats().delivered, static_cast<std::uint64_t>(2));
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(0));

    // 另一个事件无订阅者 -> published +1, delivered 不变
    ep.publish(ev(0x1234, 0x8002), {});
    CHECK_EQ(ep.stats().published, static_cast<std::uint64_t>(2));
    CHECK_EQ(ep.stats().delivered, static_cast<std::uint64_t>(2));

    // 未绑定 -> dropped +1
    ep.publish(ev(0x9999, 0x8001), {});
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(1));

    // reset 清空
    ep.reset_stats();
    CHECK_EQ(ep.stats().published, static_cast<std::uint64_t>(0));
    CHECK_EQ(ep.stats().delivered, static_cast<std::uint64_t>(0));
    CHECK_EQ(ep.stats().dropped, static_cast<std::uint64_t>(0));

    check::end("stats");
}

// ===========================================================================
//  SubscriptionKey 比较（A20）
// ===========================================================================

void test_key_order() {
    if (!check::selected("key_order")) {
        return;
    }
    check::begin("key_order");

    const auto a = key_of(1, 1, 1);
    const auto b = key_of(1, 1, 2);
    const auto c = key_of(1, 2, 1);
    const auto d = key_of(2, 1, 1);

    // 比较顺序：(service, instance, eventgroup)
    CHECK_TRUE(a < b);
    CHECK_TRUE(b < c);
    CHECK_TRUE(c < d);
    CHECK_FALSE(a < a);

    CHECK_TRUE(a == key_of(1, 1, 1));
    CHECK_FALSE(a == b);
    CHECK_TRUE(a != b);
    CHECK_FALSE(a != key_of(1, 1, 1));

    // 自身与副本相等
    auto copy = a;
    CHECK_TRUE(copy == a);

    check::end("key_order");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_service_bind();
    test_event_bind();
    test_subscribe_rules();
    test_unsubscribe();
    test_publish_ok();
    test_publish_isolation();
    test_publish_unbound();
    test_publish_ordering();
    test_stats();
    test_key_order();

    return check::summary();
}