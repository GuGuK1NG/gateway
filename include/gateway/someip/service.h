// SOME/IP 服务端：方法分发
//
// 职责：收到一个解码后的 Message，按 MessageId 找到注册的 handler，
//       调用它，生成 RESPONSE 或 ERROR。
//
// 本文件不涉及任何 socket / 线程操作——纯逻辑，便于单元测试。
//
// 报文类型的处理约定：
//
//   收到的类型              行为                      返回
//   ---------------------  -----------------------  ----------------
//   REQUEST                调 handler，回包           Message
//   REQUEST_NO_RETURN      调 handler，不回包         nullopt
//   NOTIFICATION           忽略                      nullopt
//   RESPONSE / ERROR       忽略                      nullopt
//   TP_*                   忽略                      nullopt
//
// 响应的 message_id 和 request_id 一律回显请求的值。
//
// 分工：
//   本头文件（接口 + 契约）       已完成
//   src/someip/service.cpp        待实现
//   tests/test_someip_service.cpp 已完成，现在是红的

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace gateway::someip {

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
//   - 返回 MethodResult：code == Ok 表示成功；其他表示业务失败
//   - 允许抛异常：handle() 会捕获并转成 ERROR + NotOk，
//     异常绝不会穿出 handle()
using MethodHandler = std::function<MethodResult(const std::vector<std::uint8_t>&)>;

// ---------------------------------------------------------------------------
//  服务端
// ---------------------------------------------------------------------------

// 非线程安全：约定注册在启动阶段完成，调用在单一线程内进行。
// 若将来需要多线程，正确做法是每个线程一个实例，或在外部加锁——
// 而不是在这里默默加一把锁（那样会让「注册与调用并发」的语义依然模糊）。
class ServiceServer {
public:
    ServiceServer() = default;

    // ---- 注册 ----

    // 注册一个方法。
    //
    //   id                服务 ID + 方法 ID
    //   interface_version 该服务实现的版本号，收到请求时会比对
    //   handler           处理函数
    //
    // 返回 false 的情况（且不覆盖已注册的 handler）：
    //   - id 已经注册过
    //   - handler 为空（std::function 未持有可调用对象）
    bool register_method(MessageId id, std::uint8_t interface_version,
                         MethodHandler handler);

    // 注销；不存在返回 false
    bool unregister_method(MessageId id);

    // 已注册的方法数量
    std::size_t method_count() const noexcept;

    // ---- 处理 ----

    // 处理一个入站报文。
    //
    // 返回 std::nullopt：不需要回包（见文件开头的表格）
    // 返回 Message：
    //   REQUEST + 路由成功     -> RESPONSE(0x80)，return_code 来自 handler
    //   REQUEST + 服务不存在   -> ERROR(0x81)，return_code = UnknownService
    //   REQUEST + 方法不存在   -> ERROR(0x81)，return_code = UnknownMethod
    //   REQUEST + 版本不符     -> ERROR(0x81)，return_code = WrongInterfaceVersion
    //   handler 抛异常         -> ERROR(0x81)，return_code = NotOk
    //
    // 路由判定顺序：先查 MessageId 是否存在（不存在 -> UnknownService），
    // 再比对 interface_version（不符 -> WrongInterfaceVersion）。
    //
    // 两种失败如何区分「服务不存在」和「方法不存在」：
    //   本实现按 Service ID 判断——同一个 Service ID 下注册过任何方法，
    //   就认为服务存在，此时该 MessageId 查不到 -> UnknownMethod；
    //   该 Service ID 一个方法都没注册 -> UnknownService。
    std::optional<Message> handle(const Message& request);

    // ---- 统计 ----

    struct Stats {
        std::uint64_t requests = 0;     // 收到并处理的 REQUEST
        std::uint64_t responses = 0;    // 回出去的 RESPONSE / ERROR 总数
        std::uint64_t errors = 0;       // 其中 type == ERROR 的数量
        std::uint64_t no_return = 0;    // REQUEST_NO_RETURN 数量
        std::uint64_t ignored = 0;      // 被忽略的其他类型数量
    };

    Stats stats() const noexcept { return stats_; }

    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    struct Entry {
        std::uint8_t interface_version = 0;
        MethodHandler handler;
    };

    // key = MessageId::value()，用 map 保证遍历顺序稳定
    std::map<std::uint32_t, Entry> methods_;
    Stats stats_{};
};

}  // namespace gateway::someip