// SOME/IP 报文编解码实现
//
// ===========================================================================
//  这是 TODO 桩：所有函数都只返回默认值，测试现在是红的。
//  你的任务是把下面每个 TODO 换成正确实现，让 test_someip_message 变绿。
//
//  规格和设计讨论见：M3.2.1_SOMEIP报文格式讨论.md
//  契约和常数见：    include/gateway/someip/message.h
// ===========================================================================

#include "gateway/someip/message.h"
#include <cstring> 
namespace gateway::someip {

// ===========================================================================
//  内部工具：大端序读写（已完成，下面的业务函数直接调用）
// ===========================================================================
//
// 用法：
//   写头：put_u16(out + 0, message_id.service);
//         put_u16(out + 2, message_id.member);
//         put_u32(out + 4, length);
//   读头：const auto service = get_u16(in + 0);
//         const auto length  = get_u32(in + 4);
//
// 注意：
//   - 这几个函数不做边界检查！调用方必须先确认指针后面确实有 2/4 字节。
//   - 用移位而不是 memcpy + ntohs，是因为移位没有平台依赖、没有对齐要求，
//     交叉编译到 ARM 时行为完全一致。
//   - 标了 [[maybe_unused]]，所以就算你暂时还没在某个函数里用，也不会被
//     -Werror 拦下来。

namespace {

[[maybe_unused]] inline void put_u16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

[[maybe_unused]] inline void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

[[maybe_unused]] inline std::uint16_t get_u16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                      static_cast<std::uint16_t>(p[1]));
}

[[maybe_unused]] inline std::uint32_t get_u32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
            static_cast<std::uint32_t>(p[3]);
}

}  // namespace

// ---------------------------------------------------------------------------
//  枚举判定
// ---------------------------------------------------------------------------

bool is_valid(MessageType type) noexcept {
    // TODO: 只有下面这 10 个值是合法的，其余返回 false
    //   0x00 Request          0x01 RequestNoReturn    0x02 Notification
    //   0x20 TpRequest        0x21 TpRequestNoReturn  0x22 TpNotification
    //   0x80 Response         0x81 Error
    //   0xA0 TpResponse       0xA1 TpError
    switch (type) {
        case MessageType::Request:
        case MessageType::RequestNoReturn:
        case MessageType::Notification:
        case MessageType::TpRequest:
        case MessageType::TpRequestNoReturn:
        case MessageType::TpNotification:
        case MessageType::Response:
        case MessageType::Error:
        case MessageType::TpResponse:
        case MessageType::TpError:
            return true;
    }
    return false;
}

bool is_tp(MessageType type) noexcept {
    // TODO: TP 类型是 0x20 / 0x21 / 0x22 / 0xA0 / 0xA1
    switch (type) {
        case MessageType::TpRequest:
        case MessageType::TpRequestNoReturn:
        case MessageType::TpNotification:
        case MessageType::TpResponse:
        case MessageType::TpError:
            return true;
        default:
            break;
    }
    return false;
}

