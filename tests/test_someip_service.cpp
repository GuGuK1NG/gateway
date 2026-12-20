// SOME/IP 服务端测试（M3.2.6a：服务级 Interface Version）
//
// 运行：
//   ~/build/debug/tests/test_someip_service
//   ~/build/debug/tests/test_someip_service route_errors   # 只跑名字含该子串的用例
//
// 对应用户验收：docs/M3.2.6_协议层返工讨论.md §1 的 A1–A8、A29–A31、A43/A44/A48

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
                      sip::MessageType type, std::uint8_t iface_ver = 1,
                      std::vector<std::uint8_t> payload = {},
                      std::uint16_t client = 0x0011, std::uint16_t session = 0x0022) {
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
                          std::uint8_t iface_ver = 1,
                          std::vector<std::uint8_t> payload = {}) {
    return make_msg(service, member, sip::MessageType::Request, iface_ver,
                    std::move(payload));
}

sip::Message make_no_return(std::uint16_t service, std::uint16_t member,
                            std::uint8_t iface_ver = 1) {
    return make_msg(service, member, sip::MessageType::RequestNoReturn, iface_ver);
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

/// 记录调用次数的 handler
sip::MethodHandler handler_counting(int& counter) {
    return [&counter](const std::vector<std::uint8_t>&) {
        ++counter;
        return sip::MethodResult{};
    };
}

// ===========================================================================
//  服务注册（A1、A2）
// ===========================================================================

void test_service_reg() {
    if (!check::selected("service_reg")) {
        return;
    }
    check::begin("service_reg");

    sip::ServiceServer srv;
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(0));
    CHECK_FALSE(srv.service_version(0x1234).has_value());

    // 首次注册
    CHECK_TRUE(srv.register_service(0x1234, 1));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(1));
    CHECK_TRUE(srv.service_version(0x1234).has_value());
    if (srv.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*srv.service_version(0x1234)), 1u);
    }

    // A1: 同版本重复注册 -> false，状态不变
    CHECK_FALSE(srv.register_service(0x1234, 1));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(1));

    // A1: 不同版本重复注册 -> false，**版本保持首次的值**
    CHECK_FALSE(srv.register_service(0x1234, 2));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(1));
    if (srv.service_version(0x1234).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*srv.service_version(0x1234)), 1u);
    }

    // A2: 保留服务 0xFFFF 不可注册
    CHECK_FALSE(srv.register_service(sip::kReservedServiceId, 1));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(1));
    CHECK_FALSE(srv.service_version(sip::kReservedServiceId).has_value());

    // 多个服务
    CHECK_TRUE(srv.register_service(0x5678, 7));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(2));
    if (srv.service_version(0x5678).has_value()) {
        CHECK_EQ(static_cast<unsigned>(*srv.service_version(0x5678)), 7u);
    }
    CHECK_FALSE(srv.service_version(0x9999).has_value());

    check::end("service_reg");
}

// ===========================================================================
//  方法注册（A3、A5）
// ===========================================================================

