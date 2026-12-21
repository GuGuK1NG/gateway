// SOME/IP 网关应用核心测试（M3.2.7b）
//
// 运行：
//   ~/build/debug/tests/test_gateway_core
//   ~/build/debug/tests/test_gateway_core requests      # 只跑名字含该子串的用例
//
// 不依赖 socket / vcan：用假 PeerEvent + 内存字节直接驱动 core；只读 tests/data/sample.dbc。
// 对应验收：docs/M3.2.7_core与TCP整合讨论.md §1 的 A11–A27、A39–A40 的 core 侧部分。

#include "check.h"
#include "gateway/base/peer_id.h"
#include "gateway/can/can_frame.h"
#include "gateway/can/dbc.h"
#include "gateway/core/someip_gateway.h"
#include "gateway/someip/message.h"
#include "gateway/someip/sd.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace core = gateway::core;
namespace sip = gateway::someip;
namespace base = gateway::base;
namespace can = gateway::can;

// ---------------------------------------------------------------------------
//  sample.dbc（只读一次）
// ---------------------------------------------------------------------------

const can::DbcDatabase &sample_db() {
    static can::DbcDatabase db;
    static const bool loaded = db.load_file(std::string(DBC_TEST_DATA_DIR) + "/sample.dbc");
    (void)loaded;
    return db;
}

// ---------------------------------------------------------------------------
//  基础配置与非法配置工厂
// ---------------------------------------------------------------------------

sip::SubscriptionKey key_of(std::uint16_t service, std::uint16_t instance,
                            std::uint16_t eventgroup) {
    return sip::SubscriptionKey{service, instance, eventgroup};
}

sip::MessageId msg_id(std::uint16_t service, std::uint16_t member) {
    return sip::MessageId{service, member};
}

core::Config base_config(bool with_static_subs = true) {
    core::Config c;
    c.db = &sample_db();
    c.local_instance = 1;
    c.services = {core::ServiceConfig{0x1234, 1}};

    core::EventRule engine;
    engine.event = sip::MessageId{0x1234, 0x8001};
    engine.eventgroup = 0x0001;
    engine.period_ms = 100;
    engine.fields = {
        core::SignalField{1000, "EngineSpeed", core::FieldType::F32, core::ValueSource::Physical},
        core::SignalField{1000, "CoolantTemp", core::FieldType::F32, core::ValueSource::Physical},
    };

    core::EventRule vehicle;
    vehicle.event = sip::MessageId{0x1234, 0x8002};
    vehicle.eventgroup = 0x0002;
    vehicle.period_ms = 200;
    vehicle.fields = {
        core::SignalField{1024, "WheelSpeed", core::FieldType::F32, core::ValueSource::Physical},
        core::SignalField{1024, "BrakeActive", core::FieldType::U8, core::ValueSource::Raw},
    };

    c.events = {engine, vehicle};
    c.latest_methods = {
        core::LatestMethodConfig{sip::MessageId{0x1234, 0x0001}, sip::MessageId{0x1234, 0x8001}},
        core::LatestMethodConfig{sip::MessageId{0x1234, 0x0002}, sip::MessageId{0x1234, 0x8002}},
    };
    if (with_static_subs) {
        c.static_subscriptions = {key_of(0x1234, 1, 0x0001), key_of(0x1234, 1, 0x0002)};
    }
    return c;
}

/// 只保留 EngineData 规则与 GetEngineData 方法（period 100ms），适合周期测试。
core::Config config_only_engine(bool with_static_sub) {
    core::Config c = base_config(false);
    c.events.resize(1);
    c.latest_methods.resize(1);
    if (with_static_sub) {
        c.static_subscriptions = {key_of(0x1234, 1, 0x0001)};
    }
    return c;
}

// ---------------------------------------------------------------------------
//  帧 / 报文构造
// ---------------------------------------------------------------------------

/// EngineData 帧（ID 1000）：EngineSpeed=1165.0rpm、CoolantTemp=-60.0degC
can::CanFrame engine_frame() {
    can::CanFrame f;
    f.id = 1000;
    f.dlc = 8;
    f.data[0] = 0x34;
    f.data[1] = 0x12;
    f.data[2] = 0xEC;
    return f;
}

/// VehicleSpeed 帧（ID 1024）：WheelSpeed=46.60km/h、BrakeActive=1
can::CanFrame vehicle_frame() {
    can::CanFrame f;
    f.id = 1024;
    f.dlc = 8;
    f.data[0] = 0x12;
    f.data[1] = 0x34;
    f.data[2] = 0x10; // BrakeActive: 20|1@1+ -> byte2 bit4
    return f;
}

/// EngineData 帧的第二个版本：EngineSpeed=2000.0rpm、CoolantTemp=-20.0degC
can::CanFrame engine_frame2() {
    can::CanFrame f;
    f.id = 1000;
    f.dlc = 8;
    f.data[0] = 0x40; // raw 8000 (0x1F40) -> 2000.0 rpm
    f.data[1] = 0x1F;
    f.data[2] = 0x14; // raw 20 -> -20.0 degC
    return f;
}

