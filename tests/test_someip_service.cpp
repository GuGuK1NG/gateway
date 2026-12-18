// SOME/IP 服务端方法分发测试
//
// 运行：
//   ~/build/debug/tests/test_someip_service
//   ~/build/debug/tests/test_someip_service no_return    # 只跑名字含 no_return 的用例

#include "check.h"
#include "gateway/someip/service.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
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

sip::Message make_msg(std::uint16_t service, std::uint16_t member,
                      std::uint16_t client, std::uint16_t session,
                      sip::MessageType type,
                      std::uint8_t iface_ver = 1,
                      std::vector<std::uint8_t> payload = {}) {
    sip::Message m;
    m.header.message_id = sip::MessageId{service, member};
    m.header.request_id = sip::RequestId{client, session};
    m.header.protocol_version = sip::kProtocolVersion;
    m.header.interface_version = iface_ver;
    m.header.message_type = type;
    m.header.return_code = sip::ReturnCode::Ok;
    m.payload = std::move(payload);
    return m;
}

sip::Message make_request(std::uint16_t service, std::uint16_t member,
                          std::uint16_t client = 7, std::uint16_t session = 9,
                          std::uint8_t iface_ver = 1,
                          std::vector<std::uint8_t> payload = {}) {
    return make_msg(service, member, client, session, sip::MessageType::Request,
                    iface_ver, std::move(payload));
}

/// 返回固定 payload 的 handler
sip::MethodHandler handler_returning(std::vector<std::uint8_t> out) {
    return [out](const std::vector<std::uint8_t>&) {
        sip::MethodResult r;
        r.code = sip::ReturnCode::Ok;
        r.payload = out;
        return r;
    };
}

// ===========================================================================
//  注册 / 注销
// ===========================================================================

