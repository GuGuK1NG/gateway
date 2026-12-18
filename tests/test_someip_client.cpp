// SOME/IP 客户端测试
//
// 运行：
//   ~/build/debug/tests/test_someip_client
//   ~/build/debug/tests/test_someip_client timeout    # 只跑名字含 timeout 的用例

#include "check.h"
#include "gateway/someip/client.h"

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

/// 构造一个从服务端回来的响应
sip::Message make_response(std::uint16_t client, std::uint16_t session,
                           sip::MessageType type = sip::MessageType::Response,
                           sip::ReturnCode code = sip::ReturnCode::Ok,
                           std::uint16_t service = 0x1234, std::uint16_t member = 0x0001) {
    sip::Message m;
    m.header.message_id = sip::MessageId{service, member};
    m.header.request_id = sip::RequestId{client, session};
    m.header.protocol_version = sip::kProtocolVersion;
    m.header.interface_version = 1;
    m.header.message_type = type;
    m.header.return_code = code;
    return m;
}

// ===========================================================================
//  构造与参数
// ===========================================================================

void test_ctor() {
    if (!check::selected("ctor")) {
        return;
    }
    check::begin("ctor");

    // 默认值
    const sip::ServiceClient def;
    CHECK_EQ(def.client_id(), static_cast<std::uint16_t>(1));
    CHECK_EQ(def.timeout_ms(), static_cast<std::uint64_t>(1000));
    CHECK_EQ(def.pending_count(), static_cast<std::size_t>(0));

    // 自定义
    sip::ServiceClient::Options opt;
    opt.client_id = 0x1234;
    opt.timeout_ms = 250;
    const sip::ServiceClient custom(opt);
    CHECK_EQ(custom.client_id(), static_cast<std::uint16_t>(0x1234));
    CHECK_EQ(custom.timeout_ms(), static_cast<std::uint64_t>(250));

    // client_id = 0 不是合法身份 -> 修正为 1
    sip::ServiceClient::Options bad;
    bad.client_id = 0;
    bad.timeout_ms = 0;
    const sip::ServiceClient fixed(bad);
    CHECK_EQ(fixed.client_id(), static_cast<std::uint16_t>(1));
    CHECK_EQ(fixed.timeout_ms(), static_cast<std::uint64_t>(1000));

    check::end("ctor");
}

// ===========================================================================
//  Session 分配
// ===========================================================================

void test_session() {
    if (!check::selected("session")) {
        return;
    }
    check::begin("session");

    sip::ServiceClient cli;
    const sip::MessageId id{0x1234, 0x0001};

    // 从 1 开始，逐个递增
    for (unsigned expected = 1; expected <= 5; ++expected) {
        const auto msg = cli.build_request_no_return(id, 1, {});
        CHECK_TRUE(msg.has_value());
        if (msg.has_value()) {
            CHECK_EQ(msg->header.request_id.client, static_cast<std::uint16_t>(1));
            CHECK_EQ(msg->header.request_id.session, static_cast<std::uint16_t>(expected));
        }
    }

    // 不回包请求不增加 pending
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));

    // ---- 回绕：走完 0xFFFF 个 session 之后回到 1 ----
    sip::ServiceClient wrap_cli;
    constexpr unsigned kMax = 0xFFFF;

    std::uint16_t first = 0;
    std::uint16_t last = 0;
    bool saw_zero = false;

    for (unsigned i = 0; i < kMax; ++i) {
        const auto msg = wrap_cli.build_request_no_return(id, 1, {});
        if (!msg.has_value()) {
            break;
        }
        const auto s = msg->header.request_id.session;
        if (i == 0) {
            first = s;
        }
        last = s;
        if (s == 0) {
            saw_zero = true;
        }
    }

    CHECK_EQ(first, static_cast<std::uint16_t>(1));
    CHECK_EQ(last, static_cast<std::uint16_t>(kMax));
    CHECK_FALSE(saw_zero);  // session 0 永远不分配
    CHECK_EQ(wrap_cli.stats().session_wraps, static_cast<std::uint64_t>(1));

    // 回绕后的下一个是 1
    const auto after_wrap = wrap_cli.build_request_no_return(id, 1, {});
    CHECK_TRUE(after_wrap.has_value());
    if (after_wrap.has_value()) {
        CHECK_EQ(after_wrap->header.request_id.session, static_cast<std::uint16_t>(1));
    }
    CHECK_EQ(wrap_cli.stats().session_wraps, static_cast<std::uint64_t>(1));

    check::end("session");
}