base::PeerId peer(std::uint64_t n) {
    return base::make_peer_id(base::TransportKind::Tcp, n);
}

core::PeerEvent ev_connected(base::PeerId p) {
    core::PeerEvent e;
    e.kind = core::PeerEvent::Kind::Connected;
    e.peer = p;
    return e;
}

core::PeerEvent ev_data(base::PeerId p, std::vector<std::uint8_t> bytes) {
    core::PeerEvent e;
    e.kind = core::PeerEvent::Kind::Data;
    e.peer = p;
    e.data = std::move(bytes);
    return e;
}

core::PeerEvent ev_closed(base::PeerId p) {
    core::PeerEvent e;
    e.kind = core::PeerEvent::Kind::Closed;
    e.peer = p;
    return e;
}

std::vector<std::uint8_t> encode(const sip::Message &m) {
    return sip::encode_message(m);
}

sip::Message make_request(std::uint16_t service, std::uint16_t member, std::uint8_t iface,
                          std::uint16_t client, std::uint16_t session,
                          std::vector<std::uint8_t> payload = {}) {
    sip::Message m;
    m.header.message_id = sip::MessageId{service, member};
    m.header.request_id = sip::RequestId{client, session};
    m.header.protocol_version = sip::kProtocolVersion;
    m.header.interface_version = iface;
    m.header.message_type = sip::MessageType::Request;
    m.header.return_code = sip::ReturnCode::Ok;
    m.payload = std::move(payload);
    return m;
}

std::vector<std::uint8_t> concat(std::vector<std::uint8_t> a,
                                 const std::vector<std::uint8_t> &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

bool decode_out(const core::Outbound &o, sip::Message &msg) {
    return sip::decode_message(o.bytes, msg) == sip::DecodeStatus::Ok;
}

std::vector<std::uint8_t> golden_engine_payload() {
    return {0x44, 0x91, 0xA0, 0x00, 0xC2, 0x70, 0x00, 0x00};
}
std::vector<std::uint8_t> golden_engine_payload2() {
    return {0x44, 0xFA, 0x00, 0x00, 0xC1, 0xA0, 0x00, 0x00};
}
std::vector<std::uint8_t> golden_vehicle_payload() {
    return {0x42, 0x3A, 0x66, 0x66, 0x01};
}

// ===========================================================================
//  入口与配置校验（A11、A12、A12b、A13）
// ===========================================================================

void test_init() {
    if (!check::selected("init")) {
        return;
    }
    check::begin("init");

    CHECK_TRUE(sample_db().message_count() >= 2);

    // 合法配置：首次 init 成功，第二次 init 返回 false
    {
        core::SomeIpGateway gw(base_config(true));
        CHECK_FALSE(gw.initialized());
        CHECK_TRUE(gw.init());
        CHECK_TRUE(gw.initialized());
        CHECK_FALSE(gw.init());
        CHECK_TRUE(gw.initialized());
    }
    // 不含静态订阅的合法配置
    {
        core::SomeIpGateway gw(base_config(false));
        CHECK_TRUE(gw.init());
    }

    // 失败的 init：对象保持未初始化，之后所有操作都是 no-op、不计数
    {
        core::Config bad = base_config(false);
        bad.db = nullptr;
        core::SomeIpGateway gw(std::move(bad));
        CHECK_FALSE(gw.init());
        CHECK_FALSE(gw.initialized());
        CHECK_FALSE(gw.init()); // 失败后不可重试

        gw.handle_peer_event(ev_connected(peer(1)));
        gw.handle_peer_event(ev_data(peer(1), {0x00}));
        gw.handle_can_frame(engine_frame());
        gw.on_tick(1000);

        CHECK_TRUE(gw.take_outbound().empty());
        CHECK_TRUE(gw.take_peer_closes().empty());
        CHECK_EQ(gw.stats().peer_events, std::uint64_t{0});
        CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{0});
        CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});
        CHECK_EQ(gw.stats().can_frames, std::uint64_t{0});
        CHECK_EQ(gw.stats().messages_in, std::uint64_t{0});
        CHECK_EQ(gw.stats().messages_out, std::uint64_t{0});
        CHECK_EQ(gw.stats().events_published, std::uint64_t{0});
        CHECK_EQ(gw.service_stats().requests, std::uint64_t{0});
        CHECK_EQ(gw.event_stats().published, std::uint64_t{0});
    }

    check::end("init");
}