void test_register() {
    if (!check::selected("register")) {
        return;
    }
    check::begin("register");

    sip::ServiceServer srv;
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(0));

    const sip::MessageId id{0x1234, 0x0001};

    // 第一次注册成功
    CHECK_TRUE(srv.register_method(id, 1, handler_returning(bytes_of({0xAA}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 重复注册失败，且不覆盖
    CHECK_FALSE(srv.register_method(id, 2, handler_returning(bytes_of({0xBB}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 原 handler 还在：回包应该是 0xAA 不是 0xBB
    const auto resp = srv.handle(make_request(0x1234, 0x0001, 7, 9, 1));
    CHECK_TRUE(resp.has_value());
    if (resp.has_value()) {
        CHECK_EQ(resp->payload.size(), static_cast<std::size_t>(1));
        if (!resp->payload.empty()) {
            CHECK_EQ(static_cast<unsigned>(resp->payload[0]), 0xAAu);
        }
    }

    // 空 handler 拒绝
    CHECK_FALSE(srv.register_method(sip::MessageId{0x1234, 0x0002}, 1, sip::MethodHandler{}));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 同 member、不同 service 是两个方法
    CHECK_TRUE(srv.register_method(sip::MessageId{0x5678, 0x0001}, 1,
                                   handler_returning(bytes_of({0xCC}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(2));

    // 注销
    CHECK_TRUE(srv.unregister_method(id));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 再注销一次失败
    CHECK_FALSE(srv.unregister_method(id));

    // 注销后请求 -> UnknownService
    // 注意：0x1234 下只注册过这一个方法，注销后该 Service ID 一个方法都没有了，
    // 所以是「服务不存在」而不是「方法不存在」。（0x5678 是另一个服务，不算数）
    const auto after = srv.handle(make_request(0x1234, 0x0001));
    CHECK_TRUE(after.has_value());
    if (after.has_value()) {
        CHECK_TRUE(after->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(after->header.return_code == sip::ReturnCode::UnknownService);
    }

    check::end("register");
}

// ===========================================================================
//  路由成功
// ===========================================================================

void test_route_ok() {
    if (!check::selected("route_ok")) {
        return;
    }
    check::begin("route_ok");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_method(sip::MessageId{0x1234, 0x0001}, 3,
                                   handler_returning(bytes_of({0xDE, 0xAD}))));

    const auto req = make_request(0x1234, 0x0001, /*client=*/0x0011,
                                  /*session=*/0x0022, /*iface_ver=*/3);
    const auto resp = srv.handle(req);

    CHECK_TRUE(resp.has_value());
    if (!resp.has_value()) {
        check::end("route_ok");
        return;
    }

    // 类型和返回码
    CHECK_TRUE(resp->header.message_type == sip::MessageType::Response);
    CHECK_TRUE(resp->header.return_code == sip::ReturnCode::Ok);

    // 回显：message_id 和 request_id 必须和请求一致
    CHECK_TRUE(resp->header.message_id == req.header.message_id);
    CHECK_TRUE(resp->header.request_id == req.header.request_id);
    CHECK_EQ(resp->header.message_id.service, 0x1234);
    CHECK_EQ(resp->header.message_id.member, 0x0001);
    CHECK_EQ(resp->header.request_id.client, 0x0011);
    CHECK_EQ(resp->header.request_id.session, 0x0022);

    // 协议版本固定 0x01
    CHECK_EQ(static_cast<unsigned>(resp->header.protocol_version), 0x01u);

    // payload 是 handler 的返回
    CHECK_EQ(resp->payload.size(), static_cast<std::size_t>(2));
    if (resp->payload.size() == 2) {
        CHECK_EQ(static_cast<unsigned>(resp->payload[0]), 0xDEu);
        CHECK_EQ(static_cast<unsigned>(resp->payload[1]), 0xADu);
    }

    // handler 收到的 payload 必须原样
    std::vector<std::uint8_t> seen;
    srv.register_method(sip::MessageId{0x1234, 0x0002}, 1,
                        [&seen](const std::vector<std::uint8_t>& in) {
                            seen = in;
                            return sip::MethodResult{};
                        });
    srv.handle(make_request(0x1234, 0x0002, 7, 9, 1, bytes_of({0x01, 0x02, 0x03})));
    CHECK_EQ(seen.size(), static_cast<std::size_t>(3));
    if (seen.size() == 3) {
        CHECK_EQ(static_cast<unsigned>(seen[0]), 0x01u);
        CHECK_EQ(static_cast<unsigned>(seen[2]), 0x03u);
    }

    // 空 payload 请求也要能处理
    const auto empty_resp = srv.handle(make_request(0x1234, 0x0001, 7, 9, 3, {}));
    CHECK_TRUE(empty_resp.has_value());

    // handler 返回 NotOk -> RESPONSE + NotOk
    srv.register_method(sip::MessageId{0x1234, 0x0003}, 1,
                        [](const std::vector<std::uint8_t>&) {
                            sip::MethodResult r;
                            r.code = sip::ReturnCode::NotOk;
                            return r;
                        });
    const auto notok = srv.handle(make_request(0x1234, 0x0003));
    CHECK_TRUE(notok.has_value());
    if (notok.has_value()) {
        CHECK_TRUE(notok->header.message_type == sip::MessageType::Response);
        CHECK_TRUE(notok->header.return_code == sip::ReturnCode::NotOk);
    }

    check::end("route_ok");
}

// ===========================================================================
//  路由失败：三种错误必须区分开
// ===========================================================================

void test_route_errors() {
    if (!check::selected("route_errors")) {
        return;
    }
    check::begin("route_errors");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_method(sip::MessageId{0x1234, 0x0001}, 2,
                                   handler_returning(bytes_of({0x01}))));

    // ① 服务不存在：0x9999 一个方法都没注册
    {
        const auto req = make_request(0x9999, 0x0001, 0x0033, 0x0044);
        const auto resp = srv.handle(req);
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownService);
            // 错误响应也要回显
            CHECK_TRUE(resp->header.message_id == req.header.message_id);
            CHECK_TRUE(resp->header.request_id == req.header.request_id);
            CHECK_EQ(resp->header.message_id.service, 0x9999);
            CHECK_EQ(resp->header.request_id.session, 0x0044);
        }
    }

    // ② 方法不存在：0x1234 有方法，但 member 0x0009 没有
    {
        const auto req = make_request(0x1234, 0x0009, 0x0055, 0x0066);
        const auto resp = srv.handle(req);
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownMethod);
            CHECK_TRUE(resp->header.request_id == req.header.request_id);
        }
    }

    // ③ 版本不符：注册的是 2，请求发 1
    {
        const auto req = make_request(0x1234, 0x0001, 0x0077, 0x0088, /*iface_ver=*/1);
        const auto resp = srv.handle(req);
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::WrongInterfaceVersion);
            CHECK_TRUE(resp->header.request_id == req.header.request_id);
        }
    }

    // 版本相符就正常
    {
        const auto resp = srv.handle(make_request(0x1234, 0x0001, 7, 9, /*iface_ver=*/2));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Response);
        }
    }

    // 错误响应不应带 payload
    {
        const auto resp = srv.handle(make_request(0x9999, 0x0001));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_EQ(resp->payload.size(), static_cast<std::size_t>(0));
        }
    }

    check::end("route_errors");
}

// ===========================================================================
//  REQUEST_NO_RETURN：要执行，但不回包
// ===========================================================================

