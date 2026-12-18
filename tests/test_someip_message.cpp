// SOME/IP 报文编解码测试
//
// 运行：
//   ~/build/debug/tests/test_someip_message
//   ~/build/debug/tests/test_someip_message header      # 只跑名字含 header 的用例

#include "check.h"
#include "gateway/someip/message.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace sip = gateway::someip;

/// 把字节序列打成 "12 34 00 01" 便于失败时对照
std::string hex(const std::uint8_t* p, std::size_t n) {
    static const char* kDigits = "0123456789ABCDEF";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        if (i != 0) {
            s += ' ';
        }
        s += kDigits[(p[i] >> 4) & 0x0F];
        s += kDigits[p[i] & 0x0F];
    }
    return s;
}

std::string hex(const std::vector<std::uint8_t>& v) { return hex(v.data(), v.size()); }

std::vector<std::uint8_t> bytes_of(std::initializer_list<unsigned> init) {
    std::vector<std::uint8_t> v;
    v.reserve(init.size());
    for (unsigned x : init) {
        v.push_back(static_cast<std::uint8_t>(x));
    }
    return v;
}

/// 安全取字节：越界返回 0xFF 而不是崩溃。
/// （桩实现返回空 vector 时也要能跑出「失败」而不是段错误）
std::uint8_t at(const std::vector<std::uint8_t>& v, std::size_t i) {
    return i < v.size() ? v[i] : static_cast<std::uint8_t>(0xFF);
}

unsigned at_u(const std::vector<std::uint8_t>& v, std::size_t i) {
    return static_cast<unsigned>(at(v, i));
}

// ===========================================================================
//  MessageId / RequestId 的拆装
// ===========================================================================

void test_ids() {
    if (!check::selected("ids")) {
        return;
    }
    check::begin("ids");

    const sip::MessageId mid{0x1234, 0x5678};
    CHECK_EQ(mid.value(), 0x12345678u);

    const auto mid2 = sip::MessageId::from_value(0x12345678u);
    CHECK_EQ(mid2.service, 0x1234);
    CHECK_EQ(mid2.member, 0x5678);
    CHECK_TRUE(mid2 == mid);

    // 边界：最大、最小
    const auto mid_max = sip::MessageId::from_value(0xFFFFFFFFu);
    CHECK_EQ(mid_max.service, 0xFFFF);
    CHECK_EQ(mid_max.member, 0xFFFF);

    const auto mid_zero = sip::MessageId::from_value(0u);
    CHECK_EQ(mid_zero.service, 0);
    CHECK_EQ(mid_zero.member, 0);

    const sip::RequestId rid{0x0001, 0xFFFF};
    CHECK_EQ(rid.value(), 0x0001FFFFu);

    const auto rid2 = sip::RequestId::from_value(0x0001FFFFu);
    CHECK_EQ(rid2.client, 0x0001);
    CHECK_EQ(rid2.session, 0xFFFF);
    CHECK_TRUE(rid2 == rid);
    CHECK_FALSE(rid2 != rid);

    // 高低位不能搞混
    const sip::MessageId a{0x0001, 0x0002};
    const sip::MessageId b{0x0002, 0x0001};
    CHECK_TRUE(a != b);

    check::end("ids");
}

// ===========================================================================
//  枚举判定
// ===========================================================================

