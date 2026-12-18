// SOME/IP 事件订阅与发布测试
//
// 运行：
//   ~/build/debug/tests/test_someip_event
//   ~/build/debug/tests/test_someip_event publish    # 只跑名字含 publish 的用例

#include "check.h"
#include "gateway/someip/event.h"

#include <cstdint>
#include <vector>

namespace {

namespace sip = gateway::someip;

std::vector<std::uint8_t> bytes_of(std::initializer_list<unsigned> init) {
    std::vector<std::uint8_t> v;
    v.reserve(init.size());
    for (unsigned x : init) {
        v.push_back(static_cast<std::uint8_t>(x));
    }
    return v;
}

constexpr sip::MessageId kSpeed{0x1000, 0x0001};
constexpr sip::MessageId kTemp{0x1000, 0x0002};
constexpr sip::MessageId kRpm{0x1000, 0x0003};

constexpr std::uint16_t kGroupVehicle = 0x0001;
constexpr std::uint16_t kGroupEngine = 0x0002;

// ===========================================================================
//  SubscribeEventgroup 解析
// ===========================================================================

void test_parse() {
    if (!check::selected("parse")) {
        return;
    }
    check::begin("parse");

    // 正常：Eventgroup ID = 0x0001
    {
        const auto id = sip::parse_subscribe_eventgroup(bytes_of({0x00, 0x01, 0xFF, 0xFF, 0xFF, 0x00}));
        CHECK_TRUE(id.has_value());
        if (id.has_value()) {
            CHECK_EQ(*id, static_cast<std::uint16_t>(0x0001));
        }
    }

    // 大端序：0x1234 是 12 34，不是 34 12
    {
        const auto id = sip::parse_subscribe_eventgroup(bytes_of({0x12, 0x34}));
        CHECK_TRUE(id.has_value());
        if (id.has_value()) {
            CHECK_EQ(*id, static_cast<std::uint16_t>(0x1234));
        }
    }

    // 正好 2 字节，够
    {
        const auto id = sip::parse_subscribe_eventgroup(bytes_of({0x00, 0x02}));
        CHECK_TRUE(id.has_value());
        if (id.has_value()) {
            CHECK_EQ(*id, static_cast<std::uint16_t>(2));
        }
    }

    // 不足 2 字节
    CHECK_FALSE(sip::parse_subscribe_eventgroup({}).has_value());
    CHECK_FALSE(sip::parse_subscribe_eventgroup(bytes_of({0x01})).has_value());

    // 固定 MessageId 常量
    CHECK_EQ(sip::kSubscribeEventgroupId.service, static_cast<std::uint16_t>(0xFFFF));
    CHECK_EQ(sip::kSubscribeEventgroupId.member, static_cast<std::uint16_t>(0x0001));

    check::end("parse");
}

// ===========================================================================
//  事件归属
// ===========================================================================

void test_bind() {
    if (!check::selected("bind")) {
        return;
    }
    check::begin("bind");

    sip::EventPublisher pub;

    // 未绑定
    CHECK_FALSE(pub.eventgroup_of(kSpeed).has_value());

    // 绑定后能查到
    CHECK_TRUE(pub.bind_event(kSpeed, kGroupVehicle));
    CHECK_TRUE(pub.eventgroup_of(kSpeed).has_value());
    if (pub.eventgroup_of(kSpeed).has_value()) {
        CHECK_EQ(*pub.eventgroup_of(kSpeed), kGroupVehicle);
    }

    // 重复绑定：以最后一次为准
    CHECK_TRUE(pub.bind_event(kSpeed, kGroupEngine));
    if (pub.eventgroup_of(kSpeed).has_value()) {
        CHECK_EQ(*pub.eventgroup_of(kSpeed), kGroupEngine);
    }

    // 多个事件绑到同一组
    CHECK_TRUE(pub.bind_event(kTemp, kGroupEngine));
    CHECK_TRUE(pub.bind_event(kRpm, kGroupEngine));

    // 解绑
    CHECK_TRUE(pub.unbind_event(kTemp));
    CHECK_FALSE(pub.eventgroup_of(kTemp).has_value());
    // 其他还在
    CHECK_TRUE(pub.eventgroup_of(kSpeed).has_value());
    CHECK_TRUE(pub.eventgroup_of(kRpm).has_value());

    // 解绑不存在的
    CHECK_FALSE(pub.unbind_event(kTemp));

    check::end("bind");
}

// ===========================================================================
//  订阅
// ===========================================================================

void test_subscribe() {
    if (!check::selected("subscribe")) {
        return;
    }
    check::begin("subscribe");

    sip::EventPublisher pub;
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(0));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(0));

    // 正常订阅
    CHECK_TRUE(pub.subscribe(100, 0x0001, kGroupVehicle));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(1));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(1));
    CHECK_TRUE(pub.is_subscribed(100, kGroupVehicle));
    CHECK_FALSE(pub.is_subscribed(101, kGroupVehicle));

    // 幂等：重复订阅返回 true，但计数不变
    CHECK_TRUE(pub.subscribe(100, 0x0001, kGroupVehicle));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(1));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(1));

    // 另一个连接订阅同一组
    CHECK_TRUE(pub.subscribe(200, 0x0002, kGroupVehicle));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(2));

    // 同一连接订阅第二个组
    CHECK_TRUE(pub.subscribe(100, 0x0001, kGroupEngine));
    CHECK_EQ(pub.subscriber_count(kGroupEngine), static_cast<std::size_t>(1));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(2));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(3));

    // 同一连接可以同时在两个组里
    CHECK_TRUE(pub.is_subscribed(100, kGroupVehicle));
    CHECK_TRUE(pub.is_subscribed(100, kGroupEngine));

    check::end("subscribe");
}