// ===========================================================================
//  回绕时跳过在途请求
// ===========================================================================

void test_session_wrap_skip_pending() {
    if (!check::selected("wrap_skip")) {
        return;
    }
    check::begin("wrap_skip");

    sip::ServiceClient cli;
    const sip::MessageId id{0x1234, 0x0001};
    constexpr unsigned kMax = 0xFFFF;

    // ① 先占住 session 1（会登记 pending）
    const auto held = cli.build_request(id, 1, {}, 0);
    CHECK_TRUE(held.has_value());
    if (held.has_value()) {
        CHECK_EQ(held->header.request_id.session, static_cast<std::uint16_t>(1));
    }
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    // ② 用 no-return 把 session 推到 0xFFFF（这些不登记 pending）
    //    1 已经被占，所以接下来分配 2..0xFFFF，共 65534 个
    //
    //    注意：循环里不要写 CHECK——65534 次会把 checks 撑爆，
    //    汇总数字就失去意义了。循环内只统计，循环外断言一次。
    unsigned built = 0;
    std::uint16_t last_session = 0;
    for (unsigned i = 2; i <= kMax; ++i) {
        const auto msg = cli.build_request_no_return(id, 1, {});
        if (!msg.has_value()) {
            break;
        }
        last_session = msg->header.request_id.session;
        ++built;
    }
    CHECK_EQ(built, static_cast<unsigned>(kMax - 1));
    CHECK_EQ(last_session, static_cast<std::uint16_t>(kMax));

    // ③ 现在再分配：候选 1 还在 pending，必须跳过，拿到 2
    const auto next = cli.build_request_no_return(id, 1, {});
    CHECK_TRUE(next.has_value());
    if (next.has_value()) {
        CHECK_EQ(next->header.request_id.session, static_cast<std::uint16_t>(2));
    }

    // 原请求还在等待
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    check::end("wrap_skip");
}

// ===========================================================================
//  构造请求的字段
// ===========================================================================

void test_build() {
    if (!check::selected("build")) {
        return;
    }
    check::begin("build");

    sip::ServiceClient::Options opt;
    opt.client_id = 0x00AA;
    opt.timeout_ms = 500;
    sip::ServiceClient cli(opt);

    const sip::MessageId id{0x2345, 0x0067};
    const auto msg = cli.build_request(id, 7, bytes_of({0x11, 0x22}), 1000);

    CHECK_TRUE(msg.has_value());
    if (!msg.has_value()) {
        check::end("build");
        return;
    }

    // 头字段
    CHECK_TRUE(msg->header.message_id == id);
    CHECK_EQ(msg->header.message_id.service, 0x2345);
    CHECK_EQ(msg->header.message_id.member, 0x0067);
    CHECK_EQ(msg->header.request_id.client, static_cast<std::uint16_t>(0x00AA));
    CHECK_EQ(msg->header.request_id.session, static_cast<std::uint16_t>(1));
    CHECK_EQ(static_cast<unsigned>(msg->header.protocol_version), 0x01u);
    CHECK_EQ(static_cast<unsigned>(msg->header.interface_version), 7u);
    CHECK_TRUE(msg->header.message_type == sip::MessageType::Request);
    CHECK_TRUE(msg->header.return_code == sip::ReturnCode::Ok);

    // payload 原样
    CHECK_EQ(msg->payload.size(), static_cast<std::size_t>(2));
    if (msg->payload.size() == 2) {
        CHECK_EQ(static_cast<unsigned>(msg->payload[0]), 0x11u);
        CHECK_EQ(static_cast<unsigned>(msg->payload[1]), 0x22u);
    }

    // 登记了 pending
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));
    CHECK_EQ(cli.stats().requests, static_cast<std::uint64_t>(1));

    // 第二个请求换 session
    const auto msg2 = cli.build_request(id, 7, {}, 1000);
    CHECK_TRUE(msg2.has_value());
    if (msg2.has_value()) {
        CHECK_EQ(msg2->header.request_id.session, static_cast<std::uint16_t>(2));
    }
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(2));

    // 空 payload 合法
    const auto msg3 = cli.build_request(id, 7, {}, 1000);
    CHECK_TRUE(msg3.has_value());
    if (msg3.has_value()) {
        CHECK_EQ(msg3->payload.size(), static_cast<std::size_t>(0));
    }

    check::end("build");
}