void test_no_return() {
    if (!check::selected("no_return")) {
        return;
    }
    check::begin("no_return");

    sip::ServiceServer srv;
    int calls = 0;
    std::vector<std::uint8_t> seen;

    CHECK_TRUE(srv.register_method(
        sip::MessageId{0x1234, 0x0001}, 1,
        [&calls, &seen](const std::vector<std::uint8_t>& in) {
            ++calls;
            seen = in;
            return sip::MethodResult{};
        }));

    const auto req = make_msg(0x1234, 0x0001, 7, 9, sip::MessageType::RequestNoReturn,
                              1, bytes_of({0xAA, 0xBB}));
    const auto resp = srv.handle(req);

    // 不回包
    CHECK_FALSE(resp.has_value());
    // 但 handler 必须被调用
    CHECK_EQ(calls, 1);
    CHECK_EQ(seen.size(), static_cast<std::size_t>(2));

    // 统计
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(0));

    // 方法不存在时也不回包、不崩
    const auto missing = make_msg(0x9999, 0x0001, 7, 9, sip::MessageType::RequestNoReturn);
    CHECK_FALSE(srv.handle(missing).has_value());
    CHECK_EQ(calls, 1);

    // handler 抛异常也不回包、不崩
    srv.register_method(sip::MessageId{0x1234, 0x0002}, 1,
                        [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                            throw std::runtime_error("boom");
                        });
    const auto throwing =
        make_msg(0x1234, 0x0002, 7, 9, sip::MessageType::RequestNoReturn);
    CHECK_FALSE(srv.handle(throwing).has_value());

    check::end("no_return");
}

// ===========================================================================
//  其他报文类型：忽略
// ===========================================================================

void test_ignore() {
    if (!check::selected("ignore")) {
        return;
    }
    check::begin("ignore");

    sip::ServiceServer srv;
    int calls = 0;
    CHECK_TRUE(srv.register_method(sip::MessageId{0x1234, 0x0001}, 1,
                                   [&calls](const std::vector<std::uint8_t>&) {
                                       ++calls;
                                       return sip::MethodResult{};
                                   }));

    const sip::MessageType ignored_types[] = {
        sip::MessageType::Notification, sip::MessageType::Response,
        sip::MessageType::Error,        sip::MessageType::TpRequest,
        sip::MessageType::TpNotification, sip::MessageType::TpResponse,
        sip::MessageType::TpError,
    };

    for (const auto type : ignored_types) {
        const auto msg = make_msg(0x1234, 0x0001, 7, 9, type);
        CHECK_FALSE(srv.handle(msg).has_value());
    }

    // 一个 handler 都没被调用
    CHECK_EQ(calls, 0);

    // 统计里 ignored 计数
    CHECK_EQ(srv.stats().ignored,
             static_cast<std::uint64_t>(sizeof(ignored_types) / sizeof(ignored_types[0])));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));

    check::end("ignore");
}

// ===========================================================================
//  异常隔离：业务代码不能炸掉网络层
// ===========================================================================

void test_exceptions() {
    if (!check::selected("exceptions")) {
        return;
    }
    check::begin("exceptions");

    sip::ServiceServer srv;

    // 抛标准异常
    srv.register_method(sip::MessageId{0x1234, 0x0001}, 1,
                        [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                            throw std::runtime_error("business failed");
                        });

    const auto resp = srv.handle(make_request(0x1234, 0x0001));
    CHECK_TRUE(resp.has_value());
    if (resp.has_value()) {
        CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(resp->header.return_code == sip::ReturnCode::NotOk);
        CHECK_EQ(resp->payload.size(), static_cast<std::size_t>(0));
    }
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(1));

    // 抛非 std::exception 的（int）也要被兜住：catch (...) 的价值
    srv.register_method(sip::MessageId{0x1234, 0x0002}, 1,
                        [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                            throw 42;
                        });
    const auto resp2 = srv.handle(make_request(0x1234, 0x0002));
    CHECK_TRUE(resp2.has_value());
    if (resp2.has_value()) {
        CHECK_TRUE(resp2->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(resp2->header.return_code == sip::ReturnCode::NotOk);
    }

    // 抛异常不影响后续请求
    srv.register_method(sip::MessageId{0x1234, 0x0003}, 1,
                        handler_returning(bytes_of({0x77})));
    const auto ok = srv.handle(make_request(0x1234, 0x0003));
    CHECK_TRUE(ok.has_value());
    if (ok.has_value()) {
        CHECK_TRUE(ok->header.message_type == sip::MessageType::Response);
        CHECK_EQ(ok->payload.size(), static_cast<std::size_t>(1));
    }

    check::end("exceptions");
}

// ===========================================================================
//  统计计数
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::ServiceServer srv;
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(0));

    srv.register_method(sip::MessageId{0x1234, 0x0001}, 1, handler_returning({}));

    // 3 个成功 REQUEST
    for (int i = 0; i < 3; ++i) {
        srv.handle(make_request(0x1234, 0x0001));
    }
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(3));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(3));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(0));

    // 2 个路由错误
    srv.handle(make_request(0x9999, 0x0001));
    srv.handle(make_request(0x1234, 0x0008));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(5));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(5));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(2));

    // 1 个 no-return
    srv.handle(make_msg(0x1234, 0x0001, 7, 9, sip::MessageType::RequestNoReturn));
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(5));

    // 1 个忽略
    srv.handle(make_msg(0x1234, 0x0001, 7, 9, sip::MessageType::Notification));
    CHECK_EQ(srv.stats().ignored, static_cast<std::uint64_t>(1));

    // 重置
    srv.reset_stats();
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(0));

    check::end("stats");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_register();
    test_route_ok();
    test_route_errors();
    test_no_return();
    test_ignore();
    test_exceptions();
    test_stats();

    return check::summary();
}