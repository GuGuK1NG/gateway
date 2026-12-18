// SOME/IP 客户端的实现
//
// ===========================================================================
//  这是 TODO 桩：所有函数都只返回默认值，测试现在是红的。
//  你的任务是把下面每个 TODO 换成正确实现，让 test_someip_client 变绿。
//
//  需求与设计讨论见：M3.2.3_SOMEIP客户端讨论.md
//  契约见：          include/gateway/someip/client.h
// ===========================================================================

#include "gateway/someip/client.h"

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  构造
// ---------------------------------------------------------------------------

ServiceClient::ServiceClient() : ServiceClient(Options{}) {}

ServiceClient::ServiceClient(Options options) : opts_(options) {
    // TODO: 只做防御性修正，不要在这里做别的事
    //   - client_id 为 0 时改成 1（0 不是合法的 client id）
    //   - timeout_ms 为 0 时改成 1000
    if(opts_.client_id == 0){
        opts_.client_id = 1;
    }
    if(opts_.timeout_ms == 0){
        opts_.timeout_ms = 1000;
    }
}

// ---------------------------------------------------------------------------
//  Session 分配
// ---------------------------------------------------------------------------

std::optional<std::uint16_t> ServiceClient::allocate_session() {
    // TODO:
    //   从 next_session_ 开始，最多尝试 kSessionIdMax（0xFFFF）次：
    //     candidate = next_session_
    //     如果 pending_ 里没有 candidate：
    //         next_session_ = (candidate == kSessionIdMax) ? 1 : candidate + 1
    //         return candidate
    //     否则 candidate = (candidate == kSessionIdMax) ? 1 : candidate + 1，继续
    //
    //   全部被占用 -> return std::nullopt
    //
    // 注意 session 0 永远不分配：next_session_ 的初值是 1，
    // 且回绕目标也是 1，所以范围天然是 1..0xFFFF。
    //
    // 关于 session_wraps：当 next_session_ 从 0xFFFF 加一会回到 1，
    // 那一刻 ++stats_.session_wraps。用 session_wraps 记录"回绕了几次"，
    // 测试会检查这个计数。
    std::uint16_t candidate =next_session_;
    for(std::size_t i = 0; i < kSessionIdMax; ++i) {
        if (pending_.find(candidate) == pending_.end()) {
            next_session_ = (candidate == kSessionIdMax) ? 1 : candidate + 1;
            if (next_session_ == 1 && candidate == kSessionIdMax) {
                ++stats_.session_wraps;
            }
            return candidate;
        }
        candidate = (candidate == kSessionIdMax) ? 1 : candidate + 1;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
//  发请求
// ---------------------------------------------------------------------------

std::optional<Message> ServiceClient::build_request(
    MessageId id, std::uint8_t interface_version,
    const std::vector<std::uint8_t>& payload, std::uint64_t now_ms) {
    // TODO:
    //   1. session = allocate_session(); 失败 -> return std::nullopt
    //   2. 构造 Message：
    //        header.message_id         = id
    //        header.request_id.client  = opts_.client_id
    //        header.request_id.session = *session
    //        header.protocol_version   = kProtocolVersion
    //        header.interface_version  = interface_version
    //        header.message_type       = MessageType::Request
    //        header.return_code        = ReturnCode::Ok
    //        payload                   = payload
    //   3. pending_[*session] = Pending{id, now_ms + opts_.timeout_ms};
    //   4. ++stats_.requests;
    //   5. return 构造好的 Message
    std::optional<std::uint16_t> session = allocate_session();
    if (!session) {
        return std::nullopt;
    }
    std::optional<Message> message = Message{};
    message->header.message_id = id;
    message->header.request_id.client = opts_.client_id;
    message->header.request_id.session = *session;
    message->header.protocol_version = kProtocolVersion;
    message->header.interface_version = interface_version;
    message->header.message_type = MessageType::Request;
    message->header.return_code = ReturnCode::Ok;
    message->payload = payload;
    pending_[*session] = Pending{id, now_ms + opts_.timeout_ms};
    ++stats_.requests;
    return message;
}

std::optional<Message> ServiceClient::build_request_no_return(
    MessageId id, std::uint8_t interface_version,
    const std::vector<std::uint8_t>& payload) {
    // TODO: 和 build_request 几乎一样，两处不同：
    //   - message_type = MessageType::RequestNoReturn
    //   - **不登记 pending_**
    //   - 计数用 ++stats_.no_return（不是 requests）
    std::optional<std::uint16_t> session = allocate_session();
    if (!session) {
        return std::nullopt;
    }
    std::optional<Message> message = Message{};
    message->header.message_id = id;
    message->header.request_id.client = opts_.client_id;
    message->header.request_id.session = *session;
    message->header.protocol_version = kProtocolVersion;
    message->header.interface_version = interface_version;
    message->header.message_type = MessageType::RequestNoReturn;
    message->header.return_code = ReturnCode::Ok;
    message->payload = payload;
    ++stats_.no_return;
    return message;
}

// ---------------------------------------------------------------------------
//  收响应
// ---------------------------------------------------------------------------

std::optional<Message> ServiceClient::handle_response(const Message& response) {
    // TODO: 三道检查
    //
    // ① 类型
    //    const auto type = response.header.message_type;
    //    if (type != MessageType::Response && type != MessageType::Error) {
    //        ++stats_.ignored;
    //        return std::nullopt;
    //    }
    //
    // ② client_id
    //    if (response.header.request_id.client != opts_.client_id) {
    //        ++stats_.unmatched;
    //        return std::nullopt;
    //    }
    //
    // ③ session
    //    const auto session = response.header.request_id.session;
    //    auto it = pending_.find(session);
    //    if (it == pending_.end()) {
    //        ++stats_.unmatched;
    //        return std::nullopt;
    //    }
    //
    // 全部通过：pending_.erase(it); ++stats_.matched; return response;
    const auto type = response.header.message_type;
    if (type != MessageType::Response && type != MessageType::Error) {
        ++stats_.ignored;
        return std::nullopt;
    }
    if(response.header.request_id.client != opts_.client_id) {
        ++stats_.unmatched;
        return std::nullopt;
    }
    const auto session = response.header.request_id.session;
    auto it = pending_.find(session);
    if (it == pending_.end()) {
        ++stats_.unmatched;
        return std::nullopt;
    }
    pending_.erase(it);
    ++stats_.matched;
    return response;
}

// ---------------------------------------------------------------------------
//  超时
// ---------------------------------------------------------------------------

std::vector<RequestId> ServiceClient::poll_timeouts(std::uint64_t now_ms) {
    // TODO:
    //   1. 先收集过期 session（deadline_ms <= now_ms），用 vector<uint16_t>
    //      —— 不要在 for 循环里直接 erase，迭代器会失效
    //   2. 按收集到的顺序，逐个从 pending_ 删除，并 ++stats_.timeouts
    //   3. 返回 vector<RequestId>{{opts_.client_id, session}, ...}
    //
    // 顺序要求：按 session 升序（map 遍历天然有序，所以先收集再删即可）
    std::vector<std::uint16_t> expired_sessions;
    for (const auto& [session, pending] : pending_) {
        if (pending.deadline_ms <= now_ms) {
            expired_sessions.push_back(session);
        }
    }
    std::vector<RequestId> expired_request_ids;
    for (const auto& session : expired_sessions) {
        pending_.erase(session);
        ++stats_.timeouts;
        expired_request_ids.push_back(RequestId{opts_.client_id, session});
    }
    return expired_request_ids;
}

}  // namespace gateway::someip