// ===========================================================================
//  退订
// ===========================================================================

void test_unsubscribe() {
    if (!check::selected("unsubscribe")) {
        return;
    }
    check::begin("unsubscribe");

    sip::EventPublisher pub;
    pub.subscribe(100, 1, kGroupVehicle);
    pub.subscribe(100, 1, kGroupEngine);
    pub.subscribe(200, 2, kGroupVehicle);
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(3));

    // 退订一个
    CHECK_TRUE(pub.unsubscribe(100, kGroupVehicle));
    CHECK_FALSE(pub.is_subscribed(100, kGroupVehicle));
    CHECK_EQ(pub.subscriber_count(kGroupVehicle), static_cast<std::size_t>(1));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(2));

    // 退订不存在
    CHECK_FALSE(pub.unsubscribe(100, kGroupVehicle));
    CHECK_FALSE(pub.unsubscribe(999, kGroupVehicle));

    // unsubscribe_all 清理一个连接的所有组
    const std::size_t removed = pub.unsubscribe_all(100);
    CHECK_EQ(removed, static_cast<std::size_t>(1));  // 只剩 kGroupEngine
    CHECK_FALSE(pub.is_subscribed(100, kGroupEngine));
    CHECK_FALSE(pub.is_subscribed(100, kGroupVehicle));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(1));
    // 别人不受影响
    CHECK_TRUE(pub.is_subscribed(200, kGroupVehicle));

    // 再清一次没东西可清
    CHECK_EQ(pub.unsubscribe_all(100), static_cast<std::size_t>(0));

    // 清一个多组订阅的连接
    pub.subscribe(300, 3, kGroupVehicle);
    pub.subscribe(300, 3, kGroupEngine);
    CHECK_EQ(pub.unsubscribe_all(300), static_cast<std::size_t>(2));
    CHECK_EQ(pub.total_subscriptions(), static_cast<std::size_t>(1));

    check::end("unsubscribe");
}

// ===========================================================================
//  发布
// ===========================================================================

