// SOME/IP 网关应用核心实现（M3.2.7b）
//
// 契约见 include/gateway/core/someip_gateway.h 与 docs/M3.2.7_core与TCP整合讨论.md。
//
// ===========================================================================
//  M3.2.7b：已实现并通过 test_gateway_core（299/0）。
//
//  实现要点（契约在头文件；设计讨论在 docs/M3.2.7 §2.2–§2.6）：
//    - 不 include net/、不建 socket、不建线程；单线程调用
//    - 配置校验全部在 init() 里一次做完（A12/A12b），失败不半初始化、不可重试
//    - 服务版本只有一个写入点：init() 内部 configure_service(service, version)
//      同时写 ServiceServer::register_service 与 EventPublisher::bind_service
//    - PeerEvent::Data：喂每 Peer 的 Framer；长度非法（framer.broken()）→
//      先清 Peer 状态，再记录 close 请求（去重）；后续该 Peer 的 Data 忽略
//    - SD 报文（someip::is_sd_message）只 messages_sd++，不进 ServiceServer
//    - CAN：DBC 解码 → 更新规则字段 → 所有字段齐全后才参与周期发布
//    - on_tick(now_ms)：首次满足条件立即发布；之后间隔 >= period_ms 发布；
//      now_ms 回退视为到期并重置基准
//    - LatestMethod：事件未发布过 → RESPONSE + NotReady（空 payload）；
//      发布过 → RESPONSE + Ok + 最近一次发布的 payload（逐字节相同）
//    - 主循环顺序：PeerEvent → CAN → on_tick → 发送（见头文件）
// ===========================================================================

#include "gateway/core/someip_gateway.h"

#include <map>
#include <utility>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <cstring>
namespace gateway::core {

struct SomeIpGateway::Impl {
    explicit Impl(Config c)
        : config(std::move(c)),
          events(someip::EventPublisher::Options{config.local_instance}) {}

    Config config;
    someip::ServiceServer service;
    someip::EventPublisher events;
    std::map<std::uint32_t, std::vector<std::uint8_t>> latest_by_event;
    bool init_attempted = false;
    bool initialized = false;

