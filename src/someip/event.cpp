// SOME/IP 事件订阅与发布的实现
//
// ===========================================================================
//  这是 TODO 桩：所有函数都只返回默认值，测试现在是红的。
//  你的任务是把下面每个 TODO 换成正确实现，让 test_someip_event 变绿。
//
//  需求与设计讨论见：M3.2.4_SOMEIP事件订阅讨论.md
//  契约见：          include/gateway/someip/event.h
// ===========================================================================

#include "gateway/someip/event.h"

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  SubscribeEventgroup 解析
// ---------------------------------------------------------------------------

std::optional<std::uint16_t> parse_subscribe_eventgroup(
    const std::vector<std::uint8_t>& payload) noexcept {
    // TODO:
    //   payload.size() < 2 -> return std::nullopt
    //   否则按大端序读出前 2 字节：
    //     value = (payload[0] << 8) | payload[1]
    //
    // 注意：message.cpp 里的 get_u16 在匿名 namespace 内，这里用不了，
    //       自己写移位即可（只有两行）。
    if(payload.size() < 2){
        return std::nullopt;
    }
    std::uint16_t value = (payload[0]<<8)|payload[1];

    return value;
}

// ---------------------------------------------------------------------------
//  事件归属
// ---------------------------------------------------------------------------

bool EventPublisher::bind_event(MessageId event, std::uint16_t eventgroup) {
    // TODO: event_group_[event.value()] = eventgroup; 然后 return true;
    //       重复绑定以最后一次为准（map 的 operator[] 天然如此）
    event_group_[event.value()] = eventgroup;
    return true;
}

bool EventPublisher::unbind_event(MessageId event) {
    // TODO: return event_group_.erase(event.value()) > 0;
    return  event_group_.erase(event.value())>0;
}

std::optional<std::uint16_t> EventPublisher::eventgroup_of(MessageId event) const noexcept {
    // TODO: 查 event_group_，找到就返回组号，找不到返回 std::nullopt
    auto it = event_group_.find(event.value());
    if(it==event_group_.end()){
        return std::nullopt;
    }
    return it->second;
}

// ---------------------------------------------------------------------------
//  订阅
// ---------------------------------------------------------------------------

bool EventPublisher::subscribe(std::uint64_t connection, std::uint16_t client_id,
                               std::uint16_t eventgroup) {
    // TODO: 幂等——重复订阅也要返回 true，且不能重复插入
    //
    //   auto& subs = groups_[eventgroup];
    //   subs[connection] = client_id;      // map 的 operator[] 天然幂等
    //   return true;
    //
    // 注意：重复订阅时 client_id 会被覆盖成最新值，这是期望行为
    //       （客户端重连后 client_id 可能变了）。
    groups_[eventgroup][connection] = client_id;
    
    return true;
}

bool EventPublisher::unsubscribe(std::uint64_t connection, std::uint16_t eventgroup) {
    // TODO:
    //   找到 groups_ 里的 eventgroup，erase 掉这个 connection，
    //   如果删除成功且该组空了，把空组也删掉（避免 groups_ 里留空壳）
    //   返回是否真的删掉了
    auto it = groups_.find(eventgroup);
    if(it != groups_.end()){
        if(it->second.erase(connection)){
            if(groups_[eventgroup].empty()){
                groups_.erase(eventgroup);   
            }
            return true;
        }
    }
    return false;
}

std::size_t EventPublisher::unsubscribe_all(std::uint64_t connection) {
    // TODO: 遍历所有组，把每个组里的这个 connection 删掉；
    //       统计删了多少条，并把变空的组一并删掉（erase-remove 或用迭代器循环）
    //       返回被清理的条数
    //
    // 注意：遍历 groups_ 的同时删除元素会让迭代器失效，
    //       参考 M3.2.3 里 poll_timeouts 的处理方式（先收集再删）。
    std::size_t count = 0;
    std::vector<std::uint16_t> empty_groups;
    for(auto& group : groups_){
        auto& subs = group.second;
        if(subs.erase(connection)){
            ++count;
            if(subs.empty()){
                empty_groups.push_back(group.first);
            }
        }
    }
    for(auto group_id : empty_groups){
        groups_.erase(group_id);
    }
    return count;
}

bool EventPublisher::is_subscribed(std::uint64_t connection,
                                   std::uint16_t eventgroup) const noexcept {
    // TODO: 两级查找——先找组，再找连接
    auto it = groups_.find(eventgroup);
    if(it != groups_.end()){
        if(it->second.find(connection) != it->second.end()){
            return true;
        }
    }
    return false;
}

std::size_t EventPublisher::subscriber_count(std::uint16_t eventgroup) const noexcept {
    // TODO: 找到组就返回 size()，找不到返回 0
    if(groups_.find(eventgroup) != groups_.end()){
        return groups_.at(eventgroup).size();
    }
    return 0;
}

std::size_t EventPublisher::total_subscriptions() const noexcept {
    // TODO: 把所有组的 size() 加起来
    std::size_t total = 0;
    for(const auto& group : groups_){
        total += group.second.size();
    }
    return total;
}

// ---------------------------------------------------------------------------
//  发布
// ---------------------------------------------------------------------------

std::vector<EventPublisher::Delivery> EventPublisher::publish(
    MessageId event, std::uint8_t interface_version,
    const std::vector<std::uint8_t>& payload) const {
    // TODO:
    //   1. 查 event_group_ 拿到组号；没绑定 -> ++stats_.dropped，返回空 vector
    //   2. 查 groups_ 拿到该组的订阅者；没有订阅者 -> ++stats_.dropped，返回空 vector
    //   3. 对每个订阅者（map 遍历天然按 connection 升序）：
    //        构造 NOTIFICATION：
    //          message_id         = event
    //          request_id.client  = 订阅者的 client_id
    //          request_id.session = 0
    //          protocol_version   = kProtocolVersion
    //          interface_version = interface_version
    //          message_type       = MessageType::Notification
    //          return_code        = ReturnCode::Ok
    //          payload            = payload
    //        塞进结果 vector<Delivery>{connection, std::move(msg)}
    //   4. ++stats_.published; stats_.delivered += 结果数量;
    //   5. 返回结果
    //
    // 注意：stats_ 在头文件里声明为 mutable，所以 const 函数里可以改它。
    //       这是"逻辑 const"——发布不改变订阅关系，只改变计数。
    std::vector<EventPublisher::Delivery> result;
    auto it = event_group_.find(event.value());
    if(it==event_group_.end()){
        ++stats_.dropped;
        return {};
    }
    const auto& subscribers = groups_.find(it->second);
    if(subscribers==groups_.end()){
        ++stats_.dropped;
        return {};
    }
    ++stats_.published;
    for(const auto& kv:subscribers->second){
        Message msg;
        msg.header.message_id = event;
        msg.header.request_id.client = kv.second;
        msg.header.request_id.session = 0;
        msg.header.protocol_version = kProtocolVersion;
        msg.header.interface_version = interface_version;
        msg.header.message_type = MessageType::Notification;
        msg.header.return_code = ReturnCode::Ok;
        msg.payload = payload;
        result.push_back({kv.first, std::move(msg)});
        ++stats_.delivered;
    }

    return result;
}

}  // namespace gateway::someip