// ===========================================================================
//  REQUEST_NO_RETURN
// ===========================================================================

void test_build_no_return() {
    if (!check::selected("no_return")) {
        return;
    }
    check::begin("no_return");

    sip::ServiceClient cli;
    const sip::MessageId id{0x1234, 0x0001};

    const auto msg = cli.build_request_no_return(id, 3, bytes_of({0xAB}));
    CHECK_TRUE(msg.has_value());
    if (msg.has_value()) {
        CHECK_TRUE(msg->header.message_type == sip::MessageType::RequestNoReturn);
        CHECK_EQ(static_cast<unsigned>(msg->header.interface_version), 3u);
        CHECK_EQ(msg->payload.size(), static_cast<std::size_t>(1));
        // 仍然分配了 session
        CHECK_EQ(msg->header.request_id.session, static_cast<std::uint16_t>(1));
    }

    // 关键：不登记 pending
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(cli.stats().requests, static_cast<std::uint64_t>(0));

    // 再来几次也不登记
    cli.build_request_no_return(id, 3, {});
    cli.build_request_no_return(id, 3, {});
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().no_return, static_cast<std::uint64_t>(3));

    // 因此也不会产生超时
    CHECK_EQ(cli.poll_timeouts(999999).size(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().timeouts, static_cast<std::uint64_t>(0));

    check::end("no_return");
}

// ===========================================================================
//  响应匹配
// ===========================================================================

void test_match() {
    if (!check::selected("match")) {
        return;
    }
    check::begin("match");

    sip::ServiceClient cli;
    const sip::MessageId id{0x1234, 0x0001};

    const auto req = cli.build_request(id, 1, {}, 0);
    CHECK_TRUE(req.has_value());
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    // 用请求里的 session 伪造一个响应
    const std::uint16_t session = req.has_value() ? req->header.request_id.session : 1;

    // RESPONSE 匹配成功
    const auto resp = make_response(cli.client_id(), session);
    const auto got = cli.handle_response(resp);
    CHECK_TRUE(got.has_value());
    if (got.has_value()) {
        CHECK_TRUE(got->header.message_type == sip::MessageType::Response);
        CHECK_EQ(got->header.request_id.session, session);
    }
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().matched, static_cast<std::uint64_t>(1));

    // ERROR 类型也算匹配（只是业务失败）
    const auto req2 = cli.build_request(id, 1, {}, 0);
    CHECK_TRUE(req2.has_value());
    const std::uint16_t s2 = req2.has_value() ? req2->header.request_id.session : 2;
    const auto err = make_response(cli.client_id(), s2, sip::MessageType::Error,
                                   sip::ReturnCode::Timeout);
    const auto got2 = cli.handle_response(err);
    CHECK_TRUE(got2.has_value());
    if (got2.has_value()) {
        CHECK_TRUE(got2->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(got2->header.return_code == sip::ReturnCode::Timeout);
    }
    CHECK_EQ(cli.stats().matched, static_cast<std::uint64_t>(2));

    // 同一个响应再收一次 -> 对不上（已经删了）
    const auto again = cli.handle_response(resp);
    CHECK_FALSE(again.has_value());
    CHECK_EQ(cli.stats().unmatched, static_cast<std::uint64_t>(1));

    // 多个请求，响应乱序回来也能各自匹配
    const auto a = cli.build_request(id, 1, bytes_of({0x0A}), 0);
    const auto b = cli.build_request(id, 1, bytes_of({0x0B}), 0);
    CHECK_TRUE(a.has_value() && b.has_value());
    if (a.has_value() && b.has_value()) {
        const std::uint16_t sa = a->header.request_id.session;
        const std::uint16_t sb = b->header.request_id.session;
        CHECK_TRUE(sa != sb);

        // 先回 b 的
        const auto rb = make_response(cli.client_id(), sb);
        CHECK_TRUE(cli.handle_response(rb).has_value());
        CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

        // 再回 a 的
        const auto ra = make_response(cli.client_id(), sa);
        CHECK_TRUE(cli.handle_response(ra).has_value());
        CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));
    }

    check::end("match");
}

