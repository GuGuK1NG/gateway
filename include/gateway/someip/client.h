// SOME/IP 客户端：请求生命周期管理
//
// 职责：
//   1. 分配 Session ID（1 - 0xFFFF，0 保留）
//   2. 构造 REQUEST / REQUEST_NO_RETURN 报文
//   3. 收到响应时按 request_id 匹配到对应的请求
//   4. 检测超时
//
// 本文件不涉及任何 socket 操作，也不读真实时钟——
// 时间由调用方以 now_ms 传入，所以超时逻辑可以瞬间测完。
//
// 典型用法：
//
//   client.build_request(id, ver, payload, now_ms)  -> 编码 -> 发出去
//   收到报文 -> decode -> client.handle_response(msg) -> 匹配上就处理
//   定时调用 client.poll_timeouts(now_ms) -> 拿到超时的 RequestId 列表
//
// M3.2.3 已完成验收（141 checks）：Session 分配与回绕、响应匹配、超时检测。

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  客户端
// ---------------------------------------------------------------------------

// 非线程安全：约定单线程调用。
class ServiceClient {
public:
    struct Options {
        /// 本客户端的身份，会写进每个请求的 Client ID
        std::uint16_t client_id = 1;
        /// 请求的默认超时（毫秒）
        std::uint64_t timeout_ms = 1000;
    };

    /// 默认：client_id = 1，timeout = 1000ms
    ServiceClient();
    explicit ServiceClient(Options options);

    std::uint16_t client_id() const noexcept { return opts_.client_id; }
    std::uint64_t timeout_ms() const noexcept { return opts_.timeout_ms; }

    // ---- 发请求 ----

    // 构造一个 REQUEST，并登记为「等待响应」。
    //
    //   now_ms  当前时间（毫秒），用于算出截止时间 = now_ms + timeout_ms
    //
    // 返回 nullopt 的唯一情况：65535 个 session 全部在途（实际不会发生）。
    //
    // 成功后：stats().requests +1，pending_count() +1
    //
    // ⚠️ 调用方约定（M3.2.6 明确，M3.2.9 再收紧）：
    //   同一个 Service ID 的所有请求必须使用**同一个** Interface Version。
    //   服务端是"一个服务一个版本"，这里却每次调用都能传不同值——
    //   本类不做校验，由调用方保证；等 SD 客户端落地后会在发现服务时固定版本。
    std::optional<Message> build_request(MessageId id, std::uint8_t interface_version,
                                         const std::vector<std::uint8_t>& payload,
                                         std::uint64_t now_ms);

    // 构造一个 REQUEST_NO_RETURN（fire and forget）。
    //
    // 会分配 session（报文需要合法），但**不登记待处理**——
    // 对端不会回话，登记了只会在超时时产生假的告警。
    //
    // 成功后：stats().no_return +1，pending_count() 不变
    std::optional<Message> build_request_no_return(
        MessageId id, std::uint8_t interface_version,
        const std::vector<std::uint8_t>& payload);

    // ---- 收响应 ----

    // 处理一个入站报文。
    //
    // 三道检查（顺序即文档里的顺序）：
    //   ① 类型必须是 RESPONSE(0x80) 或 ERROR(0x81)
    //        否则 -> ++ignored，返回 nullopt
    //   ② request_id.client 必须等于自己的 client_id
    //        不符 -> ++unmatched，返回 nullopt
    //   ③ request_id.session 必须在 pending_ 里
    //        不在 -> ++unmatched，返回 nullopt（多半是请求已超时被清理）
    //
    // 全部通过：从 pending_ 移除，++matched，返回该响应。
    //
    // 同一个响应收到两次：第二次在 ③ 失败，计 unmatched。
    std::optional<Message> handle_response(const Message& response);

    // ---- 超时 ----

    // 找出所有 deadline <= now_ms 的请求，从 pending_ 移除，返回它们的 RequestId。
    //
    // 返回值里的 client 字段是本身的 client_id。
    // 顺序：按 session 升序（map 天然有序）。
    std::vector<RequestId> poll_timeouts(std::uint64_t now_ms);

    // ---- 状态 ----

    std::size_t pending_count() const noexcept { return pending_.size(); }

    struct Stats {
        std::uint64_t requests = 0;   // 发出的 REQUEST（不含 no-return）
        std::uint64_t no_return = 0;  // 发出的 REQUEST_NO_RETURN
        std::uint64_t matched = 0;    // 成功匹配的响应
        std::uint64_t unmatched = 0;  // 是响应，但对不上任何请求
        std::uint64_t ignored = 0;    // 入站报文不是 RESPONSE/ERROR
        std::uint64_t timeouts = 0;   // 超时的请求数
        std::uint64_t session_wraps = 0;  // session 从 0xFFFF 回绕到 1 的次数
    };

    Stats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    struct Pending {
        MessageId message_id{};
        std::uint64_t deadline_ms = 0;
    };

    // 分配一个不在 pending_ 里的 session。
    //
    // 规则：
    //   - 从 next_session_ 开始，最多尝试 0xFFFF 次
    //   - 跳过已在 pending_ 里的（避免覆盖在途请求）
    //   - 用完 0xFFFF 后回绕到 1，并 ++stats_.session_wraps
    //   - 全部候选都被占用才返回 std::nullopt
    std::optional<std::uint16_t> allocate_session();

    Options opts_{};
    std::uint16_t next_session_ = 1;
    std::map<std::uint16_t, Pending> pending_;
    Stats stats_{};
};

}  // namespace gateway::someip