void test_method_reg() {
    if (!check::selected("method_reg")) {
        return;
    }
    check::begin("method_reg");

    sip::ServiceServer srv;
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(0));

    // A3: 服务未注册时注册方法 -> false
    CHECK_FALSE(srv.register_method(0x1234, 0x0001, handler_returning({})));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(0));

    CHECK_TRUE(srv.register_service(0x1234, 1));

    // 正常注册
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_returning(bytes_of({0xAA}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 重复注册同一方法 -> false，且不覆盖
    CHECK_FALSE(srv.register_method(0x1234, 0x0001, handler_returning(bytes_of({0xBB}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 空 handler -> false
    CHECK_FALSE(srv.register_method(0x1234, 0x0002, sip::MethodHandler{}));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // A2: 保留服务下不能注册方法
    CHECK_FALSE(srv.register_method(sip::kReservedServiceId, 0x0001, handler_returning({})));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));

    // 同一服务可以有多个方法（同一版本，这是合法的）
    CHECK_TRUE(srv.register_method(0x1234, 0x0002, handler_returning(bytes_of({0xBB}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(2));

    // 原 handler 没被覆盖
    const auto resp = srv.handle(make_request(0x1234, 0x0001));
    CHECK_TRUE(resp.has_value());
    if (resp.has_value() && resp->payload.size() == 1) {
        CHECK_EQ(static_cast<unsigned>(resp->payload[0]), 0xAAu);
    }

    // 注销
    CHECK_TRUE(srv.unregister_method(0x1234, 0x0001));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(1));
    CHECK_FALSE(srv.unregister_method(0x1234, 0x0001));

    // A5: 注销最后一个方法后，**服务仍然存在**
    CHECK_TRUE(srv.unregister_method(0x1234, 0x0002));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(0));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(1));
    CHECK_TRUE(srv.service_version(0x1234).has_value());

    // A5: 此时请求该服务 -> UnknownMethod（不是 UnknownService）
    const auto after = srv.handle(make_request(0x1234, 0x0001, 1));
    CHECK_TRUE(after.has_value());
    if (after.has_value()) {
        CHECK_TRUE(after->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(after->header.return_code == sip::ReturnCode::UnknownMethod);
    }

    check::end("method_reg");
}

// ===========================================================================
//  路由成功（A30：响应回显请求的 interface_version）
// ===========================================================================

void test_route_ok() {
    if (!check::selected("route_ok")) {
        return;
    }
    check::begin("route_ok");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_service(0x1234, 3));
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_returning(bytes_of({0xDE, 0xAD}))));
    CHECK_TRUE(srv.register_method(0x1234, 0x0002, handler_returning(bytes_of({0x01}))));

    // 一个服务一个版本：两个方法都能被 v3 打到
    const auto r1 = srv.handle(make_request(0x1234, 0x0001, 3));
    CHECK_TRUE(r1.has_value());
    if (r1.has_value()) {
        CHECK_TRUE(r1->header.message_type == sip::MessageType::Response);
        CHECK_TRUE(r1->header.return_code == sip::ReturnCode::Ok);
        CHECK_EQ(r1->payload.size(), static_cast<std::size_t>(2));
        if (r1->payload.size() == 2) {
            CHECK_EQ(static_cast<unsigned>(r1->payload[0]), 0xDEu);
            CHECK_EQ(static_cast<unsigned>(r1->payload[1]), 0xADu);
        }
    }

    const auto r2 = srv.handle(make_request(0x1234, 0x0002, 3));
    CHECK_TRUE(r2.has_value());
    if (r2.has_value()) {
        CHECK_TRUE(r2->header.message_type == sip::MessageType::Response);
        CHECK_EQ(r2->payload.size(), static_cast<std::size_t>(1));
    }

    // 回显：message_id / request_id / protocol_version / interface_version
    const auto req = make_request(0x1234, 0x0001, 3);
    const auto resp = srv.handle(req);
    CHECK_TRUE(resp.has_value());
    if (resp.has_value()) {
        CHECK_TRUE(resp->header.message_id == req.header.message_id);
        CHECK_TRUE(resp->header.request_id == req.header.request_id);
        CHECK_EQ(resp->header.message_id.service, 0x1234);
        CHECK_EQ(resp->header.message_id.member, 0x0001);
        CHECK_EQ(resp->header.request_id.client, 0x0011);
        CHECK_EQ(resp->header.request_id.session, 0x0022);
        CHECK_EQ(static_cast<unsigned>(resp->header.protocol_version), 0x01u);
        // A30: 回显请求的接口版本（本例等于服务版本 3）
        CHECK_EQ(static_cast<unsigned>(resp->header.interface_version), 3u);
    }

    // handler 收到的 payload 原样
    std::vector<std::uint8_t> seen;
    CHECK_TRUE(srv.register_method(0x1234, 0x0003,
                                   [&seen](const std::vector<std::uint8_t>& in) {
                                       seen = in;
                                       return sip::MethodResult{};
                                   }));
    srv.handle(make_request(0x1234, 0x0003, 3, bytes_of({0x01, 0x02, 0x03})));
    CHECK_EQ(seen.size(), static_cast<std::size_t>(3));

    // 空 payload 合法
    CHECK_TRUE(srv.handle(make_request(0x1234, 0x0003, 3, {})).has_value());

    // handler 返回 NotOk -> RESPONSE + NotOk（不是 ERROR）
    CHECK_TRUE(srv.register_method(0x1234, 0x0004, [](const std::vector<std::uint8_t>&) {
        sip::MethodResult r;
        r.code = sip::ReturnCode::NotOk;
        return r;
    }));
    const auto notok = srv.handle(make_request(0x1234, 0x0004, 3));
    CHECK_TRUE(notok.has_value());
    if (notok.has_value()) {
        CHECK_TRUE(notok->header.message_type == sip::MessageType::Response);
        CHECK_TRUE(notok->header.return_code == sip::ReturnCode::NotOk);
    }

    check::end("route_ok");
}

// ===========================================================================
//  路由失败（A4、A6）
// ===========================================================================

void test_route_errors() {
    if (!check::selected("route_errors")) {
        return;
    }
    check::begin("route_errors");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_service(0x1234, 2));
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_returning(bytes_of({0x01}))));

    // ① 服务不存在
    {
        const auto req = make_request(0x9999, 0x0001, 2);
        const auto resp = srv.handle(req);
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownService);
            CHECK_TRUE(resp->header.message_id == req.header.message_id);
            CHECK_TRUE(resp->header.request_id == req.header.request_id);
            CHECK_EQ(resp->payload.size(), static_cast<std::size_t>(0));
        }
    }

    // ② 版本不符
    {
        const auto req = make_request(0x1234, 0x0001, 1);
        const auto resp = srv.handle(req);
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::WrongInterfaceVersion);
            CHECK_TRUE(resp->header.request_id == req.header.request_id);
            // A30 的真正判别点：服务版本是 2，请求版本是 1——
            // 错误响应必须回显**请求的** 1，而不是回填服务的 2
            CHECK_EQ(static_cast<unsigned>(resp->header.interface_version), 1u);
            CHECK_EQ(static_cast<unsigned>(resp->header.protocol_version), sip::kProtocolVersion);
        }
    }

    // ③ 方法不存在
    {
        const auto resp = srv.handle(make_request(0x1234, 0x0009, 2));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownMethod);
        }
    }

    // A6: 版本不符**且**方法不存在 -> 优先报 WrongInterfaceVersion
    {
        const auto resp = srv.handle(make_request(0x1234, 0x0009, 9));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::WrongInterfaceVersion);
        }
    }

    // 版本相符时正常
    {
        const auto resp = srv.handle(make_request(0x1234, 0x0001, 2));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Response);
        }
    }

    check::end("route_errors");
}

