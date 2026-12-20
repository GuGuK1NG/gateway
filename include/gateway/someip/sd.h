// SOME/IP-SD（服务发现）报文解析
//
// 这是**控制面**：SD 负责"谁提供服务、谁订阅谁"，和业务方法（数据面）是两个层次。
// 本模块只做纯字节解析，不碰 socket、不碰线程、不碰业务状态。
//
// 依赖规则（见 ARCHITECTURE.md §1）：
//   本文件属于 someip 层，**不得 include net/ 或 can/**。
//   也**不得 include event.h / service.h** —— SD 是字节层，
//   把 entry 映射成订阅动作是 core 的事（M3.2.9）。
//
// ===========================================================================
//  报文身份（AUTOSAR PRS_SOMEIPSD_00220 / 00251）
// ===========================================================================
//
//   Message ID      : 0xFFFF:0x8100   （0xFFFF 是保留服务，0x8100 是 SD）
//   Message Type    : 0x02 NOTIFICATION
//   Protocol/Interface Version : 0x01 / 0x01
//   Return Code     : 0x00
//   Client ID       : 0x0000
//   传输            : **UDP，端口 30490**
//
// ===========================================================================
//  payload 布局（注意：前 4 字节不是长度字段）
// ===========================================================================
//
//   payload 偏移   大小  字段
//      0           1    Flags            （bit7 = Reboot Flag）
//      1           3    Reserved         （发送方置 0，接收方不校验）
//      4           4    Length of Entries Array（字节数，**大端**）
//      8           N    Entries Array    （N 必须是 16 的倍数）
//    8+N           4    Length of Options Array（字节数，大端）
//   12+N           M    Options Array    （本模块不解析内容，只给区间）
//
//   总校验：8 + N + 4 + M == payload.size()
//
// ===========================================================================
//  两种 Entry：都是 16 字节，前 12 字节相同，**后 4 字节完全不同**
// ===========================================================================
//
//   entry 偏移 | Service Entry (0x00/0x01)      | Eventgroup Entry (0x06/0x07)
//   -----------+-------------------------------+-------------------------------
//      0       | Type                          | Type
//      1       | Index First Option Run        | 同
//      2       | Index Second Option Run       | 同
//      3       | Number of Options 1 (高4)     | 同
//             | Number of Options 2 (低4)     | 同
//      4..5    | Service ID                    | 同
//      6..7    | Instance ID                   | 同
//      8       | Major Version                 | 同
//      9..11   | TTL (24 bit)                  | 同
//     12..15   | **Minor Version (uint32)**    | **Reserved[12] + Counter[4]
//             |                               |   (12..13) / Eventgroup ID (14..15)**
//
// 这是最容易搞错的地方：把两种 entry 混成一个结构、只按 Eventgroup 解释
// 12..15，会把 Service Entry 的 Minor Version 当垃圾丢掉。
//
// 单 entry 且 entries_len = 16 时，Eventgroup ID 在 **payload 偏移 22**（8+14）。
//
// ===========================================================================
//  通配语义只属于 FindService
// ===========================================================================
//
//   Instance ID = 0xFFFF 和 Major Version = 0xFF 的"任意/所有"语义
//   **只在 FindService（0x00）里合法**。
//   SubscribeEventgroup / OfferService 的 instance 必须是具体值——
//   是否拒收由上层（M3.2.9）决定，本模块只负责解析。
//
// ===========================================================================
//  TTL 语义（本模块只解析，不动作）
// ===========================================================================
//
//   TTL = 0xFFFFFF   永久
//   0 < TTL          有期限
//   TTL = 0          停止：0x06→退订 / 0x01→服务下线 / 0x07→订阅被拒
//
// M3.2.6b：新建模块，只有解析器。状态机在 M3.2.9。

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  报文身份
// ---------------------------------------------------------------------------

inline constexpr std::uint16_t kSdServiceId = kReservedServiceId;  // 0xFFFF，见 message.h
inline constexpr std::uint16_t kSdMethodId = 0x8100;
inline constexpr MessageId kSdMessageId{kSdServiceId, kSdMethodId};