void test_enums() {
    if (!check::selected("enums")) {
        return;
    }
    check::begin("enums");

    CHECK_TRUE(sip::is_valid(sip::MessageType::Request));
    CHECK_TRUE(sip::is_valid(sip::MessageType::RequestNoReturn));
    CHECK_TRUE(sip::is_valid(sip::MessageType::Notification));
    CHECK_TRUE(sip::is_valid(sip::MessageType::TpRequest));
    CHECK_TRUE(sip::is_valid(sip::MessageType::TpRequestNoReturn));
    CHECK_TRUE(sip::is_valid(sip::MessageType::TpNotification));
    CHECK_TRUE(sip::is_valid(sip::MessageType::Response));
    CHECK_TRUE(sip::is_valid(sip::MessageType::Error));
    CHECK_TRUE(sip::is_valid(sip::MessageType::TpResponse));
    CHECK_TRUE(sip::is_valid(sip::MessageType::TpError));

    // 未定义的类型必须拒绝
    CHECK_FALSE(sip::is_valid(static_cast<sip::MessageType>(0x03)));
    CHECK_FALSE(sip::is_valid(static_cast<sip::MessageType>(0x55)));
    CHECK_FALSE(sip::is_valid(static_cast<sip::MessageType>(0x7F)));
    CHECK_FALSE(sip::is_valid(static_cast<sip::MessageType>(0xFF)));

    // TP 判定
    CHECK_TRUE(sip::is_tp(sip::MessageType::TpRequest));
    CHECK_TRUE(sip::is_tp(sip::MessageType::TpRequestNoReturn));
    CHECK_TRUE(sip::is_tp(sip::MessageType::TpNotification));
    CHECK_TRUE(sip::is_tp(sip::MessageType::TpResponse));
    CHECK_TRUE(sip::is_tp(sip::MessageType::TpError));
    CHECK_FALSE(sip::is_tp(sip::MessageType::Request));
    CHECK_FALSE(sip::is_tp(sip::MessageType::Notification));
    CHECK_FALSE(sip::is_tp(sip::MessageType::Response));
    CHECK_FALSE(sip::is_tp(sip::MessageType::Error));

    // Return Code 0x00-0x0A 合法
    for (unsigned v = 0x00; v <= 0x0A; ++v) {
        CHECK_TRUE(sip::is_valid(static_cast<sip::ReturnCode>(v)));
    }
    CHECK_FALSE(sip::is_valid(static_cast<sip::ReturnCode>(0x0B)));
    CHECK_FALSE(sip::is_valid(static_cast<sip::ReturnCode>(0x80)));

    check::end("enums");
}

// ===========================================================================
//  头编码：字节偏移 + 大端序 + 黄金序列
// ===========================================================================