// ===========================================================================
//  保留服务 0xFFFF（A7）
// ===========================================================================

void test_reserved_service() {
    if (!check::selected("reserved")) {
        return;
    }
    check::begin("reserved");

    sip::ServiceServer srv;
    srv.reset_stats();

    // 没有注册任何业务服务，请求 0xFFFF
    const auto req = make_request(sip::kReservedServiceId, 0x0001, 1);
    const auto resp = srv.handle(req);

    CHECK_TRUE(resp.has_value());
    if (resp.has_value()) {
        CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownService);
        // 回显
        CHECK_TRUE(resp->header.message_id == req.header.message_id);
        CHECK_TRUE(resp->header.request_id == req.header.request_id);
        CHECK_EQ(resp->header.message_id.service, sip::kReservedServiceId);
    }

    // A7: requests / responses / errors 各 +1
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(1));

    check::end("reserved");
}

// ===========================================================================
//  REQUEST_NO_RETURN（A8：走同样校验；失败静默丢弃并计数）
// ===========================================================================

void test_no_return() {
    if (!check::selected("no_return")) {
        return;
    }
    check::begin("no_return");

    sip::ServiceServer srv;
    int calls = 0;
    CHECK_TRUE(srv.register_service(0x1234, 1));
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_counting(calls)));

    // ① 校验通过：handler 被调用，不回包
    const auto r1 = srv.handle(make_no_return(0x1234, 0x0001, 1));
    CHECK_FALSE(r1.has_value());
    CHECK_EQ(calls, 1);
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(0));

    // ② 服务不存在：不调用、不回包、计 no_return_errors
    CHECK_FALSE(srv.handle(make_no_return(0x9999, 0x0001, 1)).has_value());
    CHECK_EQ(calls, 1);
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(2));
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(1));

    // ③ 版本不符
    CHECK_FALSE(srv.handle(make_no_return(0x1234, 0x0001, 9)).has_value());
    CHECK_EQ(calls, 1);
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(2));

    // ④ 方法不存在
    CHECK_FALSE(srv.handle(make_no_return(0x1234, 0x0009, 1)).has_value());
    CHECK_EQ(calls, 1);
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(3));

    // ⑤ 保留服务
    CHECK_FALSE(srv.handle(make_no_return(sip::kReservedServiceId, 0x0001, 1)).has_value());
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(4));

    // 全程没有回包
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));

    check::end("no_return");
}