/// SD 报文的消息类型（NOTIFICATION，不是 REQUEST）
inline constexpr MessageType kSdMessageType = MessageType::Notification;

/// SD 的 UDP 端口（M3.2.8/M3.2.9 用）
inline constexpr std::uint16_t kSdUdpPort = 30490;

// ---------------------------------------------------------------------------
//  Entry 类型
// ---------------------------------------------------------------------------

inline constexpr std::uint8_t kSdEntryFindService = 0x00;
inline constexpr std::uint8_t kSdEntryOfferService = 0x01;           // TTL=0 表示 StopOffer
inline constexpr std::uint8_t kSdEntrySubscribeEventgroup = 0x06;    // TTL=0 表示 StopSubscribe
inline constexpr std::uint8_t kSdEntrySubscribeEventgroupAck = 0x07; // TTL=0 表示 Nack

/// 是否是 Service Entry（后 4 字节解释为 Minor Version）
constexpr bool is_service_entry(std::uint8_t type) noexcept {
    return type == kSdEntryFindService || type == kSdEntryOfferService;
}

/// 是否是 Eventgroup Entry（后 4 字节解释为 Reserved/Counter/Eventgroup ID）
constexpr bool is_eventgroup_entry(std::uint8_t type) noexcept {
    return type == kSdEntrySubscribeEventgroup || type == kSdEntrySubscribeEventgroupAck;
}

// ---------------------------------------------------------------------------
//  常量
// ---------------------------------------------------------------------------

inline constexpr std::uint32_t kSdTtlInfinite = 0xFFFFFFu;
inline constexpr std::uint8_t kSdFlagReboot = 0x80u;

/// payload 相对偏移（**不含** 16 字节 SOME/IP 头）：
///   [0] Flags  [1..3] Reserved  [4..7] Entries Length  -> 共 8 字节
inline constexpr std::size_t kSdPayloadPreambleSize = 8;

/// 兼容旧名。含义同上：payload 前导区大小。
inline constexpr std::size_t kSdHeaderSize = kSdPayloadPreambleSize;

inline constexpr std::size_t kSdEntrySize = 16;

// ---------------------------------------------------------------------------
//  解析结果
// ---------------------------------------------------------------------------

/// 一条 SD entry。字段是否有效由类型决定，见「字段有效性矩阵」：
///
///   type 0x00/0x01 : minor_version 有效；counter / eventgroup 恒为 0
///   type 0x06/0x07 : counter / eventgroup 有效；minor_version 恒为 0
///   其它 type      : 三个字段恒为 0，type 原样保留
struct SdEntry {
    std::uint8_t type = 0;
    std::uint8_t index_first_option_run = 0;
    std::uint8_t index_second_option_run = 0;
    std::uint8_t number_of_options_1 = 0;  // 4 位值，0..15
    std::uint8_t number_of_options_2 = 0;  // 4 位值，0..15
    std::uint16_t service = 0;
    std::uint16_t instance = 0;           // 0xFFFF 的通配语义只对 FindService 合法
    std::uint8_t major_version = 0;
    std::uint32_t ttl = 0;                // 24 位值，0..0xFFFFFF
    std::uint8_t counter = 0;             // 4 位值（entry[13] & 0x0F）；非 Eventgroup Entry 为 0
    std::uint16_t eventgroup = 0;         // 仅 0x06/0x07 有效
    std::uint32_t minor_version = 0;      // 仅 0x00/0x01 有效
};

/// 解析状态。判定顺序固定，见 parse_sd_payload 的契约。
enum class SdStatus {
    Ok = 0,
    TooShort,           // payload.size() < 8
    BadEntriesLength,   // entries_len % 16 != 0
    Truncated,          // 长度字段本身不全（entries 或 options）
    BadOptionsLength,   // 总长等式不成立
};

struct SdParseResult {
    SdStatus status = SdStatus::Ok;
    std::uint8_t flags = 0;           // 原始 Flags 字节；reboot 见 (flags & kSdFlagReboot)