bool is_valid(ReturnCode code) noexcept {
    // TODO: 0x00 - 0x0A 合法
    switch(code){
        case ReturnCode::Ok:
        case ReturnCode::NotOk:
        case ReturnCode::UnknownService:
        case ReturnCode::UnknownMethod:
        case ReturnCode::NotReady:
        case ReturnCode::NotReachable:
        case ReturnCode::Timeout:
        case ReturnCode::WrongProtocolVersion:
        case ReturnCode::WrongInterfaceVersion:
        case ReturnCode::MalformedMessage:
        case ReturnCode::WrongMessageType:
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
//  头编码 / 解码
// ---------------------------------------------------------------------------

void encode_header(const Header& header, std::uint8_t* out) noexcept {
    // TODO: 按大端序把 16 字节写进 out
    //
    //   偏移 0-1   Message ID 高 16 位（service）
    //   偏移 2-3   Message ID 低 16 位（member）
    //   偏移 4-7   Length（本函数写 0，由 encode_message 负责填）
    //   偏移 8-9   Client ID
    //   偏移 10-11 Session ID
    //   偏移 12    protocol_version
    //   偏移 13    interface_version
    //   偏移 14    static_cast<uint8_t>(message_type)
    //   偏移 15    static_cast<uint8_t>(return_code)
    //
    // 提示：可以自己写两个小工具函数 put_u16_be / put_u32_be
    put_u16(out,header.message_id.service);
    put_u16(out + 2,header.message_id.member);
    put_u32(out+4,0);
    put_u16(out+8,header.request_id.client);
    put_u16(out+10,header.request_id.session);
    out[12] = header.protocol_version;
    out[13] = header.interface_version;
    out[14] = static_cast<std::uint8_t>(header.message_type);
    out[15] = static_cast<std::uint8_t>(header.return_code);
}

bool decode_header(const std::uint8_t* in, Header& out) noexcept {
    // TODO: 按大端序读出 16 字节
    //
    // 校验：
    //   - protocol_version 必须是 kProtocolVersion(0x01)，否则返回 false
    //   - message_type 必须 is_valid，否则返回 false
    //   - return_code 不校验，原样保存
    //
    // 提示：大端序读 16 位 = (in[0] << 8) | in[1]
    //       大端序读 32 位 = (in[0] << 24) | (in[1] << 16) | (in[2] << 8) | in[3]
    if(in[12]!=kProtocolVersion){
        return false;
    }
    MessageType message_type = static_cast<MessageType>(in[14]);
    if(!is_valid(message_type)){
        return false;
    }
    out.message_id.service=((in[0]<<8)|in[1]);
    out.message_id.member = ((in[2]<<8)|in[3]);
    out.request_id.client = get_u16(in+8);
    out.request_id.session = get_u16(in+10);
    out.protocol_version =  in[12];
    out.interface_version = in[13];
    out.message_type = message_type;
    out.return_code = static_cast<ReturnCode>(in[15]);
    return true;
}

// ---------------------------------------------------------------------------
//  整报文编解码
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> encode_message(const Message& message) {
    // TODO:
    //   1. 分配 kHeaderSize + payload.size() 的缓冲区
    //   2. encode_header 写前 16 字节
    //   3. 把 Length = kLengthBase + payload.size() 用大端序写到偏移 4
    //   4. 拷贝 payload 到偏移 16
    std::vector<std::uint8_t> result;
    result.resize(kHeaderSize+message.payload.size());
    encode_header(message.header,result.data());
    put_u32(result.data()+4,kLengthBase+message.payload.size());
    std::copy(message.payload.begin(),message.payload.end(),result.begin()+kHeaderSize);
    return result;
}

DecodeStatus decode_message(const std::uint8_t* data, std::size_t size,
                            Message& out) noexcept {
    // TODO: 按这个顺序检查
    //   1. size < kHeaderSize              -> TooShort
    //   2. 读偏移 4 的 Length，必须等于 size - kLengthBase  -> 否则 BadLength
    //   3. 调 decode_header 校验协议版本和报文类型
    //      失败时再判断具体是哪一个：
    //        data[12] != kProtocolVersion -> BadProtocolVersion
    //        否则                          -> BadMessageType
    //   4. 填 out.header，out.payload 从偏移 16 拷贝 size - 16 字节
    //   5. 成功返回 Ok
    //
    // 注意：失败时不要修改 out。
    if(size<kHeaderSize){
        return DecodeStatus::TooShort;
    }
    if(get_u32(data+4)!=size - kLengthBase){
        return DecodeStatus::BadLength;
    }
    if(data[12]!=kProtocolVersion){
        return DecodeStatus::BadProtocolVersion;
    }
    if(!is_valid(static_cast<MessageType>(data[14]))){
        return DecodeStatus::BadMessageType;
    }
    decode_header(data,out.header);
    out.payload.assign(data+kHeaderSize,data+size);
    return DecodeStatus::Ok;
}

DecodeStatus decode_message(const std::vector<std::uint8_t>& data,
                            Message& out) noexcept {
    // TODO: 转调上面那个
    return decode_message(data.data(), data.size(), out);
}

const char* to_string(DecodeStatus status) noexcept {
    // switch 故意不写 default：漏掉任何一个枚举值编译器会报 -Wswitch，
    // 逼你在加新状态时同步补上描述。
    switch (status) {
        case DecodeStatus::Ok:
            return "成功";
        case DecodeStatus::TooShort:
            return "数据不足 16 字节";
        case DecodeStatus::BadLength:
            return "Length 字段与实际长度不符";
        case DecodeStatus::BadProtocolVersion:
            return "协议版本不是 0x01";
        case DecodeStatus::BadMessageType:
            return "未知的报文类型";
    }
    return "未知状态";
    
}
// ---------------------------------------------------------------------------
//  PayloadWriter
// ---------------------------------------------------------------------------

PayloadWriter& PayloadWriter::u8(std::uint8_t v) {
    // TODO: 往 buf_ 追加 1 字节
    buf_.push_back(v);
    return *this;
}

PayloadWriter& PayloadWriter::u16(std::uint16_t v) {
    // TODO: 大端序追加 2 字节
    buf_.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
    return *this;
}

PayloadWriter& PayloadWriter::u32(std::uint32_t v) {
    // TODO: 大端序追加 4 字节
    buf_.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
    return *this;
}

PayloadWriter& PayloadWriter::i32(std::int32_t v) {
    // TODO: 先 static_cast<std::uint32_t>，再按 u32 追加
    return u32(static_cast<std::uint32_t>(v));
}

PayloadWriter& PayloadWriter::f32(float v) {
    // TODO: 用 std::memcpy 把 float 的位模式搬到 uint32_t（不要用联合体，
    //       也不要用 reinterpret_cast 解引用——都违反严格别名规则），
    //       然后按 u32 大端序追加。
    std::uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return u32(bits);
}

PayloadWriter& PayloadWriter::f64(double v) {
    // TODO: 同上，uint64_t，大端序追加 8 字节
    std::uint64_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 56) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 48) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 40) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 32) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 24) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 16) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>((bits >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(bits & 0xFF));
    return *this;
}