// ===========================================================================
//  匹配失败：unknown session / wrong client
// ===========================================================================

void test_unmatched() {
    if (!check::selected("unmatched")) {
        return;
    }
    check::begin("unmatched");

    sip::ServiceClient::Options opt;
    opt.client_id = 0x0102;
    sip::ServiceClient cli(opt);
    const sip::MessageId id{0x1234, 0x0001};

    cli.build_request(id, 1, {}, 0);

    // ① 未知 session
    const auto unknown_session = make_response(cli.client_id(), 0x7777);
    CHECK_FALSE(cli.handle_response(unknown_session).has_value());
    CHECK_EQ(cli.stats().unmatched, static_cast<std::uint64_t>(1));

    // ② client_id 不对（别人的响应）
    const auto wrong_client = make_response(0x9999, 1);
    CHECK_FALSE(cli.handle_response(wrong_client).has_value());
    CHECK_EQ(cli.stats().unmatched, static_cast<std::uint64_t>(2));

    // pending 还是 1（没被误删）
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    // ③ 正确的能匹配
    const auto right = make_response(cli.client_id(), 1);
    CHECK_TRUE(cli.handle_response(right).has_value());
    CHECK_EQ(cli.stats().matched, static_cast<std::uint64_t>(1));
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));

    check::end("unmatched");
}

// ===========================================================================
//  不是响应的报文：忽略
// ===========================================================================

void test_ignored() {
    if (!check::selected("ignored")) {
        return;
    }
    check::begin("ignored");

    sip::ServiceClient cli;
    const sip::MessageId id{0x1234, 0x0001};
    cli.build_request(id, 1, {}, 0);

    const sip::MessageType ignored_types[] = {
        sip::MessageType::Request,
        sip::MessageType::RequestNoReturn,
        sip::MessageType::Notification,
        sip::MessageType::TpRequest,
        sip::MessageType::TpResponse,
    };

    for (const auto type : ignored_types) {
        const auto msg = make_response(cli.client_id(), 1, type);
        CHECK_FALSE(cli.handle_response(msg).has_value());
    }

    CHECK_EQ(cli.stats().ignored,
             static_cast<std::uint64_t>(sizeof(ignored_types) / sizeof(ignored_types[0])));
    // 被忽略的不算 unmatched
    CHECK_EQ(cli.stats().unmatched, static_cast<std::uint64_t>(0));
    // pending 没被动
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    check::end("ignored");
}

// ===========================================================================
//  超时
// ===========================================================================

