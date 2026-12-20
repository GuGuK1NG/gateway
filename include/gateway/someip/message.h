// SOME/IP 报文格式定义与编解码接口
//
// 规格参考：SOME/IP Protocol Specification V1.1（AUTOSAR）
// 本文件只做「字节 <-> 结构」的转换，不涉及任何 socket 操作。
//
// 报文布局（全部大端序）：
//
//   偏移  大小  字段
//   ----  ----  ------------------------------------------
//    0     2    Service ID
//    2     2    Method / Event ID
//    4     4    Length              ← 覆盖偏移 8 到报文末尾
//    8     2    Client ID
//   10     2    Session ID
//   12     1    Protocol Version    = 0x01
//   13     1    Interface Version
//   14     1    Message Type
//   15     1    Return Code
//   16     N    Payload
//
// 关键关系：
//   总长度   = 16 + payload.size()
//   Length   = 总长度 - 8 = 8 + payload.size()
//
// M3.2.1 已完成验收（207 checks）：16 字节头、Length 语义、边界检查、四类解码错误。

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gateway::someip {

// ---------------------------------------------------------------------------
//  常量
// ---------------------------------------------------------------------------

/// 报文头固定 16 字节
inline constexpr std::size_t kHeaderSize = 16;

/// 协议版本，固定 0x01
inline constexpr std::uint8_t kProtocolVersion = 0x01;

/// Length 字段的基数：Length = kLengthBase + payload.size()
/// （覆盖 Request ID(4) + ProtocolVersion(1) + InterfaceVersion(1)
///   + MessageType(1) + ReturnCode(1) = 8 字节）
inline constexpr std::uint32_t kLengthBase = 8;

/// 允许的最大负载长度：受 Length 字段（uint32）约束，
/// 这里给一个实用上限，防止恶意报文导致巨量分配。
inline constexpr std::size_t kMaxPayload = 64 * 1024 * 1024;

/// 会话号的有效范围：0x0001 - 0xFFFF（0 表示无效）
inline constexpr std::uint16_t kSessionIdMin = 0x0001;
inline constexpr std::uint16_t kSessionIdMax = 0xFFFF;

// ---------------------------------------------------------------------------
//  ID 保留值与有效范围（SOME/IP 规范）
// ---------------------------------------------------------------------------
//
// 所有模块统一引用这里，不要在 service.cpp / event.cpp / sd.h 各处硬编码 0xFFFF。
//
//   Service ID      : 0x0001 - 0xFFFE 有效；0x0000 保留；0xFFFF 保留（SD/魔数）
//   Instance ID     : 0x0001 - 0xFFFE 有效；0x0000 保留；0xFFFF 通配（仅 FindService）
//   Method ID       : 0x0001 - 0x7FFF 有效（0x0000 保留）
//   Event ID        : 0x8000 - 0xFFFE 有效（0xFFFF 保留；0x8100 是 SD）
//   Eventgroup ID   : 0x0001 - 0xFFFE 有效；0x0000 保留；0xFFFF = All Eventgroups
//
// 注：本项目的 ServiceServer / EventPublisher 按这些范围做注册/绑定校验；
//     SD 解析器（sd.h）只解析字节，不做范围校验（由 M3.2.9 消费时决定）。

inline constexpr std::uint16_t kMinServiceId = 0x0001;
inline constexpr std::uint16_t kMaxServiceId = 0xFFFE;
/// 保留服务 ID（SD / Magic Cookie 占用）
inline constexpr std::uint16_t kReservedServiceId = 0xFFFF;

inline constexpr std::uint16_t kMinInstanceId = 0x0001;
inline constexpr std::uint16_t kMaxInstanceId = 0xFFFE;
/// 通配实例（仅 FindService 合法）
inline constexpr std::uint16_t kWildcardInstanceId = 0xFFFF;

inline constexpr std::uint16_t kMinMethodId = 0x0001;
inline constexpr std::uint16_t kMaxMethodId = 0x7FFF;

inline constexpr std::uint16_t kMinEventId = 0x8000;
inline constexpr std::uint16_t kMaxEventId = 0xFFFE;

inline constexpr std::uint16_t kMinEventgroupId = 0x0001;
inline constexpr std::uint16_t kMaxEventgroupId = 0xFFFE;
/// 通配 eventgroup（All Eventgroups，仅 SD 的 FindService 等场景语义）
inline constexpr std::uint16_t kAllEventgroups = 0xFFFF;

/// 判断某个 ID 是否落在有效范围（区间两端均含）
constexpr bool in_range(std::uint16_t id, std::uint16_t lo, std::uint16_t hi) noexcept {
    return id >= lo && id <= hi;
}

// ---------------------------------------------------------------------------
//  Message Type
// ---------------------------------------------------------------------------

enum class MessageType : std::uint8_t {
    Request = 0x00,
    RequestNoReturn = 0x01,
    Notification = 0x02,
    TpRequest = 0x20,
    TpRequestNoReturn = 0x21,
    TpNotification = 0x22,
    Response = 0x80,
    Error = 0x81,
    TpResponse = 0xA0,
    TpError = 0xA1,
};

/// 是否为已定义的报文类型（未知类型必须被拒绝）
bool is_valid(MessageType type) noexcept;

/// 是否为 SOME/IP-TP 分片报文
bool is_tp(MessageType type) noexcept;

// ---------------------------------------------------------------------------
//  Return Code
// ---------------------------------------------------------------------------

enum class ReturnCode : std::uint8_t {
    Ok = 0x00,
    NotOk = 0x01,
    UnknownService = 0x02,
    UnknownMethod = 0x03,
    NotReady = 0x04,
    NotReachable = 0x05,
    Timeout = 0x06,
    WrongProtocolVersion = 0x07,
    WrongInterfaceVersion = 0x08,
    MalformedMessage = 0x09,
    WrongMessageType = 0x0A,
};

/// Return Code 不做校验：未知值原样保存（规范可能扩展）
bool is_valid(ReturnCode code) noexcept;

// ---------------------------------------------------------------------------
//  Message ID = Service ID(高 16 位) | Method/Event ID(低 16 位)
// ---------------------------------------------------------------------------

struct MessageId {
    std::uint16_t service = 0;
    std::uint16_t member = 0;

    constexpr std::uint32_t value() const noexcept {
        return (static_cast<std::uint32_t>(service) << 16) |
               static_cast<std::uint32_t>(member);
    }

    static constexpr MessageId from_value(std::uint32_t raw) noexcept {
        return MessageId{static_cast<std::uint16_t>(raw >> 16),
                         static_cast<std::uint16_t>(raw & 0xFFFFu)};
    }

    friend constexpr bool operator==(MessageId a, MessageId b) noexcept {
        return a.service == b.service && a.member == b.member;
    }
    friend constexpr bool operator!=(MessageId a, MessageId b) noexcept {
        return !(a == b);
    }
};

// ---------------------------------------------------------------------------
//  Request ID = Client ID(高 16 位) | Session ID(低 16 位)
// ---------------------------------------------------------------------------

struct RequestId {
    std::uint16_t client = 0;
    std::uint16_t session = 0;

    constexpr std::uint32_t value() const noexcept {
        return (static_cast<std::uint32_t>(client) << 16) |
               static_cast<std::uint32_t>(session);
    }

    static constexpr RequestId from_value(std::uint32_t raw) noexcept {
        return RequestId{static_cast<std::uint16_t>(raw >> 16),
                         static_cast<std::uint16_t>(raw & 0xFFFFu)};
    }

    friend constexpr bool operator==(RequestId a, RequestId b) noexcept {
        return a.client == b.client && a.session == b.session;
    }
    friend constexpr bool operator!=(RequestId a, RequestId b) noexcept {
        return !(a == b);
    }
};

// ---------------------------------------------------------------------------
//  报文头
// ---------------------------------------------------------------------------

struct Header {
    MessageId message_id{};
    RequestId request_id{};
    std::uint8_t protocol_version = kProtocolVersion;
    std::uint8_t interface_version = 0;
    MessageType message_type = MessageType::Request;
    ReturnCode return_code = ReturnCode::Ok;
};

// ---------------------------------------------------------------------------
//  完整报文
// ---------------------------------------------------------------------------

struct Message {
    Header header{};
    std::vector<std::uint8_t> payload;
};

// ---------------------------------------------------------------------------
//  头编码 / 解码
// ---------------------------------------------------------------------------

/// 把 header 编码到 out（调用方保证 out 至少有 kHeaderSize 字节）。
/// Length 字段这里不写——由 encode_message 按 payload 大小填入。
/// 本函数会把 length 字段写 0，避免调用方误用未初始化内存。
void encode_header(const Header& header, std::uint8_t* out) noexcept;

/// 从 in 的前 kHeaderSize 字节解码。
/// 成功返回 true；协议版本或报文类型非法返回 false。
bool decode_header(const std::uint8_t* in, Header& out) noexcept;

// ---------------------------------------------------------------------------
//  整报文编解码
// ---------------------------------------------------------------------------

/// 编码完整报文：16 字节头 + payload。Length 自动计算。
std::vector<std::uint8_t> encode_message(const Message& message);

enum class DecodeStatus {
    Ok = 0,
    /// 数据不足 kHeaderSize
    TooShort,
    /// 头里的 Length 与实际长度不符（Length != size - 8）
    BadLength,
    /// 协议版本 != 0x01
    BadProtocolVersion,
    /// 报文类型未定义
    BadMessageType,
};

/// 解码完整报文。失败时 out 不被修改，返回具体原因。
DecodeStatus decode_message(const std::uint8_t* data, std::size_t size,
                            Message& out) noexcept;

DecodeStatus decode_message(const std::vector<std::uint8_t>& data,
                            Message& out) noexcept;

/// 状态的中文描述，便于打印
const char* to_string(DecodeStatus status) noexcept;

// ---------------------------------------------------------------------------
//  PayloadWriter：按大端序往缓冲区追加字段
// ---------------------------------------------------------------------------

class PayloadWriter {
public:
    PayloadWriter() = default;

    /// 追加 1 字节
    PayloadWriter& u8(std::uint8_t v);
    /// 追加 2 字节，大端序
    PayloadWriter& u16(std::uint16_t v);
    /// 追加 4 字节，大端序
    PayloadWriter& u32(std::uint32_t v);
    /// 追加 4 字节，按补码转成 uint32 后大端序
    PayloadWriter& i32(std::int32_t v);
    /// 追加 4 字节，IEEE-754 单精度大端序
    PayloadWriter& f32(float v);
    /// 追加 8 字节，IEEE-754 双精度大端序
    PayloadWriter& f64(double v);

    /// 追加字符串：[4 字节长度][UTF-8 字节]['\0']
    /// 长度 = 字符数 + 1（包含终止符）
    /// 例："abc" -> 00 00 00 04  61 62 63 00
    ///     ""    -> 00 00 00 01  00
    PayloadWriter& string(const std::string& s);

    /// 追加原始字节
    PayloadWriter& bytes(const void* data, std::size_t size);

    const std::vector<std::uint8_t>& data() const noexcept { return buf_; }
    std::size_t size() const noexcept { return buf_.size(); }
    void clear() noexcept { buf_.clear(); }

private:
    std::vector<std::uint8_t> buf_;
};

// ---------------------------------------------------------------------------
//  PayloadReader：按大端序读取，每次读都做边界检查
// ---------------------------------------------------------------------------

class PayloadReader {
public:
    PayloadReader(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size) {}

    explicit PayloadReader(const std::vector<std::uint8_t>& data) noexcept
        : data_(data.data()), size_(data.size()) {}

    /// 以下每个读取函数：成功返回 true；越界返回 false 且把 ok() 置为 false。
    /// 一旦 ok() 为 false，后续所有读取都直接返回 false。
    bool u8(std::uint8_t& out) noexcept;
    bool u16(std::uint16_t& out) noexcept;
    bool u32(std::uint32_t& out) noexcept;
    bool i32(std::int32_t& out) noexcept;
    bool f32(float& out) noexcept;
    bool f64(double& out) noexcept;

    /// 读取字符串：期望 [4 字节长度][字节][可选 '\0']
    /// 长度字段含终止符；读到超过剩余长度或长度为 0 时返回 false。
    bool string(std::string& out);

    /// 读取 size 字节原始数据
    bool bytes(void* out, std::size_t size) noexcept;

    /// 跳过 size 字节
    bool skip(std::size_t size) noexcept;

    /// 剩余未读字节数
    std::size_t remaining() const noexcept { return size_ - pos_; }

    /// 是否还能继续读（所有已发生的读取都成功）
    bool ok() const noexcept { return ok_; }

    /// 已读位置
    std::size_t position() const noexcept { return pos_; }

private:
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace gateway::someip