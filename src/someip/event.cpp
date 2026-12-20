// SOME/IP 事件发布实现（M3.2.6c 返工）
//
// 契约见 include/gateway/someip/event.h 与 docs/M3.2.6_协议层返工讨论.md §4。
//
// ===========================================================================
//  实现要点（契约见 event.h 与 docs/M3.2.6_协议层返工讨论.md §4）：
//    - NOTIFICATION 的 Client ID / Session ID 恒为 0（SWS_CM_10291）
//    - 订阅键是 {service, instance, eventgroup} 三元组
//    - interface_version 按服务绑定，publish 不再由调用方传
// ===========================================================================

#include "gateway/someip/event.h"

namespace gateway::someip {

bool operator<(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept {
    
if (lhs.service != rhs.service) {
        return lhs.service < rhs.service;
    }
    if (lhs.instance != rhs.instance) {
        return lhs.instance < rhs.instance;
    }
    return lhs.eventgroup < rhs.eventgroup;
}

bool operator==(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept {
    return lhs.service == rhs.service &&
           lhs.instance == rhs.instance &&
           lhs.eventgroup == rhs.eventgroup;
}

bool operator!=(const SubscriptionKey &lhs, const SubscriptionKey &rhs) noexcept {
    return !(lhs == rhs);
}

EventPublisher::EventPublisher(Options options) : opts_(options) {}

bool EventPublisher::bind_service(std::uint16_t service, std::uint8_t interface_version) {
    if(!in_range(service, kMinServiceId, kMaxServiceId)){
        return false;
    }
    if(services_.find(service)!= services_.end()){
        return false;
    }
    if(!in_range(opts_.local_instance, kMinInstanceId, kMaxInstanceId)){
        return false;
    }
    services_[service] = ServiceBinding{interface_version, opts_.local_instance};
    return true;
}

std::optional<std::uint8_t> EventPublisher::service_version(std::uint16_t service) const noexcept {
    auto it = services_.find(service);
    if(it != services_.end()){
        return it->second.version;
    }
    return std::nullopt;
}

std::size_t EventPublisher::service_count() const noexcept {
    return services_.size();
}

bool EventPublisher::bind_event(MessageId event, std::uint16_t eventgroup) {
    auto it = services_.find(event.service);
    if(it == services_.end()){
        return false;
    }
    if(!in_range(event.member, kMinEventId, kMaxEventId)){
        return false;
    }
    if(!in_range(eventgroup, kMinEventgroupId, kMaxEventgroupId)){
        return false;
    }
    auto evgroup = events_.find(event.value());
    if(evgroup != events_.end() && evgroup->second.eventgroup != eventgroup){
        return false;
    }
    events_[event.value()] = EventBinding{it->second.instance, eventgroup};
    return true;
}

bool EventPublisher::unbind_event(MessageId event) {
    if(events_.erase(event.value())){
        return true;
    }
    return false;
}

std::optional<std::pair<std::uint16_t, std::uint16_t>>
EventPublisher::eventgroup_of(MessageId event) const noexcept {
    if(services_.find(event.service) == services_.end()){
        return std::nullopt;
    }
    auto it = events_.find(event.value());
    if(it != events_.end()){
        return std::make_pair(it->second.instance, it->second.eventgroup);
    }
    return std::nullopt;
}

bool EventPublisher::subscribe(base::PeerId peer, const SubscriptionKey &key) {
    if(!base::is_valid_peer_id(peer)||peer == base::kInvalidPeerId){
        return false;
    }
    auto sit = services_.find(key.service);
    if(sit == services_.end()){
        return false;
    }
    // 订阅必须指向该服务绑定的本地实例（0xFFFF 通配 / 0x0000 保留 / 其它值都拒绝）
    if(key.instance != sit->second.instance){
        return false;
    }
    if(!in_range(key.eventgroup, kMinEventgroupId, kMaxEventgroupId)){
        return false;
    }
    // 组必须真实存在：至少有一个事件绑定在 (service, instance, eventgroup) 上
    bool group_exists = false;
    for(const auto& e : events_){
        if(static_cast<std::uint16_t>(e.first >> 16) == key.service &&
           e.second.instance == key.instance &&
           e.second.eventgroup == key.eventgroup){
            group_exists = true;
            break;
        }
    }
    if(!group_exists){
        return false;
    }
    subscribers_[key].insert(peer);
    return true;
}

bool EventPublisher::unsubscribe(base::PeerId peer, const SubscriptionKey &key)
{
    auto it = subscribers_.find(key);
    if (it == subscribers_.end()    )
    {
        return false;
    }
    auto peer_it = it->second.find(peer);
    if (peer_it != it->second.end())
    {
        it->second.erase(peer_it);
        if (it->second.empty())
        {
            subscribers_.erase(it);
        }
        return true;
    }
    return false;
}

std::size_t EventPublisher::unsubscribe_all(base::PeerId peer) {
    std::size_t count = 0;
    for (auto it = subscribers_.begin(); it != subscribers_.end();) {
        auto peer_it = it->second.find(peer);
        if (peer_it != it->second.end()) {
            it->second.erase(peer_it);
            ++count;
            if (it->second.empty()) {
                it = subscribers_.erase(it);
                continue;
            }
        }
        ++it;
    }
    return count;
}

bool EventPublisher::is_subscribed(base::PeerId peer, const SubscriptionKey &key) const noexcept {
    auto it = subscribers_.find(key);
    if(it != subscribers_.end()){
        return it->second.find(peer) != it->second.end();
    }
    return false;
}

std::size_t EventPublisher::subscriber_count(const SubscriptionKey &key) const noexcept
{
    auto it = subscribers_.find(key);
    if (it != subscribers_.end())
    {
        return it->second.size();
    }
    return 0;
}

std::size_t EventPublisher::total_subscriptions() const noexcept {
    std::size_t count = 0;
    for(const auto& pair : subscribers_) {
        count += pair.second.size();
    }
    return count;
}

std::vector<EventPublisher::Delivery>
EventPublisher::publish(MessageId event, const std::vector<std::uint8_t> &payload) const {
    auto it = events_.find(event.value());  
    if(it == events_.end()){
        stats_.dropped++;
        return {};
    }
    std::uint16_t instance = it->second.instance;
    auto subsers = subscribers_.find(SubscriptionKey{event.service, instance, it->second.eventgroup});
    if(subsers == subscribers_.end()){
        stats_.published++;
        return {};
    }
    std::vector<EventPublisher::Delivery> deliveries;
    for(const auto& peer : subsers->second){
        Delivery delivery;
        delivery.peer = peer;
        delivery.message.header.message_id = event;
        delivery.message.header.request_id.client = 0x0000;
        delivery.message.header.request_id.session = 0x0000;
        delivery.message.header.protocol_version = kProtocolVersion;
        delivery.message.header.interface_version = services_.at(event.service).version;
        delivery.message.header.message_type = MessageType::Notification;
        delivery.message.header.return_code = ReturnCode::Ok;
        delivery.message.payload = payload;
        deliveries.push_back(delivery);
        stats_.delivered++;
    }
    stats_.published++;
    return deliveries;
}

}  // namespace gateway::someip