void test_publish() {
    if (!check::selected("publish")) {
        return;
    }
    check::begin("publish");

    sip::EventPublisher pub;

    // 事件没绑定 -> 空
    CHECK_EQ(pub.publish(kSpeed, 1, bytes_of({0x01})).size(), static_cast<std::size_t>(0));

    pub.bind_event(kSpeed, kGroupVehicle);
    pub.bind_event(kRpm, kGroupEngine);

    // 绑定了但没人订阅 -> 空
    CHECK_EQ(pub.publish(kSpeed, 1, bytes_of({0x01})).size(), static_cast<std::size_t>(0));

    // 两个订阅者
    pub.subscribe(300, 0x0003, kGroupVehicle);
    pub.subscribe(100, 0x0001, kGroupVehicle);

    const auto out = pub.publish(kSpeed, 7, bytes_of({0xAA, 0xBB}));
    CHECK_EQ(out.size(), static_cast<std::size_t>(2));

    if (out.size() == 2) {
        // 按 connection 升序：100 在 300 前面
        CHECK_EQ(out[0].connection, static_cast<std::uint64_t>(100));
        CHECK_EQ(out[1].connection, static_cast<std::uint64_t>(300));

        // 报文内容
        const auto& m = out[0].message;
        CHECK_TRUE(m.header.message_id == kSpeed);
        CHECK_EQ(m.header.message_id.service, 0x1000);
        CHECK_EQ(m.header.message_id.member, 0x0001);
        CHECK_TRUE(m.header.message_type == sip::MessageType::Notification);
        CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
        CHECK_EQ(static_cast<unsigned>(m.header.protocol_version), 0x01u);
        CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 7u);

        // request_id：client = 订阅者的 client_id，session = 0
        CHECK_EQ(m.header.request_id.client, static_cast<std::uint16_t>(0x0001));
        CHECK_EQ(m.header.request_id.session, static_cast<std::uint16_t>(0));

        // 第二个订阅者的 client_id 是 0x0003
        CHECK_EQ(out[1].message.header.request_id.client, static_cast<std::uint16_t>(0x0003));

        // payload 原样
        CHECK_EQ(m.payload.size(), static_cast<std::size_t>(2));
        if (m.payload.size() == 2) {
            CHECK_EQ(static_cast<unsigned>(m.payload[0]), 0xAAu);
            CHECK_EQ(static_cast<unsigned>(m.payload[1]), 0xBBu);
        }
    }

    // 另一个组的事件只发给订阅该组的人
    pub.subscribe(200, 0x0002, kGroupEngine);
    const auto out2 = pub.publish(kRpm, 7, {});
    CHECK_EQ(out2.size(), static_cast<std::size_t>(1));
    if (out2.size() == 1) {
        CHECK_EQ(out2[0].connection, static_cast<std::uint64_t>(200));
        CHECK_EQ(out2[0].message.header.request_id.client, static_cast<std::uint16_t>(0x0002));
        CHECK_EQ(out2[0].message.payload.size(), static_cast<std::size_t>(0));
    }

    // 空 payload 合法
    const auto out3 = pub.publish(kSpeed, 7, {});
    CHECK_EQ(out3.size(), static_cast<std::size_t>(2));
    if (!out3.empty()) {
        CHECK_EQ(out3[0].message.payload.size(), static_cast<std::size_t>(0));
    }

    // 退订后不再收到
    pub.unsubscribe(100, kGroupVehicle);
    const auto out4 = pub.publish(kSpeed, 7, {});
    CHECK_EQ(out4.size(), static_cast<std::size_t>(1));
    if (out4.size() == 1) {
        CHECK_EQ(out4[0].connection, static_cast<std::uint64_t>(300));
    }

    // 断开清理后不再收到
    pub.unsubscribe_all(300);
    CHECK_EQ(pub.publish(kSpeed, 7, {}).size(), static_cast<std::size_t>(0));

    check::end("publish");
}

// ===========================================================================
//  统计
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::EventPublisher pub;
    CHECK_EQ(pub.stats().published, static_cast<std::uint64_t>(0));

    // 未绑定 -> dropped
    pub.publish(kSpeed, 1, {});
    CHECK_EQ(pub.stats().dropped, static_cast<std::uint64_t>(1));
    CHECK_EQ(pub.stats().published, static_cast<std::uint64_t>(0));

    // 绑定但无订阅者 -> dropped
    pub.bind_event(kSpeed, kGroupVehicle);
    pub.publish(kSpeed, 1, {});
    CHECK_EQ(pub.stats().dropped, static_cast<std::uint64_t>(2));

    // 有订阅者 -> published + delivered
    pub.subscribe(100, 1, kGroupVehicle);
    pub.subscribe(200, 2, kGroupVehicle);
    const auto out = pub.publish(kSpeed, 1, {});
    CHECK_EQ(out.size(), static_cast<std::size_t>(2));
    CHECK_EQ(pub.stats().published, static_cast<std::uint64_t>(1));
    CHECK_EQ(pub.stats().delivered, static_cast<std::uint64_t>(2));

    // 再发一次累积
    pub.publish(kSpeed, 1, {});
    CHECK_EQ(pub.stats().published, static_cast<std::uint64_t>(2));
    CHECK_EQ(pub.stats().delivered, static_cast<std::uint64_t>(4));

    // 重置
    pub.reset_stats();
    CHECK_EQ(pub.stats().published, static_cast<std::uint64_t>(0));
    CHECK_EQ(pub.stats().delivered, static_cast<std::uint64_t>(0));
    CHECK_EQ(pub.stats().dropped, static_cast<std::uint64_t>(0));

    check::end("stats");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_parse();
    test_bind();
    test_subscribe();
    test_unsubscribe();
    test_publish();
    test_stats();

    return check::summary();
}