    std::map<base::PeerId, std::unique_ptr<someip::Framer>> framers;
    std::vector<Outbound> outbound;
    std::vector<base::PeerId> pending_peer_events;
    Stats stats{};
    struct FieldState
    {
        SignalField field;
        bool has_value = false;
        int64_t raw = 0;
        double physical = 0.0;
    };
    struct RuleState
    {
        EventRule rule;
        std::vector<FieldState> fields;
        bool all_present=false;
        bool published_once=false;
        std::uint64_t last_publish_ms = 0;
    };
    std::vector<RuleState> rules;
};

SomeIpGateway::SomeIpGateway(Config config)
    : impl_(std::make_unique<Impl>(std::move(config))) {
        
    }

SomeIpGateway::~SomeIpGateway() = default;

bool SomeIpGateway::init() {
    if (impl_->init_attempted) {
        return false; // 只尝试一次：失败后不可重试，成功后再次调用也返回 false
    }
    impl_->init_attempted = true;

    Config &cfg = impl_->config;
    if (cfg.db == nullptr) {
        return false;
    }
    if (cfg.local_instance < gateway::someip::kMinInstanceId ||
        cfg.local_instance > gateway::someip::kMaxInstanceId) {
        return false;
    }

    std::unordered_set<std::uint16_t> seen;
    seen.reserve(cfg.services.size());
    for (ServiceConfig &srv : cfg.services) {
        if (srv.service < gateway::someip::kMinServiceId ||
            srv.service > gateway::someip::kMaxServiceId) {
            return false;
        }
        if (!seen.insert(srv.service).second) {
            return false;
        }
    }

    std::unordered_set<std::uint32_t> msgid;
    msgid.reserve(cfg.events.size());
    for (EventRule &ev : cfg.events) {
        if (ev.event.service > gateway::someip::kMaxServiceId ||
            ev.event.service < gateway::someip::kMinServiceId) {
            return false;
        }
        if (ev.event.member > gateway::someip::kMaxEventId ||
            ev.event.member < gateway::someip::kMinEventId) {
            return false;
        }
        if (ev.eventgroup > gateway::someip::kMaxEventgroupId ||
            ev.eventgroup < gateway::someip::kMinEventgroupId) {
            return false;
        }
        if (ev.period_ms == 0) {
            return false;
        }
        if (ev.fields.empty()) {
            return false;
        }
        if (!msgid.insert(ev.event.value()).second) {
            return false; // 重复 event
        }
        if (seen.count(ev.event.service) == 0) {
            return false; // 事件指向未配置的 service
        }
        for (SignalField &field : ev.fields) {
            const gateway::can::MessageDef *md = cfg.db->find(field.can_id);
            if (md == nullptr) {
                return false;
            }
            const gateway::can::SignalDef *sig = nullptr;
            for (const auto &s : md->signals) {
                if (s.name == field.signal_name) {
                    sig = &s;
                    break;
                }
            }
            if (sig == nullptr) {
                return false;
            }

            // 字段类型 / 取值来源必须与 DBC 的位宽、符号匹配（A12b）
            if (field.type == FieldType::F32) {
                if (field.source != ValueSource::Physical &&
                    field.source != ValueSource::Raw) {
                    return false;
                }
            } else {
                if (field.source != ValueSource::Raw) {
                    return false; // 整型字段仅允许 Raw
                }
                switch (field.type) {
                case FieldType::U8:
                    if (sig->is_signed || sig->length > 8) {
                        return false;
                    }
                    break;
                case FieldType::U32:
                    if (sig->is_signed || sig->length > 32) {
                        return false;
                    }
                    break;
                case FieldType::I32:
                    if (!sig->is_signed || sig->length > 32) {
                        return false;
                    }
                    break;
                default:
                    return false;
                }
            }
        }
    }

    // latest_methods：method 范围、service 已配置、event 已配置且同 service、method 不重复
    std::unordered_set<std::uint32_t> method_ids;
    for (const LatestMethodConfig &lm : cfg.latest_methods) {
        if (lm.method.member < gateway::someip::kMinMethodId ||
            lm.method.member > gateway::someip::kMaxMethodId) {
            return false;
        }
        if (seen.count(lm.method.service) == 0) {
            return false;
        }
        const EventRule *hit = nullptr;
        for (const EventRule &ev : cfg.events) {
            if (ev.event.value() == lm.event.value()) {
                hit = &ev;
                break;
            }
        }
        if (hit == nullptr || hit->event.service != lm.method.service) {
            return false;
        }
        if (!method_ids.insert(lm.method.value()).second) {
            return false;
        }
    }

    // static_subscriptions：service 已配置、instance==local_instance、eventgroup 存在事件
    for (const someip::SubscriptionKey &key : cfg.static_subscriptions) {
        if (seen.count(key.service) == 0) {
            return false;
        }
        if (key.instance != cfg.local_instance) {
            return false;
        }
        if (key.eventgroup < gateway::someip::kMinEventgroupId ||
            key.eventgroup > gateway::someip::kMaxEventgroupId) {
            return false;
        }
        bool found = false;
        for (const EventRule &ev : cfg.events) {
            if (ev.event.service == key.service && ev.eventgroup == key.eventgroup) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }

    // 全部校验通过后才写状态：service 版本只在这里同时写两张表
    for (const ServiceConfig &srv : cfg.services) {
        if (!impl_->service.register_service(srv.service, srv.interface_version)) {
            return false;
        }
        if (!impl_->events.bind_service(srv.service, srv.interface_version)) {
            return false;
        }
    }
    for (const EventRule &ev : cfg.events) {
        if (!impl_->events.bind_event(ev.event, ev.eventgroup)) {
            return false;
        }
    }
    for (const LatestMethodConfig &lm : cfg.latest_methods) {
        const std::uint32_t ev_key = lm.event.value();
        auto handler = [this, ev_key](const std::vector<std::uint8_t> &) {
            someip::MethodResult r;
            auto it = impl_->latest_by_event.find(ev_key);
            if (it == impl_->latest_by_event.end()) {
                r.code = someip::ReturnCode::NotReady;
                return r;
            }
            r.code = someip::ReturnCode::Ok;
            r.payload = it->second;
            return r;
        };
        if (!impl_->service.register_method(lm.method.service, lm.method.member, handler)) {
            return false;
        }
    }

    for(const auto& ev:impl_->config.events) {
        Impl::RuleState rs;
        rs.rule=ev;
        for(auto& field:ev.fields){
            Impl::FieldState fs;
            fs.field=field;
            rs.fields.push_back(fs);
        }
        impl_->rules.push_back(std::move(rs));
    }

    impl_->initialized = true;
    return true;
}

bool SomeIpGateway::initialized() const noexcept {
    return impl_->initialized;
}

void SomeIpGateway::handle_peer_event(PeerEvent event) {
    if(!impl_->initialized){
        return;
    }
    impl_->stats.peer_events++;
    if(event.peer==base::kInvalidPeerId||!base::is_valid_peer_id(event.peer)    ){
        impl_->stats.invalid_peer_events++;
        return;
    }
    if(event.kind==PeerEvent::Kind::Connected){
        if(impl_->framers.count(event.peer)){
            impl_->events.unsubscribe_all(event.peer);
            impl_->framers.erase(event.peer);
        }
        impl_->framers[event.peer]=std::make_unique<someip::Framer>(impl_->config.framer);
        for(const auto &sub : impl_->config.static_subscriptions){
            impl_->events.subscribe(event.peer,sub);
        }
    }
    else if(event.kind==PeerEvent::Kind::Data){
        auto it=impl_->framers.find(event.peer);
        if(it==impl_->framers.end()){
            impl_->stats.invalid_peer_events++;
            return;
        }
        someip::Framer &framer=*it->second;
        framer.feed(event.data.data(),event.data.size());
        someip::Message msg;
        while(framer.next(msg)){
            impl_->stats.messages_in++;
            if(someip::is_sd_message(msg)){
                impl_->stats.messages_sd++;
                continue;
            }
            auto resp=impl_->service.handle(msg);
            if(resp.has_value()){
                Outbound out;
                out.peer=event.peer;
                out.bytes=someip::encode_message(resp.value());
                impl_->outbound.push_back(std::move(out));
                impl_->stats.messages_out++;
            }
        }
        if(framer.broken()){
            impl_->events.unsubscribe_all(event.peer);
            impl_->framers.erase(event.peer);
            impl_->pending_peer_events.push_back(event.peer);
            impl_->stats.broken_streams++;
        }
    }
    else if(event.kind==PeerEvent::Kind::Closed){
        auto it=impl_->framers.find(event.peer);
        if(it==impl_->framers.end()){
            impl_->stats.invalid_peer_events++;
            return;
        }
        impl_->events.unsubscribe_all(event.peer);
        impl_->framers.erase(it);
    }
}

void SomeIpGateway::handle_can_frame(const can::CanFrame &frame) {
    if(!impl_->initialized){
        return;
    }
    impl_->stats.can_frames++;
    const std::vector<gateway::can::DecodedSignal> messages = impl_->config.db->decode(frame);
    if(messages.empty()){
        return;
    }
    for(auto& rule:impl_->rules){
        for(auto& field:rule.fields){
            if(field.field.can_id==frame.id){
                for(const auto&msg:messages){
                    if(msg.def->name==field.field.signal_name){
                        field.has_value=true;
                        field.raw=msg.raw;
                        field.physical=msg.physical;
                    }
                }
            }
        }
        rule.all_present = std::all_of(rule.fields.begin(), rule.fields.end(),
    [](const Impl::FieldState& f) { return f.has_value; });
    }
}

void SomeIpGateway::on_tick(std::uint64_t now_ms) {
    if(!impl_->initialized){
        return;
    }
    for(auto& rule:impl_->rules){
        if(!rule.all_present){
            continue;
        }
        if(!rule.published_once||now_ms-rule.last_publish_ms>=rule.rule.period_ms||now_ms<rule.last_publish_ms){

            gateway::someip::PayloadWriter w;
            for(const auto& field:rule.fields){
                if(field.field.type==FieldType::F32){
                    float f=0;
                    if(field.field.source==ValueSource::Physical){
                        f=static_cast<float>(field.physical);
                    }
                    else{
                        f=static_cast<float>(field.raw);
                    }
                    w.f32(f);
                }
                else{
                    if(field.field.type==FieldType::U8){
                        std::uint8_t v=static_cast<std::uint8_t>(field.raw);
                        w.u8(v);
                    }
                    else if(field.field.type==FieldType::U32){
                        std::uint32_t v=static_cast<std::uint32_t>(field.raw);
                        w.u32(v);
                    }
                    else if(field.field.type==FieldType::I32){
                        std::int32_t v=static_cast<std::int32_t>(field.raw);
                        w.i32(v);
                    }
                }
            }
            impl_->latest_by_event[rule.rule.event.value()]=w.data();
            const auto deliveries=impl_->events.publish(rule.rule.event,w.data());
            for(const auto& d:deliveries){
                auto bytes = gateway::someip::encode_message(d.message);
                impl_->outbound.push_back({d.peer,std::move(bytes)});
                ++impl_->stats.messages_out;
            }
            rule.last_publish_ms= now_ms;
            rule.published_once=true;
        }
        
    }
}

std::vector<Outbound> SomeIpGateway::take_outbound() {
    std::vector<Outbound> out;
    out.swap(impl_->outbound);
    return out;
}

std::vector<base::PeerId> SomeIpGateway::take_peer_closes() {
    std::vector<base::PeerId> out;
    out.swap(impl_->pending_peer_events);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

SomeIpGateway::Stats SomeIpGateway::stats() const noexcept {
    Stats s = impl_->stats;
    s.peers_active = impl_->framers.size();
    const auto &es = impl_->events.stats();
    s.events_published = es.published;
    s.events_delivered = es.delivered;
    return s;
}

someip::ServiceServer::Stats SomeIpGateway::service_stats() const noexcept {
    return impl_->service.stats();
}

someip::EventPublisher::Stats SomeIpGateway::event_stats() const noexcept {
    return impl_->events.stats();
}

}  // namespace gateway::core