    /// **Options 内容起点**（不是 Options Length 字段的偏移）。
    ///   = 8 + entries_len + 4 = **12 + entries_len**
    /// 失败时为 0。
    ///
    /// 易错点：8 + entries_len 指向的是 4 字节的 Options Length 字段本身，
    /// 不是 Options 内容。M3.2.9 要按 options_offset 读 options_length 个字节，
    /// 用错会"静默读到长度字段的 4 字节 + 前 M-4 个 option 字节"，不崩溃但解析错。
    std::size_t options_offset = 0;

    /// Options 区字节数（= payload 里 Options Length 字段的值）。失败时为 0。
    std::size_t options_length = 0;

    std::vector<SdEntry> entries;
};

/// 判定一条 SOME/IP 报文是不是 SD 报文。
///
/// 三件事同时成立才算：Message ID == 0xFFFF:0x8100、Message Type == NOTIFICATION。
/// （不额外校验 protocol/interface version：那是 decode 层的职责。）
///
/// M3.2.9 / core 用这个，别各处重复写 0xFFFF8100 魔数。
inline bool is_sd_message(const Message &message) noexcept {
    return message.header.message_id.service == kSdServiceId &&
           message.header.message_id.member == kSdMethodId &&
           message.header.message_type == kSdMessageType;
}

/// 解析 SD 报文的 payload（**不含 16 字节 SOME/IP 头**）。
///
/// 输入：payload 的完整字节序列。
///
/// 输出：SdParseResult。
///
/// 行为契约（判定顺序固定，实现不得调整）：
///   ① payload.size() < 8                       -> TooShort
///   ② N = be32(payload+4)；N % 16 != 0          -> BadEntriesLength
///   ③ 8 + N + 4 > payload.size()               -> Truncated
///   ④ M = be32(payload + 8 + N)
///      8 + N + 4 + M != payload.size()         -> BadOptionsLength
///   ⑤ 逐条解析 entry                            -> Ok
///
/// 失败语义：status 非 Ok 时，entries 为空、flags/options_offset/options_length 全为 0。
///          **不保留半成品**——调用方不该从失败结果里读到任何有效数据。
///
/// 成功时：options_offset = **12 + N**（Options 内容起点）、options_length = M。
///         注意 8 + N 是 Options Length 字段本身的偏移，不是内容起点。
///
/// 边界条件：
///   - N == 0 是合法的（空 entries 数组），返回 Ok + 空 entries
///   - N == 0xFFFFFFFF 必须被 ② 拦住（0xFFFFFFFF % 16 = 15）
///   - 未知 entry type（如 0x02/0xFF）：**不失败**，原样保留 type，专用字段置 0
///   - Reserved 字段不做"必须为 0"的校验（不同 revision 有差异，拒收会挡掉合法报文）
///   - 计算长度一律用 std::size_t，防 32 位回绕
///
/// 注意：**不要**给本函数标 noexcept——它返回 vector，分配失败时 noexcept
///       会直接 terminate，与"返回状态码、不抛异常"的契约自相矛盾。
SdParseResult parse_sd_payload(const std::vector<std::uint8_t> &payload);

/// 该 entry 是否表示"停止"（退订 / 服务下线 / 订阅被拒）。
///
/// 契约：
///   - 0x01 OfferService        + TTL=0 -> StopOfferService（服务下线）
///   - 0x06 SubscribeEventgroup + TTL=0 -> StopSubscribeEventgroup（退订）
///   - 0x07 SubscribeAck        + TTL=0 -> SubscribeEventgroupNack（订阅被拒）
///   - **0x00 FindService 的 TTL 无意义**（规范要求接收方忽略其值），恒返回 false
///
/// 本模块只提供判定，不执行任何动作。
constexpr bool sd_is_stop(const SdEntry &entry) noexcept {
    if (entry.type == kSdEntryFindService) {
        return false;   // FindService 的 TTL 不使用，不能当成"停止"
    }
    return entry.ttl == 0;
}

}  // namespace gateway::someip