// SOME/IP 服务端实现（M3.2.6a 返工：服务级 Interface Version）
//
// 契约见 include/gateway/someip/service.h 与 docs/M3.2.6_协议层返工讨论.md §2。
//
// 路由判定顺序（不可变）：
//   ① 报文类型分流
//   ② 服务表：无此 Service ID                        -> UnknownService
//   ③ 版本比对：services_[svc] != interface_version  -> WrongInterfaceVersion
//   ④ 方法表：无此 MessageId                         -> UnknownMethod
//   ⑤ 调用 handler
//
// 统计口径（严格按 service.h 的 Stats 注释）：
//   requests         所有收到的 REQUEST，**含路由失败的**，在路由之前就 +1
//   responses        所有发出的 RESPONSE 与 ERROR，**成功的也算**
//   errors           其中 type == ERROR 的（业务返回 NotOk 走 RESPONSE，不计）
//   no_return        所有收到的 REQUEST_NO_RETURN
//   no_return_errors 其中**校验失败**的子集（handler 抛异常不算，那是执行失败）
//   ignored          非 REQUEST / 非 no-return 的其它类型
//
// M3.2.2 原 104 checks；M3.2.6a 返工为服务级版本后 172 checks（+ 6c 收尾的 ID 范围用例）。

#include "gateway/someip/service.h"

namespace gateway::someip {

namespace {

// 内部工具：构造错误响应。
// 契约：message_id / request_id / protocol_version / interface_version
//       全部回显请求的值；message_type = Error；payload 为空。
Message make_error(const Message &request, ReturnCode code) {
    Message resp;
    resp.header.message_id = request.header.message_id;
    resp.header.request_id = request.header.request_id;
    resp.header.protocol_version = request.header.protocol_version;
    resp.header.interface_version = request.header.interface_version;
    resp.header.message_type = MessageType::Error;
    resp.header.return_code = code;
    return resp;
}

// 内部工具：成功响应。
// 契约与 make_error 相同，只是类型是 Response、返回码与 payload 来自 handler。
Message make_response(const Message &request, const MethodResult &result) {
    Message resp;
    resp.header.message_id = request.header.message_id;
    resp.header.request_id = request.header.request_id;
    resp.header.protocol_version = request.header.protocol_version;
    resp.header.interface_version = request.header.interface_version;
    resp.header.message_type = MessageType::Response;
    resp.header.return_code = result.code;
    resp.payload = result.payload;
    return resp;
}

}  // namespace

// ---------------------------------------------------------------------------
//  服务注册
// ---------------------------------------------------------------------------

bool ServiceServer::register_service(std::uint16_t service,
                                     std::uint8_t interface_version) {
    // 保留服务不可注册；已存在的服务无论版本异同都拒绝（版本不可变）。
    if (service> kMaxServiceId||service<kMinServiceId) {
        return false;
    }
    if (services_.find(service) != services_.end()) {
        return false;
    }
    services_.emplace(service, interface_version);
    return true;
}

std::optional<std::uint8_t> ServiceServer::service_version(std::uint16_t service) const noexcept {
    const auto it = services_.find(service);
    if (it == services_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t ServiceServer::service_count() const noexcept {
    return services_.size();
}

// ---------------------------------------------------------------------------
//  方法注册
// ---------------------------------------------------------------------------

bool ServiceServer::register_method(std::uint16_t service, std::uint16_t member,
                                    MethodHandler handler) {
    // 服务必须已注册（顺序在保留服务检查之前也无所谓：0xFFFF 永远注册不进来）
    if (services_.find(service) == services_.end()) {
        return false;
    }
    if (service> kMaxServiceId||service < kMinServiceId) {
        return false;
    }
    if(member < kMinMethodId || member > kMaxMethodId) {
        return false;
    }
    if (!handler) {
        return false;
    }
    const std::uint32_t key = MessageId{service, member}.value();
    if (methods_.find(key) != methods_.end()) {
        return false;
    }
    methods_.emplace(key, std::move(handler));
    return true;
}

bool ServiceServer::unregister_method(std::uint16_t service, std::uint16_t member) {
    const std::uint32_t key = MessageId{service, member}.value();
    return methods_.erase(key) > 0;
}

std::size_t ServiceServer::method_count() const noexcept {
    return methods_.size();
}

// ---------------------------------------------------------------------------
//  处理
// ---------------------------------------------------------------------------

std::optional<Message> ServiceServer::handle(const Message &request) {
    const MessageType type = request.header.message_type;

    // 四步路由的公共部分：找到 handler 就返回它的指针，否则把错误码写进 fail。
    // 这样 REQUEST 和 REQUEST_NO_RETURN 两条路径共用同一套判定，不会分叉。
    const MethodHandler *found = nullptr;
    ReturnCode fail = ReturnCode::Ok;

    const auto route = [&]() {
        const std::uint16_t svc = request.header.message_id.service;

        const auto sit = services_.find(svc);
        if (sit == services_.end()) {
            fail = ReturnCode::UnknownService;
            return;
        }
        if (sit->second != request.header.interface_version) {
            fail = ReturnCode::WrongInterfaceVersion;
            return;
        }
        const std::uint32_t key =
            MessageId{svc, request.header.message_id.member}.value();
        const auto mit = methods_.find(key);
        if (mit == methods_.end()) {
            fail = ReturnCode::UnknownMethod;
            return;
        }
        found = &mit->second;
    };

    // ---- ① REQUEST_NO_RETURN：要执行，但不回包 ----
    if (type == MessageType::RequestNoReturn) {
        ++stats_.no_return;
        route();
        if (found == nullptr) {
            // 校验失败：既不执行也不回包，但要让调用方能看见
            ++stats_.no_return_errors;
            return std::nullopt;
        }
        try {
            (*found)(request.payload);
        } catch (...) {
            // 无法回包，静默吞掉。注意：这是**执行**失败，不是校验失败，
            // 所以不动 no_return_errors。
        }
        return std::nullopt;
    }

    // ---- ② 其它非 REQUEST 类型：忽略 ----
    // 这一支必须在 no-return 之后，否则 REQUEST_NO_RETURN 会被误当成"忽略"。
    if (type != MessageType::Request) {
        ++stats_.ignored;
        return std::nullopt;
    }

    // ---- ③ REQUEST：先记账再路由（失败也要计入 requests） ----
    ++stats_.requests;
    route();
    if (found == nullptr) {
        ++stats_.responses;
        ++stats_.errors;
        return make_error(request, fail);
    }

    // ---- ④ 调用 handler：这是唯一一处调用，且只调用一次 ----
    try {
        const MethodResult result = (*found)(request.payload);
        ++stats_.responses;
        return make_response(request, result);
    } catch (...) {
        // 业务代码可以抛任何东西（包括 int），必须全部兜住，
        // 否则异常会穿进 TCP IO 线程，一个业务 bug 炸掉整个网关。
        ++stats_.responses;
        ++stats_.errors;
        return make_error(request, ReturnCode::NotOk);
    }
}

}  // namespace gateway::someip