// SOME/IP 服务端：服务注册与方法路由
//
// 核心模型（M3.2.6 返工后）：
//
//   服务表  services_ : Service ID (uint16) -> Interface Version (uint8)
//   方法表  methods_  : Message ID (uint32) -> MethodHandler
//
// 为什么两张表：Interface Version 是**服务级**主版本号，一个 Service ID 只有一个。
// 结构上就不可能表达"同一服务两个版本"这个错误状态。
//
// 路由判定顺序（顺序不可变）：
//
//   ① 报文类型分流
//   ② 服务表：无此 Service ID                        -> UnknownService
//   ③ 版本比对：services_[svc] != interface_version  -> WrongInterfaceVersion
//   ④ 方法表：无此 MessageId                         -> UnknownMethod
//   ⑤ 调用 handler
//
// 版本检查必须在方法检查之前：客户说的版本不对，整个对话就不成立，
// 不该继续看它想调哪个方法。反序会让错误码指向错误的原因。
//
// 注：规范未规定这三个错误码的优先级。本实现与 vsomeip 一致——
//     这是**实现选择**，不是规范强制。
//
// 本文件不涉及 socket / 线程。单线程调用。
//
// M3.2.2 原 104 checks；M3.2.6a 返工为服务级版本后 172 checks。

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace gateway::someip {

// 保留/范围常量统一在 message.h：kReservedServiceId(0xFFFF)、
// kMinServiceId/kMaxServiceId、kMinMethodId/kMaxMethodId。

// ---------------------------------------------------------------------------
//  方法处理结果
// ---------------------------------------------------------------------------

struct MethodResult {
    ReturnCode code = ReturnCode::Ok;
    std::vector<std::uint8_t> payload;
};

// 方法处理函数。
//
// 契约：
//   - 参数是请求的 payload，可能是空的
//   - 返回 MethodResult：code == Ok 表示成功；其他表示**业务**失败
//     -> 正常响应仍是 RESPONSE（不是 ERROR），return_code 填 code
//     -> 例：M3.2.7 的 LatestMethod 在事件尚未发布过时返回 ReturnCode::NotReady，
//        由调用方收到 RESPONSE + NotReady（本项目约定：业务未就绪用 RESPONSE 承载）
//   - 允许抛异常：handle() 会捕获并转成 ERROR + NotOk，
//     异常绝不会穿出 handle()
using MethodHandler = std::function<MethodResult(const std::vector<std::uint8_t>&)>;

// ---------------------------------------------------------------------------
//  服务端
// ---------------------------------------------------------------------------

class ServiceServer {
public:
    ServiceServer() = default;

    // ---- 服务（版本是服务级） ----

    // 登记一个服务的接口版本。
    //
    // 返回 false 的情况（且不修改任何状态）：
    //   - service 不在 kMinServiceId..kMaxServiceId（0x0000 保留；0xFFFF 保留给 SD）
    //   - 该 Service ID 已存在（**无论版本是否相同**）
    //
    // 为什么不允许改版本：改版本意味着接口格式变了，已建立的关系全部失效。
    // 真实场景这是"重启服务"，不是"改个数字"。
    bool register_service(std::uint16_t service, std::uint8_t interface_version);

    // 查询服务版本；未注册返回 nullopt
    std::optional<std::uint8_t> service_version(std::uint16_t service) const noexcept;

    // 已注册服务数
    std::size_t service_count() const noexcept;

    // ---- 方法 ----

    // 在**已注册**的服务下登记一个方法。
    //
    // 返回 false 的情况（且不修改任何状态）：
    //   - service 未 register_service
    //   - service 不在 kMinServiceId..kMaxServiceId
    //   - member 不在 kMinMethodId..kMaxMethodId（0x0001..0x7FFF；
    //     0x0000 保留，0x8000 以上是 Event ID 空间）
    //   - MessageId（service + member）已存在
    //   - handler 为空
    bool register_method(std::uint16_t service, std::uint16_t member,
                         MethodHandler handler);

    // 注销方法；不存在返回 false。**不影响服务是否存在的状态。**
    bool unregister_method(std::uint16_t service, std::uint16_t member);

    // 已注册方法数
    std::size_t method_count() const noexcept;

    // ---- 处理 ----

    // 处理一个入站报文。
    //
    // 返回 std::nullopt：不需要回包
    //   - REQUEST_NO_RETURN（无论校验是否通过）
    //   - NOTIFICATION / RESPONSE / ERROR / TP_*（被忽略）
    //
    // 返回 Message：
    //   REQUEST + 路由成功     -> RESPONSE(0x80)，return_code 来自 handler
    //   REQUEST + 服务不存在   -> ERROR(0x81) + UnknownService
    //   REQUEST + 版本不符     -> ERROR(0x81) + WrongInterfaceVersion
    //   REQUEST + 方法不存在   -> ERROR(0x81) + UnknownMethod
    //   handler 抛异常         -> ERROR(0x81) + NotOk
    //
    // 响应的 message_id / request_id / protocol_version / interface_version
    // **一律回显请求的值**。
    std::optional<Message> handle(const Message& request);

    // ---- 统计 ----

    // 每个字段的"含不含失败"必须严格遵守：
    struct Stats {
        std::uint64_t requests = 0;         // 所有收到的 REQUEST（**含路由失败的**）
        std::uint64_t responses = 0;        // 所有发出的 RESPONSE 与 ERROR
        std::uint64_t errors = 0;           // responses 中 type == ERROR 的
        std::uint64_t no_return = 0;        // 所有收到的 REQUEST_NO_RETURN
        std::uint64_t no_return_errors = 0; // no_return 中**校验失败**的子集
        std::uint64_t ignored = 0;          // 非 REQUEST / 非 no-return 的其它类型
    };

    Stats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    std::map<std::uint16_t, std::uint8_t> services_;
    std::map<std::uint32_t, MethodHandler> methods_;
    Stats stats_{};
};

}  // namespace gateway::someip