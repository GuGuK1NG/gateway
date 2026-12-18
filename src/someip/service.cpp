// SOME/IP 服务端方法分发的实现
//
// ===========================================================================
//  这是 TODO 桩：所有函数都只返回默认值，测试现在是红的。
//  你的任务是把下面每个 TODO 换成正确实现，让 test_someip_service 变绿。
//
//  规格和设计讨论见：M3.2.2_SOMEIP服务端讨论.md
//  契约见：          include/gateway/someip/service.h
// ===========================================================================

#include "gateway/someip/service.h"
namespace gateway::someip
{
    [[maybe_unused]] Message make_error(const gateway::someip::Message &req, gateway::someip::ReturnCode code) noexcept
    {
        gateway::someip::Message resp;
        resp.header.message_id = req.header.message_id;
        resp.header.request_id = req.header.request_id;
        resp.header.protocol_version = req.header.protocol_version;
        resp.header.interface_version = req.header.interface_version;
        resp.header.message_type = gateway::someip::MessageType::Error;
        resp.header.return_code = code;
        return resp;
    }
}
namespace gateway::someip
{

    // ---------------------------------------------------------------------------
    //  注册 / 注销
    // ---------------------------------------------------------------------------

    bool ServiceServer::register_method(MessageId id, std::uint8_t interface_version,
                                        MethodHandler handler)
    {
        // TODO:
        //   1. handler 为空 -> 返回 false
        //      （std::function 判空：直接 if (!handler)）
        //   2. methods_ 里已经有 id.value() -> 返回 false，且不覆盖
        //   3. 否则插入 {id.value(), Entry{interface_version, std::move(handler)}}
        //      （记得 #include <utility> 才能用 std::move）
        //   4. 返回 true
        if (!handler)
        {
            return false;
        }
        if (methods_.find(id.value()) != methods_.end())
        {
            return false;
        }
        methods_.emplace(id.value(), Entry{interface_version, std::move(handler)});
        return true;
    }

    bool ServiceServer::unregister_method(MessageId id)
    {
        // TODO: methods_.erase(id.value()) 返回删除的元素个数
        if (methods_.erase(id.value()) > 0)
        {
            return true;
        }
        return false;
    }

    std::size_t ServiceServer::method_count() const noexcept
    {
        // TODO: return methods_.size();
        return methods_.size();
    }

    // ---------------------------------------------------------------------------
    //  处理
    // ---------------------------------------------------------------------------

    std::optional<Message> ServiceServer::handle(const Message &request)
    {
        // TODO: 按这个结构写
        //
        // ① 按报文类型分流
        //    const auto type = request.header.message_type;
        //
        //    if (type == MessageType::RequestNoReturn) {
        //        ++stats_.no_return;
        //        找到 handler 就调用（异常要吞掉），但无论如何返回 std::nullopt
        //        （注意：不需要回包，所以不需要构造响应）
        //    }
        //
        //    if (type != MessageType::Request) {
        //        ++stats_.ignored;
        //        return std::nullopt;      // NOTIFICATION / RESPONSE / ERROR / TP_*
        //    }
        //
        // ② REQUEST 的路径
        //    ++stats_.requests;
        //
        //    const auto key = request.header.message_id.value();
        //    const auto it = methods_.find(key);
        //
        //    路由失败分三种（见头文件里的判定顺序）：
        //      服务不存在     -> ERROR + UnknownService
        //      方法不存在     -> ERROR + UnknownMethod
        //      版本不符       -> ERROR + WrongInterfaceVersion
        //    然后用 request.header 的 message_id / request_id 回显构造响应。
        //
        // ③ 路由成功
        //    try {
        //        auto result = it->second.handler(request.payload);
        //        ++stats_.responses;
        //        构造 RESPONSE(0x80)，return_code = result.code，payload = result.payload
        //    } catch (...) {
        //        ++stats_.responses;
        //        ++stats_.errors;
        //        构造 ERROR(0x81)，return_code = NotOk，payload 空
        //    }
        //
        // ④ 建议写一个内部小工具构造错误响应，避免三处重复：
        //    Message make_error(const Message& req, ReturnCode code);
        const auto type = request.header.message_type;
        if (type == MessageType::RequestNoReturn)
        {
            ++stats_.no_return;
            auto it = methods_.find(request.header.message_id.value());
            if (it != methods_.end())
            {
                try
                {
                    it->second.handler(request.payload);
                }
                catch (...)
                {
                    // Ignore exceptions
                    make_error(request, ReturnCode::NotOk);
                }
            }
            return std::nullopt;
        }
        if (type != MessageType::Request)
        {
            ++stats_.ignored;
            return std::nullopt;
        }
        ++stats_.requests;
        const auto key = request.header.message_id.value();
        const auto it = methods_.find(key);
        Message resp;
        if (it == methods_.end())
        {
            bool service_exists = false;
            for (const auto &kv : methods_)
            {
                if (MessageId::from_value(kv.first).service == request.header.message_id.service)
                {
                    service_exists = true;
                    break;
                }
            }
            ++stats_.responses;
            ++stats_.errors;
            return make_error(request, service_exists ? ReturnCode::UnknownMethod : ReturnCode::UnknownService);
        }
        if (it->second.interface_version != request.header.interface_version)
        {
            ++stats_.responses;
            ++stats_.errors;
            return make_error(request, ReturnCode::WrongInterfaceVersion);
        }
        MethodResult result;
        try
        {
            result = it->second.handler(request.payload);
            ++stats_.responses;
            resp.header.message_id = request.header.message_id;
            resp.header.request_id = request.header.request_id;
            resp.header.protocol_version = request.header.protocol_version;
            resp.header.interface_version = request.header.interface_version;
            resp.header.message_type = MessageType::Response;
            resp.header.return_code = result.code;
            resp.payload = std::move(result.payload);
            return resp;
        }
        catch (...)
        {
            ++stats_.responses;
            ++stats_.errors;
            return make_error(request, ReturnCode::NotOk);
        }
    }
} // namespace gateway::someip