void test_encode_header() {
    if (!check::selected("encode_header")) {
        return;
    }
    check::begin("encode_header");

    CHECK_EQ(sip::kHeaderSize, static_cast<std::size_t>(16));
    CHECK_EQ(sip::kLengthBase, 8u);
    CHECK_EQ(static_cast<unsigned>(sip::kProtocolVersion), 1u);

    sip::Header h;
    h.message_id = sip::MessageId{0x1234, 0x0001};
    h.request_id = sip::RequestId{0x0001, 0x0001};
    h.protocol_version = 0x01;
    h.interface_version = 0x01;
    h.message_type = sip::MessageType::Request;
    h.return_code = sip::ReturnCode::Ok;

    // 故意写脏，确认 encode_header 会把 16 字节全写满
    std::uint8_t buf[16];
    std::memset(buf, 0xAA, sizeof(buf));

    sip::encode_header(h, buf);

    // 大端序：0x1234 -> 12 34
    CHECK_EQ(static_cast<unsigned>(buf[0]), 0x12u);
    CHECK_EQ(static_cast<unsigned>(buf[1]), 0x34u);
    // 0x0001 -> 00 01
    CHECK_EQ(static_cast<unsigned>(buf[2]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[3]), 0x01u);
    // Length 由 encode_header 写 0
    CHECK_EQ(static_cast<unsigned>(buf[4]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[5]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[6]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[7]), 0x00u);
    // Request ID
    CHECK_EQ(static_cast<unsigned>(buf[8]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[9]), 0x01u);
    CHECK_EQ(static_cast<unsigned>(buf[10]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[11]), 0x01u);
    // 版本 / 类型 / 返回码
    CHECK_EQ(static_cast<unsigned>(buf[12]), 0x01u);
    CHECK_EQ(static_cast<unsigned>(buf[13]), 0x01u);
    CHECK_EQ(static_cast<unsigned>(buf[14]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(buf[15]), 0x00u);
    // 没有残留的 0xAA
    CHECK_EQ(hex(buf, 16), std::string("12 34 00 01 00 00 00 00 00 01 00 01 01 01 00 00"));

    // 换一组值，确认不是碰巧
    sip::Header h2;
    h2.message_id = sip::MessageId{0xABCD, 0xEF01};
    h2.request_id = sip::RequestId{0x1122, 0x3344};
    h2.interface_version = 0x07;
    h2.message_type = sip::MessageType::Notification;
    h2.return_code = sip::ReturnCode::NotOk;

    sip::encode_header(h2, buf);
    CHECK_EQ(hex(buf, 16), std::string("AB CD EF 01 00 00 00 00 11 22 33 44 01 07 02 01"));

    check::end("encode_header");
}

// ===========================================================================
//  头解码
// ===========================================================================

void test_decode_header() {
    if (!check::selected("decode_header")) {
        return;
    }
    check::begin("decode_header");

    const auto raw = bytes_of({0x12, 0x34, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0C,
                               0x00, 0x01, 0x00, 0x02, 0x01, 0x03, 0x80, 0x00});

    sip::Header h;
    CHECK_TRUE(sip::decode_header(raw.data(), h));
    CHECK_EQ(h.message_id.service, 0x1234);
    CHECK_EQ(h.message_id.member, 0x0001);
    CHECK_EQ(h.request_id.client, 0x0001);
    CHECK_EQ(h.request_id.session, 0x0002);
    CHECK_EQ(static_cast<unsigned>(h.protocol_version), 0x01u);
    CHECK_EQ(static_cast<unsigned>(h.interface_version), 0x03u);
    CHECK_TRUE(h.message_type == sip::MessageType::Response);
    CHECK_TRUE(h.return_code == sip::ReturnCode::Ok);

    // 往返：编码后再解码应完全一致
    sip::Header src;
    src.message_id = sip::MessageId{0x0102, 0x0304};
    src.request_id = sip::RequestId{0x0506, 0x0708};
    src.interface_version = 0x09;
    src.message_type = sip::MessageType::Error;
    src.return_code = sip::ReturnCode::Timeout;

    std::uint8_t buf[16];
    sip::encode_header(src, buf);

    sip::Header dst;
    CHECK_TRUE(sip::decode_header(buf, dst));
    CHECK_TRUE(dst.message_id == src.message_id);
    CHECK_TRUE(dst.request_id == src.request_id);
    CHECK_EQ(static_cast<unsigned>(dst.interface_version), 0x09u);
    CHECK_TRUE(dst.message_type == sip::MessageType::Error);
    CHECK_TRUE(dst.return_code == sip::ReturnCode::Timeout);

    // 协议版本不是 0x01 -> 拒绝
    auto bad_ver = raw;
    bad_ver[12] = 0x02;
    sip::Header tmp;
    CHECK_FALSE(sip::decode_header(bad_ver.data(), tmp));

    // 未知报文类型 -> 拒绝
    auto bad_type = raw;
    bad_type[14] = 0x55;
    CHECK_FALSE(sip::decode_header(bad_type.data(), tmp));

    // return code 不校验：0x7F 也应接受
    auto odd_rc = raw;
    odd_rc[15] = 0x7F;
    CHECK_TRUE(sip::decode_header(odd_rc.data(), tmp));
    CHECK_EQ(static_cast<unsigned>(tmp.return_code), 0x7Fu);

    check::end("decode_header");
}

// ===========================================================================
//  整报文编码：Length 语义是关键
// ===========================================================================

void test_encode_message() {
    if (!check::selected("encode_message")) {
        return;
    }
    check::begin("encode_message");

    sip::Message m;
    m.header.message_id = sip::MessageId{0x1234, 0x0001};
    m.header.request_id = sip::RequestId{0x0001, 0x0001};
    m.header.interface_version = 0x01;
    m.header.message_type = sip::MessageType::Request;
    m.header.return_code = sip::ReturnCode::Ok;
    m.payload = bytes_of({0xDE, 0xAD, 0xBE, 0xEF});

    const auto wire = sip::encode_message(m);

    // 总长度 = 16 + 4 = 20
    CHECK_EQ(wire.size(), static_cast<std::size_t>(20));

    // Length 字段 = 8 + 4 = 12 = 0x0000000C
    CHECK_EQ(at_u(wire, 4), 0x00u);
    CHECK_EQ(at_u(wire, 5), 0x00u);
    CHECK_EQ(at_u(wire, 6), 0x00u);
    CHECK_EQ(at_u(wire, 7), 0x0Cu);

    // 黄金序列
    CHECK_EQ(hex(wire),
             std::string("12 34 00 01 00 00 00 0C 00 01 00 01 01 01 00 00 DE AD BE EF"));

    // 空负载：Length = 8，总长 16
    sip::Message empty;
    empty.header.message_id = sip::MessageId{0x0001, 0x0002};
    empty.header.request_id = sip::RequestId{0x0003, 0x0004};
    const auto wire_empty = sip::encode_message(empty);
    CHECK_EQ(wire_empty.size(), static_cast<std::size_t>(16));
    CHECK_EQ(at_u(wire_empty, 7), 0x08u);
    CHECK_EQ(hex(wire_empty),
             std::string("00 01 00 02 00 00 00 08 00 03 00 04 01 00 00 00"));

    // 大负载：256 字节
    sip::Message big = m;
    big.payload.assign(256, 0x5A);
    const auto wire_big = sip::encode_message(big);
    CHECK_EQ(wire_big.size(), static_cast<std::size_t>(16 + 256));
    CHECK_EQ(at_u(wire_big, 6), 0x01u);  // 8+256 = 264 = 0x108
    CHECK_EQ(at_u(wire_big, 7), 0x08u);

    check::end("encode_message");
}

// ===========================================================================
//  整报文解码：正常 + 四种错误
// ===========================================================================

void test_decode_message() {
    if (!check::selected("decode_message")) {
        return;
    }
    check::begin("decode_message");

    const auto wire = bytes_of({0x12, 0x34, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0C,
                                0x00, 0x01, 0x00, 0x01, 0x01, 0x01, 0x00, 0x00,
                                0xDE, 0xAD, 0xBE, 0xEF});

    sip::Message m;
    CHECK_TRUE(sip::decode_message(wire, m) == sip::DecodeStatus::Ok);
    CHECK_EQ(m.header.message_id.service, 0x1234);
    CHECK_EQ(m.header.message_id.member, 0x0001);
    CHECK_EQ(m.header.request_id.client, 0x0001);
    CHECK_EQ(m.header.request_id.session, 0x0001);
    CHECK_EQ(static_cast<unsigned>(m.header.interface_version), 0x01u);
    CHECK_TRUE(m.header.message_type == sip::MessageType::Request);
    CHECK_EQ(m.payload.size(), static_cast<std::size_t>(4));
    CHECK_EQ(hex(m.payload), std::string("DE AD BE EF"));

    // vector 重载
    sip::Message m2;
    CHECK_TRUE(sip::decode_message(wire, m2) == sip::DecodeStatus::Ok);
    CHECK_EQ(m2.payload.size(), static_cast<std::size_t>(4));

    // --- 错误 1：数据不足 16 字节 ---
    sip::Message bad;
    CHECK_TRUE(sip::decode_message(static_cast<const std::uint8_t*>(nullptr), 0, bad) ==
               sip::DecodeStatus::TooShort);
    CHECK_TRUE(sip::decode_message(wire.data(), 15, bad) == sip::DecodeStatus::TooShort);

    // --- 错误 2：Length 与实际长度不符 ---
    auto bad_len = wire;
    bad_len[7] = 0x0D;  // 说 13，实际 12
    CHECK_TRUE(sip::decode_message(bad_len, bad) == sip::DecodeStatus::BadLength);

    bad_len = wire;
    bad_len[7] = 0x00;  // 太小
    CHECK_TRUE(sip::decode_message(bad_len, bad) == sip::DecodeStatus::BadLength);

    // 数据被截断但 Length 没改
    CHECK_TRUE(sip::decode_message(wire.data(), 18, bad) == sip::DecodeStatus::BadLength);

    // --- 错误 3：协议版本错 ---
    auto bad_ver = wire;
    bad_ver[12] = 0x02;
    CHECK_TRUE(sip::decode_message(bad_ver, bad) == sip::DecodeStatus::BadProtocolVersion);

    // --- 错误 4：报文类型未知 ---
    auto bad_type = wire;
    bad_type[14] = 0x42;
    CHECK_TRUE(sip::decode_message(bad_type, bad) == sip::DecodeStatus::BadMessageType);

    // --- 空负载 ---
    const auto wire_empty = bytes_of({0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08,
                                      0x00, 0x03, 0x00, 0x04, 0x01, 0x00, 0x02, 0x00});
    sip::Message me;
    CHECK_TRUE(sip::decode_message(wire_empty, me) == sip::DecodeStatus::Ok);
    CHECK_EQ(me.payload.size(), static_cast<std::size_t>(0));
    CHECK_TRUE(me.header.message_type == sip::MessageType::Notification);

    // --- 失败时不修改 out ---
    sip::Message untouched;
    untouched.header.message_id = sip::MessageId{0xAAAA, 0xBBBB};
    untouched.payload = bytes_of({0x01});
    sip::decode_message(bad_len, untouched);
    CHECK_EQ(untouched.header.message_id.service, 0xAAAA);
    CHECK_EQ(untouched.payload.size(), static_cast<std::size_t>(1));

    // --- to_string 不为空 ---
    CHECK_TRUE(std::strcmp(sip::to_string(sip::DecodeStatus::Ok), "TODO") != 0);
    CHECK_TRUE(std::strcmp(sip::to_string(sip::DecodeStatus::TooShort), "TODO") != 0);
    CHECK_TRUE(std::strcmp(sip::to_string(sip::DecodeStatus::BadLength), "TODO") != 0);

    check::end("decode_message");
}

// ===========================================================================
//  PayloadWriter：字节布局
// ===========================================================================

void test_writer() {
    if (!check::selected("writer")) {
        return;
    }
    check::begin("writer");

    {
        sip::PayloadWriter w;
        w.u8(0x12);
        CHECK_EQ(w.size(), static_cast<std::size_t>(1));
        CHECK_EQ(hex(w.data()), std::string("12"));
    }
    {
        // 0x1234 -> 12 34（大端，不是 34 12）
        sip::PayloadWriter w;
        w.u16(0x1234);
        CHECK_EQ(hex(w.data()), std::string("12 34"));
        CHECK_EQ(w.size(), static_cast<std::size_t>(2));
    }
    {
        sip::PayloadWriter w;
        w.u32(0xDEADBEEF);
        CHECK_EQ(hex(w.data()), std::string("DE AD BE EF"));
    }
    {
        sip::PayloadWriter w;
        w.i32(-1);
        CHECK_EQ(hex(w.data()), std::string("FF FF FF FF"));
    }
    {
        sip::PayloadWriter w;
        w.i32(-2);
        CHECK_EQ(hex(w.data()), std::string("FF FF FF FE"));
    }
    {
        // 1.0f = 0x3F800000
        sip::PayloadWriter w;
        w.f32(1.0f);
        CHECK_EQ(hex(w.data()), std::string("3F 80 00 00"));
    }
    {
        // 1.0 双精度 = 0x3FF0000000000000
        sip::PayloadWriter w;
        w.f64(1.0);
        CHECK_EQ(hex(w.data()), std::string("3F F0 00 00 00 00 00 00"));
    }
    {
        // "abc" -> 长度 4（含 '\0'）+ 61 62 63 00
        sip::PayloadWriter w;
        w.string("abc");
        CHECK_EQ(hex(w.data()), std::string("00 00 00 04 61 62 63 00"));
    }
    {
        // 空串 -> 长度 1 + 00
        sip::PayloadWriter w;
        w.string("");
        CHECK_EQ(hex(w.data()), std::string("00 00 00 01 00"));
    }
    {
        // 原始字节
        sip::PayloadWriter w;
        w.bytes("AB", 2);
        CHECK_EQ(hex(w.data()), std::string("41 42"));
    }
    {
        // 链式 + clear
        sip::PayloadWriter w;
        w.u8(0x01).u16(0x0203).u32(0x04050607);
        CHECK_EQ(hex(w.data()), std::string("01 02 03 04 05 06 07"));
        w.clear();
        CHECK_EQ(w.size(), static_cast<std::size_t>(0));
    }

    check::end("writer");
}

// ===========================================================================
//  PayloadReader：越界必须失败
// ===========================================================================

void test_reader() {
    if (!check::selected("reader")) {
        return;
    }
    check::begin("reader");

    const auto buf = bytes_of({0x12, 0x34, 0xDE, 0xAD, 0xBE, 0xEF});
    {
        // 1 + 2 + 4 = 7 字节，单独用一个缓冲区
        const auto seq = bytes_of({0x12, 0x34, 0xDE, 0xAD, 0xBE, 0xEF, 0x99});
        sip::PayloadReader r(seq);
        CHECK_EQ(r.remaining(), static_cast<std::size_t>(7));
        std::uint8_t a = 0;
        CHECK_TRUE(r.u8(a));
        CHECK_EQ(static_cast<unsigned>(a), 0x12u);
        std::uint16_t b = 0;
        CHECK_TRUE(r.u16(b));
        CHECK_EQ(static_cast<unsigned>(b), 0x34DEu);
        std::uint32_t c = 0;
        CHECK_TRUE(r.u32(c));
        CHECK_EQ(c, 0xADBEEF99u);
        CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));
        CHECK_TRUE(r.ok());
    }
    {
        // 剩余 2 字节读 u32 必须失败
        sip::PayloadReader r(buf.data(), 2);
        std::uint32_t v = 0;
        CHECK_FALSE(r.u32(v));
        CHECK_FALSE(r.ok());
        // 失败后后续读也失败
        std::uint8_t x = 0;
        CHECK_FALSE(r.u8(x));
    }
    {
        // 剩余 1 字节读 u16 失败
        sip::PayloadReader r(buf.data(), 1);
        std::uint16_t v = 0;
        CHECK_FALSE(r.u16(v));
        CHECK_FALSE(r.ok());
    }
    {
        // 空缓冲区读 u8 失败
        sip::PayloadReader r(static_cast<const std::uint8_t*>(nullptr), 0);
        std::uint8_t v = 0;
        CHECK_FALSE(r.u8(v));
        CHECK_FALSE(r.ok());
        CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));
    }
    {
        // i32 -1
        const auto neg = bytes_of({0xFF, 0xFF, 0xFF, 0xFF});
        sip::PayloadReader r(neg);
        std::int32_t v = 0;
        CHECK_TRUE(r.i32(v));
        CHECK_EQ(v, -1);
    }
    {
        // f32 1.0f
        const auto one = bytes_of({0x3F, 0x80, 0x00, 0x00});
        sip::PayloadReader r(one);
        float v = 0.0f;
        CHECK_TRUE(r.f32(v));
        CHECK_NEAR(v, 1.0, 1e-6);
    }
    {
        // f64 1.0
        const auto one = bytes_of({0x3F, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
        sip::PayloadReader r(one);
        double v = 0.0;
        CHECK_TRUE(r.f64(v));
        CHECK_NEAR(v, 1.0, 1e-12);
    }
    {
        // 字符串 "abc"
        sip::PayloadWriter w;
        w.string("abc");
        sip::PayloadReader r(w.data());
        std::string s;
        CHECK_TRUE(r.string(s));
        CHECK_EQ(s, std::string("abc"));
        CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));
    }
    {
        // 空串
        sip::PayloadWriter w;
        w.string("");
        sip::PayloadReader r(w.data());
        std::string s = "xxx";
        CHECK_TRUE(r.string(s));
        CHECK_EQ(s, std::string(""));
    }
    {
        // 字符串长度超出剩余 -> 失败
        const auto bad = bytes_of({0x00, 0x00, 0x00, 0x10, 0x61});
        sip::PayloadReader r(bad);
        std::string s;
        CHECK_FALSE(r.string(s));
        CHECK_FALSE(r.ok());
    }
    {
        // 字符串长度为 0 -> 失败
        const auto zero = bytes_of({0x00, 0x00, 0x00, 0x00});
        sip::PayloadReader r(zero);
        std::string s;
        CHECK_FALSE(r.string(s));
        CHECK_FALSE(r.ok());
    }
    {
        // bytes / skip
        sip::PayloadReader r(buf);
        std::uint8_t out[2] = {0, 0};
        CHECK_TRUE(r.bytes(out, 2));
        CHECK_EQ(out[0], static_cast<std::uint8_t>(0x12));
        CHECK_EQ(out[1], static_cast<std::uint8_t>(0x34));
        CHECK_TRUE(r.skip(2));
        CHECK_EQ(r.position(), static_cast<std::size_t>(4));
        CHECK_TRUE(r.skip(2));
        CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));
        CHECK_FALSE(r.skip(1));
        CHECK_FALSE(r.ok());
    }

    check::end("reader");
}