void test_invalid_config() {
    if (!check::selected("invalid_config")) {
        return;
    }
    check::begin("invalid_config");

    const auto init_result = [](core::Config c) {
        core::SomeIpGateway gw(std::move(c));
        return gw.init();
    };
    auto c = [&]() { return base_config(false); };

    // db / local_instance
    {
        auto x = c();
        x.db = nullptr;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.local_instance = 0x0000;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.local_instance = 0xFFFF;
        CHECK_FALSE(init_result(std::move(x)));
    }

    // services
    {
        auto x = c();
        x.services[0].service = 0x0000;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.services[0].service = 0xFFFF;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.services.push_back(core::ServiceConfig{0x1234, 2}); // 重复 service
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].event = sip::MessageId{0x5678, 0x8001}; // service 未配置
        CHECK_FALSE(init_result(std::move(x)));
    }

    // event 本身
    {
        auto x = c();
        x.events[0].event = sip::MessageId{0x1234, 0x0000};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].event = sip::MessageId{0x1234, 0x7FFF};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].event = sip::MessageId{0x1234, 0xFFFF};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].eventgroup = 0x0000;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].eventgroup = 0xFFFF;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].period_ms = 0;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].fields.clear();
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events.push_back(x.events[0]); // 重复 event
        CHECK_FALSE(init_result(std::move(x)));
    }

    // 字段：DBC 存在性
    {
        auto x = c();
        x.events[0].fields[0].can_id = 9999;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.events[0].fields[0].signal_name = "NoSuchSignal";
        CHECK_FALSE(init_result(std::move(x)));
    }

    // 字段：type/source 与 DBC 位宽、符号匹配（A12b）
    {
        auto x = c(); // EngineSpeed 是 16 位无符号 -> U8 不合法（length > 8）
        x.events[0].fields[0].type = core::FieldType::U8;
        x.events[0].fields[0].source = core::ValueSource::Raw;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c(); // CoolantTemp 是 8 位有符号 -> U32 不合法（signed）
        x.events[0].fields[1].type = core::FieldType::U32;
        x.events[0].fields[1].source = core::ValueSource::Raw;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c(); // CoolantTemp 是 8 位有符号 -> U8 不合法（signed）
        x.events[0].fields[1].type = core::FieldType::U8;
        x.events[0].fields[1].source = core::ValueSource::Raw;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c(); // WheelSpeed 是 16 位无符号 -> I32 不合法（signed）
        x.events[1].fields[0].type = core::FieldType::I32;
        x.events[1].fields[0].source = core::ValueSource::Raw;
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c(); // 整型字段不允许 Physical source（即便位宽匹配）
        x.events[0].fields[0].type = core::FieldType::U32;
        x.events[0].fields[0].source = core::ValueSource::Physical;
        CHECK_FALSE(init_result(std::move(x)));
    }

    // latest_methods
    {
        auto x = c();
        x.latest_methods[0].event = sip::MessageId{0x1234, 0x8009}; // 未绑定事件
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.latest_methods[0].method = sip::MessageId{0x1234, 0x0000};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.latest_methods[0].method = sip::MessageId{0x1234, 0x8000};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c(); // method 与 event 不同 service
        x.services.push_back(core::ServiceConfig{0x5678, 1});
        x.latest_methods[0].method = sip::MessageId{0x5678, 0x0001};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.latest_methods.push_back(x.latest_methods[0]); // 重复 method
        CHECK_FALSE(init_result(std::move(x)));
    }

    // static_subscriptions
    {
        auto x = c();
        x.static_subscriptions = {key_of(0x5678, 1, 0x0001)}; // service 未配置
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.static_subscriptions = {key_of(0x1234, 2, 0x0001)}; // instance 不是本地实例
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.static_subscriptions = {key_of(0x1234, 1, 0x0000)};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.static_subscriptions = {key_of(0x1234, 1, 0xFFFF)};
        CHECK_FALSE(init_result(std::move(x)));
    }
    {
        auto x = c();
        x.static_subscriptions = {key_of(0x1234, 1, 0x0009)}; // 该组没有事件
        CHECK_FALSE(init_result(std::move(x)));
    }

    // 合法基线
    CHECK_TRUE(init_result(base_config(true)));
    CHECK_TRUE(init_result(base_config(false)));

    check::end("invalid_config");
}

// ===========================================================================
//  Peer 生命周期与静态订阅（A13、A14、A18）
// ===========================================================================

void test_peer_lifecycle() {
    if (!check::selected("peer_lifecycle")) {
        return;
    }
    check::begin("peer_lifecycle");

    core::SomeIpGateway gw(base_config(true));
    CHECK_TRUE(gw.init());

    const auto p1 = peer(1);
    const auto p2 = peer(2);

    // 非法 PeerId：Connected 被拒绝
    gw.handle_peer_event(ev_connected(base::kInvalidPeerId));
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{1});
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{1});
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});

    // 未知 Peer 的 Data：忽略
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 1, 1))));
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{2});
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{2});
    CHECK_TRUE(gw.take_outbound().empty());

    // Connected：peers_active=1；重复 Connected 视为重置（不重复订阅）
    gw.handle_peer_event(ev_connected(p1));
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{1});
    gw.handle_peer_event(ev_connected(p1));
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{4});
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{2});
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{1});

    // 静态订阅生效：EngineData 发布给 p1，且重复 Connected 没有造成重复投递
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            CHECK_EQ(out[0].peer, p1);
        }
    }
    CHECK_EQ(gw.stats().messages_out, std::uint64_t{1});

    // Closed：清订阅/Framer，peers_active=0；之后的发布不再投递
    gw.handle_peer_event(ev_closed(p1));
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{5});

    // 重连后重新订阅；规则的历史值仍在，下一次到期即可发布
    gw.handle_peer_event(ev_connected(p1));
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{1});
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{6});
    gw.on_tick(1100);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            CHECK_EQ(out[0].peer, p1);
        }
    }
    CHECK_EQ(gw.stats().messages_out, std::uint64_t{2});

    // 未知 peer 的 Closed：忽略并计数；重复 Closed 不下溢
    gw.handle_peer_event(ev_closed(p2));
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{3});
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{7});
    gw.handle_peer_event(ev_closed(p1));
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});
    gw.handle_peer_event(ev_closed(p1));
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{9});
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{4});

    // 非法 PeerId 的 Data / Closed 也被拒绝
    const auto invalid_transport = base::make_peer_id(base::TransportKind::Unknown, 7);
    gw.handle_peer_event(ev_data(invalid_transport, {0x00}));
    gw.handle_peer_event(ev_closed(base::kInvalidPeerId));
    CHECK_EQ(gw.stats().peer_events, std::uint64_t{11});
    CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{6});
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});
    CHECK_EQ(gw.stats().broken_streams, std::uint64_t{0});

    check::end("peer_lifecycle");
}