// ===========================================================================
//  其它报文类型：忽略
// ===========================================================================

void test_ignore() {
    if (!check::selected("ignore")) {
        return;
    }
    check::begin("ignore");

    sip::ServiceServer srv;
    int calls = 0;
    CHECK_TRUE(srv.register_service(0x1234, 1));
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_counting(calls)));

    const sip::MessageType ignored_types[] = {
        sip::MessageType::Notification,   sip::MessageType::Response,
        sip::MessageType::Error,          sip::MessageType::TpRequest,
        sip::MessageType::TpNotification, sip::MessageType::TpResponse,
        sip::MessageType::TpError,
    };

    for (const auto type : ignored_types) {
        const auto msg = make_msg(0x1234, 0x0001, type, 1);
        CHECK_FALSE(srv.handle(msg).has_value());
    }

    CHECK_EQ(calls, 0);
    CHECK_EQ(srv.stats().ignored,
             static_cast<std::uint64_t>(sizeof(ignored_types) / sizeof(ignored_types[0])));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));

    check::end("ignore");
}

// ===========================================================================
//  异常隔离
// ===========================================================================

void test_exceptions() {
    if (!check::selected("exceptions")) {
        return;
    }
    check::begin("exceptions");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_service(0x1234, 1));

    // 抛标准异常
    CHECK_TRUE(srv.register_method(0x1234, 0x0001,
                                   [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                                       throw std::runtime_error("business failed");
                                   }));
    const auto r1 = srv.handle(make_request(0x1234, 0x0001, 1));
    CHECK_TRUE(r1.has_value());
    if (r1.has_value()) {
        CHECK_TRUE(r1->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(r1->header.return_code == sip::ReturnCode::NotOk);
        CHECK_EQ(r1->payload.size(), static_cast<std::size_t>(0));
    }
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(1));

    // 抛非 std::exception（int）也要被 catch(...) 兜住
    CHECK_TRUE(srv.register_method(0x1234, 0x0002,
                                   [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                                       throw 42;
                                   }));
    const auto r2 = srv.handle(make_request(0x1234, 0x0002, 1));
    CHECK_TRUE(r2.has_value());
    if (r2.has_value()) {
        CHECK_TRUE(r2->header.message_type == sip::MessageType::Error);
        CHECK_TRUE(r2->header.return_code == sip::ReturnCode::NotOk);
    }

    // 抛异常不影响后续请求
    CHECK_TRUE(srv.register_method(0x1234, 0x0003, handler_returning(bytes_of({0x77}))));
    const auto r3 = srv.handle(make_request(0x1234, 0x0003, 1));
    CHECK_TRUE(r3.has_value());
    if (r3.has_value()) {
        CHECK_TRUE(r3->header.message_type == sip::MessageType::Response);
    }

    // no-return 路径抛异常：不回包、不崩、计入 no_return_errors? 不——计入 errors 还是静默？
    // 本项目决定：no-return 路径的异常静默吞掉（无法回包），但**不算校验失败**，
    // 所以不减不增 no_return_errors。这里只验证不崩、不回包。
    CHECK_TRUE(srv.register_method(0x1234, 0x0004,
                                   [](const std::vector<std::uint8_t>&) -> sip::MethodResult {
                                       throw std::runtime_error("no-return boom");
                                   }));
    CHECK_FALSE(srv.handle(make_no_return(0x1234, 0x0004, 1)).has_value());

    check::end("exceptions");
}

