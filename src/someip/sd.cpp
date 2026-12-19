// SOME/IP-SD 解析实现（M3.2.6b）
//
// 契约见 include/gateway/someip/sd.h 与 M3.2.6_协议层返工讨论.md §3。
//
// ===========================================================================
//  待实现。
//
//  这个模块只有字节布局正确性，没有业务逻辑——所以先把布局吃透再写：
//
//    payload: [0]Flags [1..3]Reserved [4..7]EntriesLen(大端)
//             [8..]Entries [8+N..11+N]OptionsLen(大端) [12+N..]Options
//
//    entry:   [0]Type [1]Idx1 [2]Idx2 [3](Opt1 高4 | Opt2 低4)
//             [4..5]Service [6..7]Instance [8]Major [9..11]TTL
//             [12..15] 两种类型含义不同！
//               Service Entry (0x00/0x01)     -> Minor Version (uint32)
//               Eventgroup Entry (0x06/0x07)  -> Reserved(12) + Counter(4) + Eventgroup ID(16)
//               Counter 取 entry[13] & 0x0F
// ===========================================================================

#include "gateway/someip/sd.h"

namespace gateway::someip {
    namespace
    {
        [[maybe_unused]] std::uint32_t get_u32(const std::uint8_t *data){
            return static_cast<std::uint32_t>(data[0])<<24 | static_cast<std::uint32_t>(data[1])<<16 | static_cast<std::uint32_t>(data[2])<<8 | data[3];
        }
        [[maybe_unused]] std::uint16_t get_u16(const std::uint8_t *data){
            return static_cast<std::uint16_t>(data[0])<<8 | static_cast<std::uint16_t>(data[1]);
        }
    } // namespace
    

SdParseResult parse_sd_payload(const std::vector<std::uint8_t> &payload) {
    SdParseResult result;
    if(payload.size()<8){
        result.status = SdStatus::TooShort;
        return result;
    }
    std::uint32_t entries_len=get_u32(payload.data()+4);  //Entries Array

    if(entries_len%16!=0){
        result.status = SdStatus::BadEntriesLength;
        return result;
    }
    if(8+4+entries_len>payload.size()){
        result.status = SdStatus::Truncated;
        return result;
    }
    std::uint32_t M = get_u32(payload.data()+8+entries_len);  //Options Array 
    if(12+entries_len+M!=payload.size()){
        result.status = SdStatus::BadOptionsLength;
        return result;
    }
    result.flags = payload[0];
    result.options_length = get_u32(payload.data()+8+entries_len);
    result.options_offset = 12+entries_len;
    

    for(std::size_t off = kSdHeaderSize;off < kSdHeaderSize + entries_len; off += kSdEntrySize){
        SdEntry entry;
        entry.type = payload[off];
        entry.index_first_option_run = payload[off+1];
        entry.index_second_option_run = payload[off+2];
        entry.number_of_options_1 = payload[off+3]>>4;
        entry.number_of_options_2 = payload[off+3]&0x0F;
        entry.service = get_u16(payload.data()+off+4);
        entry.instance = get_u16(payload.data()+off+6);
        entry.major_version = payload[off+8];
        entry.ttl = (payload[off+9]<<16) | (payload[off+10]<<8) | (payload[off+11]);
        if(entry.type==kSdEntryFindService || entry.type==kSdEntryOfferService){
            entry.minor_version = get_u32(payload.data()+off+12);
            entry.counter=0;
            entry.eventgroup=0;
        }else if(entry.type==kSdEntrySubscribeEventgroup || entry.type==kSdEntrySubscribeEventgroupAck){
            entry.minor_version=0;
            entry.counter=payload[off+13]&0x0F;
            entry.eventgroup=get_u16(payload.data()+off+14);
        }else{
            //未知类型，三个字段恒为 0，type 原样保留
            entry.minor_version=0;
            entry.counter=0;
            entry.eventgroup=0;
        }
        result.entries.push_back(entry);
    }
    return result;
}

}  // namespace gateway::someip