// ===========================================================================
//  请求/响应、分帧、错误与清理（A15、A16、A17、A26）
// ===========================================================================

void test_requests() {
    if (!check::selected("requests")) {
        return;
    }
    check::begin("requests");

    core::SomeIpGateway gw(base_config(false));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);

    gw.handle_peer_event(ev_connected(p1));

    std::uint64_t total_out = 0;
    const auto take = [&]() {
        auto out = gw.take_outbound();
        total_out += out.size();
        return out;
    };

    // 1) 无 CAN 数据：GetEngineData → RESPONSE + NotReady + 空 payload
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 1))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Response);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::NotReady);
            CHECK_EQ(m.header.message_id.service, 0x1234);
            CHECK_EQ(m.header.message_id.member, 0x0001);
            CHECK_EQ(m.header.request_id.client, 0x0011);
            CHECK_EQ(m.header.request_id.session, 1);
            CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 1u);
            CHECK_EQ(m.payload.size(), std::size_t{0});
        }
    }

    // 2) 注入 EngineData 帧 + tick；无订阅者 -> 无 outbound，但 published +1
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);
    CHECK_TRUE(take().empty());
    CHECK_EQ(gw.event_stats().published, std::uint64_t{1});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{0});

    // 3) GetEngineData → Ok + 金标 payload
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 2))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Response);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_engine_payload());
            CHECK_EQ(m.header.request_id.session, 2);
        }
    }

    // 4) GetVehicleStatus 尚未有数据 → NotReady
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0002, 1, 0x0011, 3))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::NotReady);
            CHECK_EQ(m.payload.size(), std::size_t{0});
        }
    }

    // 5) 注入 VehicleSpeed 帧 + tick，再查
    gw.handle_can_frame(vehicle_frame());
    gw.on_tick(1050); // 只让 VehicleStatus 首次发布；EngineData 要到 1100 才到期
    CHECK_TRUE(take().empty());
    CHECK_EQ(gw.event_stats().published, std::uint64_t{2});

    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0002, 1, 0x0011, 4))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_vehicle_payload());
        }
    }

    // 6) 未知服务 → ERROR UnknownService
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x9999, 0x0001, 1, 0x0011, 5))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Error);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::UnknownService);
            CHECK_EQ(m.header.message_id.service, 0x9999);
            CHECK_EQ(m.header.request_id.session, 5);
        }
    }

    // 7) 未知方法 → ERROR UnknownMethod
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0009, 1, 0x0011, 6))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Error);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::UnknownMethod);
        }
    }

    // 8) 版本不符 → ERROR WrongInterfaceVersion，且回显请求版本 2
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 2, 0x0011, 7))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Error);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::WrongInterfaceVersion);
            CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 2u);
        }
    }

    // 9) REQUEST_NO_RETURN：不回包；service stats 的 no_return +1
    {
        auto m = make_request(0x1234, 0x0001, 1, 0x0011, 9);
        m.header.message_type = sip::MessageType::RequestNoReturn;
        gw.handle_peer_event(ev_data(p1, encode(m)));
        CHECK_TRUE(take().empty());
    }
    CHECK_EQ(gw.service_stats().no_return, std::uint64_t{1});

    // 10) 入站 NOTIFICATION（非 SD）→ ServiceServer 忽略
    {
        sip::Message m;
        m.header.message_id = sip::MessageId{0x1234, 0x8001};
        m.header.request_id = sip::RequestId{0x0011, 10};
        m.header.protocol_version = sip::kProtocolVersion;
        m.header.interface_version = 1;
        m.header.message_type = sip::MessageType::Notification;
        m.payload = {0x01};
        gw.handle_peer_event(ev_data(p1, encode(m)));
        CHECK_TRUE(take().empty());
    }
    CHECK_EQ(gw.service_stats().ignored, std::uint64_t{1});

    // 11) SD 报文：只计 messages_sd，不进 ServiceServer（ignored 不变）
    {
        const std::uint64_t before = gw.stats().messages_in;
        sip::Message sd;
        sd.header.message_id = sip::kSdMessageId;
        sd.header.request_id = sip::RequestId{0, 0};
        sd.header.protocol_version = sip::kProtocolVersion;
        sd.header.interface_version = 1;
        sd.header.message_type = sip::MessageType::Notification;
        // 合法的最小 SD payload：Flags/Reserved + entries_len=0 + options_len=0
        sd.payload = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        gw.handle_peer_event(ev_data(p1, encode(sd)));
        CHECK_TRUE(take().empty());
        CHECK_EQ(gw.stats().messages_sd, std::uint64_t{1});
        CHECK_EQ(gw.stats().messages_in, before + 1);
        CHECK_EQ(gw.service_stats().ignored, std::uint64_t{1});
    }

    // 12) 半包：同一条 REQUEST 分两次喂
    {
        const auto bytes = encode(make_request(0x1234, 0x0001, 1, 0x0011, 11));
        const std::size_t half = bytes.size() / 2;
        gw.handle_peer_event(ev_data(p1, std::vector<std::uint8_t>(bytes.begin(),
                                                                   bytes.begin() + static_cast<std::ptrdiff_t>(half))));
        CHECK_TRUE(take().empty());
        gw.handle_peer_event(ev_data(p1, std::vector<std::uint8_t>(
                                                bytes.begin() + static_cast<std::ptrdiff_t>(half),
                                                bytes.end())));
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_engine_payload());
            CHECK_EQ(m.header.request_id.session, 11);
        }
    }

    // 13) 粘包：两条 REQUEST 一次喂，按序两个 RESPONSE
    {
        auto bytes = encode(make_request(0x1234, 0x0001, 1, 0x0011, 12));
        bytes = concat(std::move(bytes), encode(make_request(0x1234, 0x0002, 1, 0x0011, 13)));
        gw.handle_peer_event(ev_data(p1, std::move(bytes)));
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{2});
        if (out.size() == 2) {
            sip::Message m1;
            sip::Message m2;
            CHECK_TRUE(decode_out(out[0], m1));
            CHECK_TRUE(decode_out(out[1], m2));
            CHECK_EQ(m1.header.request_id.session, 12);
            CHECK_EQ(m2.header.request_id.session, 13);
            CHECK_TRUE(m1.payload == golden_engine_payload());
            CHECK_TRUE(m2.payload == golden_vehicle_payload());
        }
    }

    // 14) 内容非法被 Framer 跳过；同批的合法请求照常响应
    {
        auto bad = encode(make_request(0x1234, 0x0001, 1, 0x0011, 14));
        bad[12] = 0x02; // 协议版本非法
        auto bytes = concat(std::move(bad), encode(make_request(0x1234, 0x0001, 1, 0x0011, 15)));
        gw.handle_peer_event(ev_data(p1, std::move(bytes)));
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_EQ(m.header.request_id.session, 15);
        }
    }

    // 15) 长度非法 → 流损坏：清理 Peer + 一条 close 请求；后续 Data 忽略
    {
        std::vector<std::uint8_t> bad = {0x12, 0x34, 0x80, 0x01,
                                         0xFF, 0xFF, 0xFF, 0xFF,
                                         0x00, 0x00, 0x00, 0x00,
                                         0x01, 0x01, 0x02, 0x00};
        gw.handle_peer_event(ev_data(p1, std::move(bad)));
        CHECK_TRUE(take().empty());
        const auto closes = gw.take_peer_closes();
        CHECK_EQ(closes.size(), std::size_t{1});
        if (closes.size() == 1) {
            CHECK_EQ(closes[0], p1);
        }
        CHECK_EQ(gw.stats().broken_streams, std::uint64_t{1});
        CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});

        // 清理之后同一 Peer 的 Data 被当作未知 Peer 忽略
        gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 16))));
        CHECK_TRUE(take().empty());
        CHECK_EQ(gw.stats().invalid_peer_events, std::uint64_t{1});
        CHECK_EQ(gw.take_peer_closes().size(), std::size_t{0}); // 不重复
    }

    // 16) 重复 Connected = 重置：旧 Framer 里的半包被丢弃
    {
        const auto p2 = peer(2);
        gw.handle_peer_event(ev_connected(p2));

        const auto bytes = encode(make_request(0x1234, 0x0001, 1, 0x0011, 17));
        const std::size_t half = bytes.size() / 2;
        gw.handle_peer_event(ev_data(p2, std::vector<std::uint8_t>(bytes.begin(),
                                                                   bytes.begin() + static_cast<std::ptrdiff_t>(half))));
        gw.handle_peer_event(ev_connected(p2)); // 重置 Framer
        gw.handle_peer_event(ev_data(p2, std::vector<std::uint8_t>(
                                                bytes.begin() + static_cast<std::ptrdiff_t>(half),
                                                bytes.end())));
        CHECK_TRUE(take().empty()); // 旧半包丢失，不会拼成假报文

        // 旧半包的后半段可能被新 Framer 当成垃圾长度（甚至判坏流）；
        // 再重置一次把残留清掉，避免影响下面这条完整请求。
        gw.handle_peer_event(ev_connected(p2));
        (void)gw.take_peer_closes();

        gw.handle_peer_event(ev_data(p2, encode(make_request(0x1234, 0x0001, 1, 0x0011, 18))));
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_EQ(m.header.request_id.session, 18);
        }
        gw.handle_peer_event(ev_closed(p2));
    }

    // 统计核对：
    //   requests：1,2,3,4,5,6,7,11,12,13,15,18（12 条）
    //   其中 responses = 12（含 3 条 ERROR），errors = 3；session 9 是 no-return；
    //   NOTIFICATION 计入 ignored；SD 只计 messages_sd；session 14 被跳过；session 16 在坏流后忽略
    CHECK_EQ(gw.service_stats().requests, std::uint64_t{12});
    CHECK_EQ(gw.service_stats().responses, std::uint64_t{12});
    CHECK_EQ(gw.service_stats().errors, std::uint64_t{3});
    CHECK_EQ(gw.service_stats().no_return, std::uint64_t{1});
    CHECK_EQ(gw.service_stats().ignored, std::uint64_t{1});
    CHECK_EQ(gw.stats().messages_out, total_out);
    CHECK_EQ(gw.stats().messages_in, std::uint64_t{15});

    check::end("requests");
}