void test_timeout() {
    if (!check::selected("timeout")) {
        return;
    }
    check::begin("timeout");

    sip::ServiceClient::Options opt;
    opt.client_id = 0x0042;
    opt.timeout_ms = 1000;
    sip::ServiceClient cli(opt);
    const sip::MessageId id{0x1234, 0x0001};

    // 在 now = 0 发出，截止 = 1000
    const auto req = cli.build_request(id, 1, {}, 0);
    CHECK_TRUE(req.has_value());
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));

    // 还没到
    CHECK_EQ(cli.poll_timeouts(999).size(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(1));
    CHECK_EQ(cli.stats().timeouts, static_cast<std::uint64_t>(0));

    // 正好到点：deadline <= now，算超时
    const auto expired = cli.poll_timeouts(1000);
    CHECK_EQ(expired.size(), static_cast<std::size_t>(1));
    if (expired.size() == 1) {
        CHECK_EQ(expired[0].client, static_cast<std::uint16_t>(0x0042));
        CHECK_EQ(expired[0].session, static_cast<std::uint16_t>(1));
    }
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().timeouts, static_cast<std::uint64_t>(1));

    // 再跑一次不会重复报告
    CHECK_EQ(cli.poll_timeouts(2000).size(), static_cast<std::size_t>(0));
    CHECK_EQ(cli.stats().timeouts, static_cast<std::uint64_t>(1));

    // ---- 多个请求，只有到期的被返回 ----
    sip::ServiceClient multi;
    multi.build_request(id, 1, {}, 0);      // session 1, deadline 1000
    multi.build_request(id, 1, {}, 500);    // session 2, deadline 1500
    multi.build_request(id, 1, {}, 900);    // session 3, deadline 1900
    CHECK_EQ(multi.pending_count(), static_cast<std::size_t>(3));

    const auto t1 = multi.poll_timeouts(1000);
    CHECK_EQ(t1.size(), static_cast<std::size_t>(1));
    if (t1.size() == 1) {
        CHECK_EQ(t1[0].session, static_cast<std::uint16_t>(1));
    }
    CHECK_EQ(multi.pending_count(), static_cast<std::size_t>(2));

    // 全部到期：按 session 升序返回
    const auto t2 = multi.poll_timeouts(5000);
    CHECK_EQ(t2.size(), static_cast<std::size_t>(2));
    if (t2.size() == 2) {
        CHECK_EQ(t2[0].session, static_cast<std::uint16_t>(2));
        CHECK_EQ(t2[1].session, static_cast<std::uint16_t>(3));
    }
    CHECK_EQ(multi.pending_count(), static_cast<std::size_t>(0));
    CHECK_EQ(multi.stats().timeouts, static_cast<std::uint64_t>(3));

    // 超时后同一 session 若再收到响应 -> unmatched
    const auto late = make_response(multi.client_id(), 1);
    CHECK_FALSE(multi.handle_response(late).has_value());
    CHECK_EQ(multi.stats().unmatched, static_cast<std::uint64_t>(1));

    check::end("timeout");
}

// ===========================================================================
//  统计
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::ServiceClient cli;
    CHECK_EQ(cli.stats().requests, static_cast<std::uint64_t>(0));

    cli.build_request(sip::MessageId{1, 1}, 1, {}, 0);           // session 1
    cli.build_request(sip::MessageId{1, 2}, 1, {}, 0);           // session 2
    cli.build_request_no_return(sip::MessageId{1, 3}, 1, {});    // session 3，不登记

    CHECK_EQ(cli.stats().requests, static_cast<std::uint64_t>(2));
    CHECK_EQ(cli.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(cli.pending_count(), static_cast<std::size_t>(2));

    // 标掉一个、超时一个
    const auto r1 = make_response(cli.client_id(), 1);
    CHECK_TRUE(cli.handle_response(r1).has_value());
    CHECK_EQ(cli.poll_timeouts(5000).size(), static_cast<std::size_t>(1));

    const auto s = cli.stats();
    CHECK_EQ(s.matched, static_cast<std::uint64_t>(1));
    CHECK_EQ(s.timeouts, static_cast<std::uint64_t>(1));
    CHECK_EQ(s.unmatched, static_cast<std::uint64_t>(0));
    CHECK_EQ(s.ignored, static_cast<std::uint64_t>(0));

    // 重置
    cli.reset_stats();
    CHECK_EQ(cli.stats().matched, static_cast<std::uint64_t>(0));
    CHECK_EQ(cli.stats().requests, static_cast<std::uint64_t>(0));

    check::end("stats");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_ctor();
    test_session();
    test_session_wrap_skip_pending();
    test_build();
    test_build_no_return();
    test_match();
    test_unmatched();
    test_ignored();
    test_timeout();
    test_stats();

    return check::summary();
}