// ===========================================================================
//  往返：写进去的读出来必须一致
// ===========================================================================

void test_roundtrip() {
    if (!check::selected("roundtrip")) {
        return;
    }
    check::begin("roundtrip");

    sip::PayloadWriter w;
    w.u8(0xFF)
        .u16(0x1234)
        .u32(0xDEADBEEF)
        .i32(-123456)
        .f32(3.5f)
        .f64(-2.25)
        .string("Hello, SOME/IP!")
        .u8(0x00);

    sip::PayloadReader r(w.data());
    std::uint8_t a = 0;
    std::uint16_t b = 0;
    std::uint32_t c = 0;
    std::int32_t d = 0;
    float e = 0.0f;
    double f = 0.0;
    std::string g;
    std::uint8_t h = 0xFF;

    CHECK_TRUE(r.u8(a));
    CHECK_TRUE(r.u16(b));
    CHECK_TRUE(r.u32(c));
    CHECK_TRUE(r.i32(d));
    CHECK_TRUE(r.f32(e));
    CHECK_TRUE(r.f64(f));
    CHECK_TRUE(r.string(g));
    CHECK_TRUE(r.u8(h));
    CHECK_TRUE(r.ok());

    CHECK_EQ(a, static_cast<std::uint8_t>(0xFF));
    CHECK_EQ(b, static_cast<std::uint16_t>(0x1234));
    CHECK_EQ(c, 0xDEADBEEFu);
    CHECK_EQ(d, -123456);
    CHECK_NEAR(e, 3.5, 1e-6);
    CHECK_NEAR(f, -2.25, 1e-12);
    CHECK_EQ(g, std::string("Hello, SOME/IP!"));
    CHECK_EQ(h, static_cast<std::uint8_t>(0x00));
    CHECK_EQ(r.remaining(), static_cast<std::size_t>(0));

    // 整报文往返
    sip::Message m;
    m.header.message_id = sip::MessageId{0x0102, 0x0304};
    m.header.request_id = sip::RequestId{0x0506, 0x0708};
    m.header.interface_version = 0x02;
    m.header.message_type = sip::MessageType::Notification;
    m.header.return_code = sip::ReturnCode::Ok;
    m.payload = w.data();

    const auto wire = sip::encode_message(m);
    sip::Message back;
    CHECK_TRUE(sip::decode_message(wire, back) == sip::DecodeStatus::Ok);
    CHECK_TRUE(back.header.message_id == m.header.message_id);
    CHECK_TRUE(back.header.request_id == m.header.request_id);
    CHECK_TRUE(back.header.message_type == m.header.message_type);
    CHECK_EQ(back.payload.size(), m.payload.size());
    CHECK_EQ(hex(back.payload), hex(m.payload));

    check::end("roundtrip");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_ids();
    test_enums();
    test_encode_header();
    test_decode_header();
    test_encode_message();
    test_decode_message();
    test_writer();
    test_reader();
    test_roundtrip();

    return check::summary();
}