// ===========================================================================
//  CAN → 周期事件（A19–A24）
// ===========================================================================

void test_can_events() {
    if (!check::selected("can_events")) {
        return;
    }
    check::begin("can_events");

    core::SomeIpGateway gw(base_config(true));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);
    const auto p2 = peer(2);
    gw.handle_peer_event(ev_connected(p1));
    gw.handle_peer_event(ev_connected(p2));

    // 没有数据时 tick 不发布
    gw.on_tick(0);
    CHECK_TRUE(gw.take_outbound().empty());
    CHECK_EQ(gw.event_stats().published, std::uint64_t{0});

    // EngineData：字段齐全后的第一个 tick 发布；按 PeerId 升序（p1 然后 p2）
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{2});
        if (out.size() == 2) {
            CHECK_EQ(out[0].peer, p1);
            CHECK_EQ(out[1].peer, p2);
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_id == msg_id(0x1234, 0x8001));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Notification);
            CHECK_EQ(m.header.request_id.client, 0x0000);
            CHECK_EQ(m.header.request_id.session, 0x0000);
            CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 1u);
            CHECK_EQ(static_cast<unsigned>(m.header.protocol_version), sip::kProtocolVersion);
            CHECK_TRUE(m.payload == golden_engine_payload());
        }
    }
    CHECK_EQ(gw.event_stats().published, std::uint64_t{1});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{2});

    // VehicleStatus 先到；tick(1050) 只发布 VehicleStatus
    gw.handle_can_frame(vehicle_frame());
    gw.on_tick(1050);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{2});
        if (out.size() == 2) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_id == msg_id(0x1234, 0x8002));
            CHECK_TRUE(m.payload == golden_vehicle_payload());
        }
    }
    CHECK_EQ(gw.event_stats().published, std::uint64_t{2});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{4});

    // tick(1100)：EngineData 到期（间隔 100），VehicleStatus 未到期（间隔 50 < 200）
    gw.on_tick(1100);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{2});
        if (out.size() == 2) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_id == msg_id(0x1234, 0x8001));
            CHECK_TRUE(m.payload == golden_engine_payload());
        }
    }
    CHECK_EQ(gw.event_stats().published, std::uint64_t{3});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{6});

    // 关闭 p1；tick(1250)：两条规则都到期，只投给 p2
    gw.handle_peer_event(ev_closed(p1));
    gw.on_tick(1250);
    {
        const auto out = gw.take_outbound();
        CHECK_EQ(out.size(), std::size_t{2});
        int engine_count = 0;
        int vehicle_count = 0;
        for (const auto &o : out) {
            CHECK_EQ(o.peer, p2);
            sip::Message m;
            CHECK_TRUE(decode_out(o, m));
            if (m.header.message_id == sip::MessageId{0x1234, 0x8001}) {
                ++engine_count;
                CHECK_TRUE(m.payload == golden_engine_payload());
            } else if (m.header.message_id == sip::MessageId{0x1234, 0x8002}) {
                ++vehicle_count;
                CHECK_TRUE(m.payload == golden_vehicle_payload());
            }
        }
        CHECK_EQ(engine_count, 1);
        CHECK_EQ(vehicle_count, 1);
    }
    CHECK_EQ(gw.event_stats().published, std::uint64_t{5});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{8});

    // 关闭 p2；tick(1400)：EngineData 到期但无订阅者 → published+1、delivered 不变
    gw.handle_peer_event(ev_closed(p2));
    gw.on_tick(1400);
    CHECK_TRUE(gw.take_outbound().empty());
    CHECK_EQ(gw.event_stats().published, std::uint64_t{6});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{8});
    CHECK_EQ(gw.stats().peers_active, std::uint64_t{0});

    // core.Stats 与下层 stats 一致
    CHECK_EQ(gw.stats().events_published, gw.event_stats().published);
    CHECK_EQ(gw.stats().events_delivered, gw.event_stats().delivered);
    CHECK_EQ(gw.stats().can_frames, std::uint64_t{2});
    CHECK_EQ(gw.stats().messages_out, std::uint64_t{8});

    check::end("can_events");
}