PayloadWriter& PayloadWriter::string(const std::string& s) {
    // TODO: 先写 4 字节长度（= s.size() + 1），再写字符，最后写一个 0
    u32(static_cast<std::uint32_t>(s.size() + 1));
    buf_.insert(buf_.end(), s.begin(), s.end());
    buf_.push_back(0);
    return *this;
}

PayloadWriter& PayloadWriter::bytes(const void* data, std::size_t size) {
    // TODO: 把 [data, data+size) 追加到 buf_ 末尾
    if(data!=nullptr && size>0){
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        buf_.insert(buf_.end(), bytes, bytes + size);
    }
    return *this;
}

// ---------------------------------------------------------------------------
//  PayloadReader
// ---------------------------------------------------------------------------

bool PayloadReader::u8(std::uint8_t& out) noexcept {
    // TODO: 检查 pos_ + 1 <= size_；不够就把 ok_ 置 false 并返回 false
    if(ok()==false){
        return false;
    }
    if(pos_ +1 > size_){
        ok_ = false;
        return false;
    }
    out = data_[pos_];
    pos_ += 1;
    return true;
}

bool PayloadReader::u16(std::uint16_t& out) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ +2 > size_){
        ok_ = false;
        return false;
    }
    out = (static_cast<std::uint16_t>(data_[pos_]) << 8) | static_cast<std::uint16_t>(data_[pos_ + 1]);
    pos_ += 2;
    return true;
}

bool PayloadReader::u32(std::uint32_t& out) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ +4 > size_){
        ok_ = false;
        return false;
    }
    out = (static_cast<std::uint32_t>(data_[pos_]) << 24) 
    | (static_cast<std::uint32_t>(data_[pos_ + 1]) << 16) 
    | (static_cast<std::uint32_t>(data_[pos_ + 2]) << 8) 
    | static_cast<std::uint32_t>(data_[pos_ + 3]);
    pos_ += 4;
    return true;
}

bool PayloadReader::i32(std::int32_t& out) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ +4 > size_){
        ok_ = false;
        return false;
    }
    out = (static_cast<std::int32_t>(data_[pos_]) << 24) 
    | (static_cast<std::int32_t>(data_[pos_ + 1]) << 16) 
    | (static_cast<std::int32_t>(data_[pos_ + 2]) << 8) 
    | static_cast<std::int32_t>(data_[pos_ + 3]);
    pos_ += 4;
    return true;
}

bool PayloadReader::f32(float& out) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ +4 > size_){
        ok_ = false;
        return false;
    }
    std::uint32_t bits = (static_cast<std::uint32_t>(data_[pos_]) << 24) 
    | (static_cast<std::uint32_t>(data_[pos_ + 1]) << 16) 
    | (static_cast<std::uint32_t>(data_[pos_ + 2]) << 8) 
    | static_cast<std::uint32_t>(data_[pos_ + 3]);
    memcpy(&out, &bits, sizeof(out));
    pos_ += 4;
    return true;
}

bool PayloadReader::f64(double& out) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ +8 > size_){
        ok_ = false;
        return false;
    }
    std::uint64_t bits = (static_cast<std::uint64_t>(data_[pos_]) << 56) 
    | (static_cast<std::uint64_t>(data_[pos_ + 1]) << 48) 
    | (static_cast<std::uint64_t>(data_[pos_ + 2]) << 40) 
    | (static_cast<std::uint64_t>(data_[pos_ + 3]) << 32) 
    | (static_cast<std::uint64_t>(data_[pos_ + 4]) << 24) 
    | (static_cast<std::uint64_t>(data_[pos_ + 5]) << 16) 
    | (static_cast<std::uint64_t>(data_[pos_ + 6]) << 8) 
    | static_cast<std::uint64_t>(data_[pos_ + 7]);
    memcpy(&out, &bits, sizeof(out));
    pos_ += 8;
    return true;
}

bool PayloadReader::string(std::string& out) {
    // TODO:
    //   1. 读 4 字节长度 len（大端）
    //   2. len == 0 或 pos_ + len > size_ -> ok_ = false, return false
    //   3. 取 len 字节；如果最后一个是 '\0' 则去掉
    //   4. 赋给 out，pos_ 前进 len
    if(ok()==false){
        return false;
    }
    std::uint32_t len = 0;
    u32(len);
    if(len == 0 || pos_ + len > size_){
        ok_ = false;
        return false;
    }
    out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
    if(!out.empty() && out.back() == '\0'){
        out.pop_back();
    }
    pos_ += len;
    return true;
}

bool PayloadReader::bytes(void* out, std::size_t size) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ + size > size_){
        ok_ = false;
        return false;
    }
    memcpy(out, data_ + pos_, size);
    pos_ += size;
    return true;
}

bool PayloadReader::skip(std::size_t size) noexcept {
    if(ok()==false){
        return false;
    }
    if(pos_ + size > size_){
        ok_ = false;
        return false;
    }
    pos_ += size;
    return true;
}

}  // namespace gateway::someip