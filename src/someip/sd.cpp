// SOME/IP-SD 解析实现（M3.2.6b）
//
// 契约见 include/gateway/someip/sd.h 与 M3.2.6_协议层返工讨论.md §3。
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
//               其它 type                      -> 三个专用字段恒为 0，前 12 字节照常解析

#include "gateway/someip/sd.h"

namespace gateway::someip {

namespace {

// 大端读取。
// 注意：必须先转成无符号再移位——data[0] 是 uint8_t，会被提升成 int，
// 0x80 << 24 会溢出 int（UB），UBSan 会报。
std::uint32_t read_u32(const std::uint8_t *p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint16_t read_u16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                      static_cast<std::uint16_t>(p[1]));
}

}  // namespace

SdParseResult parse_sd_payload(const std::vector<std::uint8_t> &payload) {
    SdParseResult result;

    // ---- ① payload.size() < 8 -> TooShort ----
    const std::size_t total = payload.size();
    if (total < kSdHeaderSize) {
        result.status = SdStatus::TooShort;
        return result;
    }

    // ---- ② N 必须是 16 的倍数 -> BadEntriesLength ----
    const std::uint32_t entries_len = read_u32(payload.data() + 4);
    if (entries_len % kSdEntrySize != 0) {
        result.status = SdStatus::BadEntriesLength;
        return result;
    }

    // ---- ③ Options Length 字段本身必须存在 -> Truncated ----
    // 全程用 size_t 计算，避免 32 位回绕；先判范围再算偏移。
    const std::size_t entries_len_sz = static_cast<std::size_t>(entries_len);
    if (kSdHeaderSize + entries_len_sz + 4 > total) {
        result.status = SdStatus::Truncated;
        return result;
    }

    const std::size_t options_offset = kSdHeaderSize + entries_len_sz;

    // ---- ④ 总长等式必须成立 -> BadOptionsLength ----
    const std::uint32_t options_len = read_u32(payload.data() + options_offset);
    const std::size_t options_len_sz = static_cast<std::size_t>(options_len);
    if (options_offset + 4 + options_len_sz != total) {
        result.status = SdStatus::BadOptionsLength;
        return result;
    }

    // ---- ⑤ 逐条解析 ----
    // 到这里才填头部：失败时 flags/options_* 必须保持 0。
    result.flags = payload[0];
    result.options_offset = options_offset;
    result.options_length = options_len_sz;

    for (std::size_t off = kSdHeaderSize; off < options_offset; off += kSdEntrySize) {
        const std::uint8_t *p = payload.data() + off;

        SdEntry entry;
        entry.type = p[0];
        entry.index_first_option_run = p[1];
        entry.index_second_option_run = p[2];
        entry.number_of_options_1 = static_cast<std::uint8_t>(p[3] >> 4);
        entry.number_of_options_2 = static_cast<std::uint8_t>(p[3] & 0x0F);
        entry.service = read_u16(p + 4);
        entry.instance = read_u16(p + 6);
        entry.major_version = p[8];
        entry.ttl = (static_cast<std::uint32_t>(p[9]) << 16) |
                    (static_cast<std::uint32_t>(p[10]) << 8) |
                    static_cast<std::uint32_t>(p[11]);

        if (is_service_entry(entry.type)) {
            // 0x00 / 0x01：后 4 字节是 Minor Version
            entry.minor_version = read_u32(p + 12);
        } else if (is_eventgroup_entry(entry.type)) {
            // 0x06 / 0x07：Reserved(12) + Counter(4) + Eventgroup ID(16)
            entry.counter = static_cast<std::uint8_t>(p[13] & 0x0F);
            entry.eventgroup = read_u16(p + 14);
        }
        // 未知类型：minor_version / counter / eventgroup 保持 0

        result.entries.push_back(entry);
    }

    return result;
}

}  // namespace gateway::someip