// ===========================================================================
//  周期与时钟语义（A20）
// ===========================================================================

void test_tick_periods() {
    if (!check::selected("tick_periods")) {
        return;
    }
    check::begin("tick_periods");

    core::SomeIpGateway gw(config_only_engine(true));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);
    gw.handle_peer_event(ev_connected(p1));
    gw.handle_can_frame(engine_frame());

    std::uint64_t total_out = 0;
    const auto drain_count = [&]() {
        const auto out = gw.take_outbound();
        total_out += out.size();
        return out.size();
    };

    // 首次：字段齐全后的第一个 tick 就发布
    gw.on_tick(1000);
    CHECK_EQ(drain_count(), std::size_t{1});

    // 间隔 < 100ms：不发布
    gw.on_tick(1049);
    CHECK_EQ(drain_count(), std::size_t{0});
    gw.on_tick(1050);
    CHECK_EQ(drain_count(), std::size_t{0});
    gw.on_tick(1099);
    CHECK_EQ(drain_count(), std::size_t{0});

    // 间隔 100ms：发布
    gw.on_tick(1100);
    CHECK_EQ(drain_count(), std::size_t{1});

    // now_ms 回退：按到期处理并重置基准
    gw.on_tick(50);
    CHECK_EQ(drain_count(), std::size_t{1});
    gw.on_tick(149);
    CHECK_EQ(drain_count(), std::size_t{0});
    gw.on_tick(150);
    CHECK_EQ(drain_count(), std::size_t{1});

    // 同一个 now_ms 重复 tick：不重复发布；下一个周期点再发
    gw.on_tick(150);
    CHECK_EQ(drain_count(), std::size_t{0});
    gw.on_tick(250);
    CHECK_EQ(drain_count(), std::size_t{1});

    CHECK_EQ(gw.event_stats().published, std::uint64_t{5});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{5});
    CHECK_EQ(gw.stats().messages_out, total_out);

    check::end("tick_periods");
}