// ===========================================================================
//  统计（A29、A31）
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::ServiceServer srv;
    CHECK_TRUE(srv.register_service(0x1234, 1));
    CHECK_TRUE(srv.register_method(0x1234, 0x0001, handler_returning({})));
    CHECK_TRUE(srv.register_method(0x1234, 0x0002, [](const std::vector<std::uint8_t>&) {
        sip::MethodResult r;
        r.code = sip::ReturnCode::NotOk;
        return r;
    }));

    // 3 次成功
    for (int i = 0; i < 3; ++i) {
        srv.handle(make_request(0x1234, 0x0001, 1));
    }
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(3));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(3));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(0));

    // 业务失败：RESPONSE + NotOk -> 算 responses，**不算 errors**
    srv.handle(make_request(0x1234, 0x0002, 1));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(4));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(0));

    // 路由失败：算 requests + responses + errors
    srv.handle(make_request(0x9999, 0x0001, 1));   // UnknownService
    srv.handle(make_request(0x1234, 0x0009, 1));   // UnknownMethod
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(6));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(6));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(2));

    // no-return
    srv.handle(make_no_return(0x1234, 0x0001, 1));
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(1));
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(6));

    // no-return 校验失败
    srv.handle(make_no_return(0x9999, 0x0001, 1));
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(2));
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(1));

    // 忽略
    srv.handle(make_msg(0x1234, 0x0001, sip::MessageType::Notification, 1));
    CHECK_EQ(srv.stats().ignored, static_cast<std::uint64_t>(1));

    // A31: reset_stats 清空全部字段（含 no_return_errors）
    srv.reset_stats();
    CHECK_EQ(srv.stats().requests, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().responses, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().errors, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().no_return, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().no_return_errors, static_cast<std::uint64_t>(0));
    CHECK_EQ(srv.stats().ignored, static_cast<std::uint64_t>(0));

    check::end("stats");
}

// ===========================================================================
//  保留 ID 与有效范围（A43、A44）
// ===========================================================================

void test_id_ranges() {
    if (!check::selected("id_ranges")) {
        return;
    }
    check::begin("id_ranges");

    sip::ServiceServer srv;

    // A43: Service ID 0x0000 保留、0xFFFF 保留（SD）；只有 0x0001..0xFFFE 可注册
    CHECK_FALSE(srv.register_service(0x0000, 1));
    CHECK_FALSE(srv.register_service(sip::kReservedServiceId, 1));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(0));
    CHECK_TRUE(srv.register_service(0x0001, 1));
    CHECK_TRUE(srv.register_service(0xFFFE, 1));
    CHECK_EQ(srv.service_count(), static_cast<std::size_t>(2));

    // A44: Method ID 只有 0x0001..0x7FFF；0x0000 保留、0x8000+ 是 Event ID 空间
    CHECK_FALSE(srv.register_method(0x0001, 0x0000, handler_returning({})));
    CHECK_FALSE(srv.register_method(0x0001, 0x8000, handler_returning({})));
    CHECK_FALSE(srv.register_method(0x0001, 0xFFFF, handler_returning({})));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(0));
    CHECK_TRUE(srv.register_method(0x0001, 0x0001, handler_returning(bytes_of({0x01}))));
    CHECK_TRUE(srv.register_method(0x0001, 0x7FFF, handler_returning(bytes_of({0x02}))));
    CHECK_EQ(srv.method_count(), static_cast<std::size_t>(2));

    // 0x0000 服务的请求 -> UnknownService（不是 UnknownMethod）
    {
        const auto resp = srv.handle(make_request(0x0000, 0x0001, 1));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Error);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::UnknownService);
        }
    }

    // 边界成员 0x7FFF 可正常调用
    {
        const auto resp = srv.handle(make_request(0x0001, 0x7FFF, 1));
        CHECK_TRUE(resp.has_value());
        if (resp.has_value()) {
            CHECK_TRUE(resp->header.message_type == sip::MessageType::Response);
            CHECK_TRUE(resp->header.return_code == sip::ReturnCode::Ok);
        }
    }

    check::end("id_ranges");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_service_reg();
    test_method_reg();
    test_route_ok();
    test_route_errors();
    test_reserved_service();
    test_no_return();
    test_ignore();
    test_exceptions();
    test_stats();
    test_id_ranges();

    return check::summary();
}