// ===========================================================================
//  eventgroup 隔离（静态订阅只配组 1）
// ===========================================================================

void test_eventgroup_isolation() {
    if (!check::selected("eventgroup_isolation")) {
        return;
    }
    check::begin("eventgroup_isolation");

    core::Config c = base_config(true);
    c.static_subscriptions = {key_of(0x1234, 1, 0x0001)}; // 只订阅组 1
    core::SomeIpGateway gw(std::move(c));
    CHECK_TRUE(gw.init());

    const auto p1 = peer(1);
    gw.handle_peer_event(ev_connected(p1));
    gw.handle_can_frame(engine_frame());
    gw.handle_can_frame(vehicle_frame());
    gw.on_tick(1000);

    const auto out = gw.take_outbound();
    CHECK_EQ(out.size(), std::size_t{1});
    if (out.size() == 1) {
        sip::Message m;
        CHECK_TRUE(decode_out(out[0], m));
        CHECK_TRUE(m.header.message_id == msg_id(0x1234, 0x8001));
    }
    // 两个规则都发布（engine+vehicle），但只有组 1 的订阅者收到
    CHECK_EQ(gw.event_stats().published, std::uint64_t{2});
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{1});
    CHECK_EQ(gw.service_stats().requests, std::uint64_t{0});

    check::end("eventgroup_isolation");
}

// ===========================================================================
//  所有字段都收到过才发布（A19）
// ===========================================================================

void test_partial_fields() {
    if (!check::selected("partial_fields")) {
        return;
    }
    check::begin("partial_fields");

    core::Config c = config_only_engine(true);
    c.events[0].fields = {
        core::SignalField{1000, "EngineSpeed", core::FieldType::F32, core::ValueSource::Physical},
        core::SignalField{1024, "BrakeActive", core::FieldType::U8, core::ValueSource::Raw},
    };
    core::SomeIpGateway gw(std::move(c));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);
    gw.handle_peer_event(ev_connected(p1));

    // 只收到 EngineSpeed：不发布
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);
    CHECK_TRUE(gw.take_outbound().empty());
    CHECK_EQ(gw.event_stats().published, std::uint64_t{0});

    // 收到 BrakeActive 后：tick 发布，payload = f32(1165.0) + u8(1)
    gw.handle_can_frame(vehicle_frame());
    gw.on_tick(1050);
    const auto out = gw.take_outbound();
    CHECK_EQ(out.size(), std::size_t{1});
    if (out.size() == 1) {
        sip::Message m;
        CHECK_TRUE(decode_out(out[0], m));
        const std::vector<std::uint8_t> expected = {0x44, 0x91, 0xA0, 0x00, 0x01};
        CHECK_EQ(m.payload.size(), expected.size());
        CHECK_TRUE(m.payload == expected);
    }
    CHECK_EQ(gw.event_stats().published, std::uint64_t{1});

    check::end("partial_fields");
}

// ===========================================================================
//  整型字段：U32 / I32（仅 Raw）+ 大端写入（A21）
// ===========================================================================

void test_integer_fields() {
    if (!check::selected("integer_fields")) {
        return;
    }
    check::begin("integer_fields");

    core::Config c = config_only_engine(true);
    c.events[0].fields = {
        core::SignalField{1000, "EngineSpeed", core::FieldType::U32, core::ValueSource::Raw},
        core::SignalField{1000, "CoolantTemp", core::FieldType::I32, core::ValueSource::Raw},
    };
    core::SomeIpGateway gw(std::move(c));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);
    gw.handle_peer_event(ev_connected(p1));
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);

    const auto out = gw.take_outbound();
    CHECK_EQ(out.size(), std::size_t{1});
    if (out.size() == 1) {
        sip::Message m;
        CHECK_TRUE(decode_out(out[0], m));
        // EngineSpeed raw = 0x1234 -> u32 00 00 12 34
        // CoolantTemp raw = -20  -> i32 FF FF FF EC
        const std::vector<std::uint8_t> expected = {
            0x00, 0x00, 0x12, 0x34, 0xFF, 0xFF, 0xFF, 0xEC};
        CHECK_EQ(m.payload.size(), expected.size());
        CHECK_TRUE(m.payload == expected);
    }

    check::end("integer_fields");
}

// ===========================================================================
//  LatestMethod：NotReady → Ok，且与最近一次事件 payload 逐字节相同（A25）
// ===========================================================================

void test_latest_methods() {
    if (!check::selected("latest_methods")) {
        return;
    }
    check::begin("latest_methods");

    core::SomeIpGateway gw(base_config(true));
    CHECK_TRUE(gw.init());
    const auto p1 = peer(1);
    gw.handle_peer_event(ev_connected(p1));

    std::uint64_t total_out = 0;
    const auto take = [&]() {
        auto out = gw.take_outbound();
        total_out += out.size();
        return out;
    };

    // 未发布过 → RESPONSE NotReady
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 1))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_type == sip::MessageType::Response);
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::NotReady);
            CHECK_EQ(m.payload.size(), std::size_t{0});
        }
    }

    // 第一次发布 → 最新 = 金标
    gw.handle_can_frame(engine_frame());
    gw.on_tick(1000);
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.message_id == msg_id(0x1234, 0x8001));
            CHECK_TRUE(m.payload == golden_engine_payload());
        }
    }
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 2))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_engine_payload());
        }
    }

    // 新 CAN 帧已到达但还没到发布时刻：latest 仍是旧值
    gw.handle_can_frame(engine_frame2());
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 3))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.payload == golden_engine_payload());
        }
    }

    // 到发布时刻：latest 更新；请求返回新 payload
    gw.on_tick(1100);
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.payload == golden_engine_payload2());
        }
    }
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0001, 1, 0x0011, 4))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_engine_payload2());
        }
    }

    // VehicleStatus 未发布过仍 NotReady；发布后可查
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0002, 1, 0x0011, 5))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::NotReady);
        }
    }
    gw.handle_can_frame(vehicle_frame());
    gw.on_tick(1200); // engine 也到期：engine + vehicle 各 1 条通知
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{2});
        bool saw_vehicle = false;
        for (const auto &o : out) {
            sip::Message m;
            CHECK_TRUE(decode_out(o, m));
            if (m.header.message_id == sip::MessageId{0x1234, 0x8002}) {
                saw_vehicle = true;
                CHECK_TRUE(m.payload == golden_vehicle_payload());
            }
        }
        CHECK_TRUE(saw_vehicle);
    }
    gw.handle_peer_event(ev_data(p1, encode(make_request(0x1234, 0x0002, 1, 0x0011, 6))));
    {
        const auto out = take();
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            sip::Message m;
            CHECK_TRUE(decode_out(out[0], m));
            CHECK_TRUE(m.header.return_code == sip::ReturnCode::Ok);
            CHECK_TRUE(m.payload == golden_vehicle_payload());
        }
    }

    CHECK_EQ(gw.service_stats().requests, std::uint64_t{6});
    CHECK_EQ(gw.service_stats().responses, std::uint64_t{6});
    CHECK_EQ(gw.service_stats().errors, std::uint64_t{0});
    CHECK_EQ(gw.event_stats().published, std::uint64_t{4}); // engine@1000, engine@1100, engine@1200, vehicle@1200
    CHECK_EQ(gw.event_stats().delivered, std::uint64_t{4});
    CHECK_EQ(gw.stats().messages_out, total_out);

    check::end("latest_methods");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_init();
    test_invalid_config();
    test_peer_lifecycle();
    test_requests();
    test_can_events();
    test_tick_periods();
    test_eventgroup_isolation();
    test_partial_fields();
    test_integer_fields();
    test_latest_methods();

    return check::summary();
}