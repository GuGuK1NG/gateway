// SOME/IP-SD 解析测试（M3.2.6b）
//
// 运行：
//   ~/build/debug/tests/test_someip_sd
//   ~/build/debug/tests/test_someip_sd eventgroup_entry   # 只跑名字含该子串的用例
//
// 对应验收：docs/M3.2.6_协议层返工讨论.md §1 的 A9–A18、A32–A36
//
// 金标 fixture 是**位域测试帧**（Reserved 非 0、entry 引用 option 但 Options 为空），
// 用来钉住偏移、大端序、字段释义三件事；它们不是"完整合法 SD 报文"，
// 不能拿去做 Wireshark 对端验证（严格合法帧见 test_options_region）。

#include "check.h"
#include "gateway/someip/sd.h"

#include <cstdint>
#include <initializer_list>
#include <vector>

namespace {

namespace sip = gateway::someip;

std::vector<std::uint8_t> hex_of(std::initializer_list<unsigned> init) {
    std::vector<std::uint8_t> v;
    v.reserve(init.size());
    for (unsigned x : init) {
        v.push_back(static_cast<std::uint8_t>(x));
    }
    return v;
}

// ---------------------------------------------------------------------------
//  金标报文
// ---------------------------------------------------------------------------
//
//  Eventgroup Entry（0x06），单 entry：
//    flags=0x80(reboot) | reserved | entries_len=16 | entry | options_len=0
//    entry: 06 00 01 12 | 12 34 00 01 | 03 00 AB CD | F0 3C 00 07
//           type=06 idx1=0 idx2=1 opt1=1 opt2=2
//           service=0x1234 instance=0x0001 major=3 ttl=0xABCD
//           counter=entry[13]&0x0F=0x0C eventgroup=0x0007
//
const std::vector<std::uint8_t> kGoldenEventgroup = hex_of({
    0x80, 0x00, 0x00, 0x00,   // Flags=0x80, Reserved=0
    0x00, 0x00, 0x00, 0x10,   // Entries Length = 16（大端）
    0x06, 0x00, 0x01, 0x12,   // Type=0x06, Idx1=0, Idx2=1, Opt1=1, Opt2=2
    0x12, 0x34, 0x00, 0x01,   // Service=0x1234, Instance=0x0001
    0x03, 0x00, 0xAB, 0xCD,   // Major=3, TTL=0x00ABCD
    0xF0, 0x3C, 0x00, 0x07,   // Reserved=0xF03, Counter=0x0C, Eventgroup=0x0007
    0x00, 0x00, 0x00, 0x00,   // Options Length = 0
});

//  FindService Entry（0x00），允许通配 instance=0xFFFF / major=0xFF，
//  12..15 是 Minor Version。
const std::vector<std::uint8_t> kGoldenFindService = hex_of({
    0x80, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x10,   // Type=0x00, Idx1=0, Idx2=0, Opt1=1, Opt2=0
    0x12, 0x34, 0xFF, 0xFF,   // Service=0x1234, Instance=0xFFFF（FindService 合法）
    0xFF, 0x00, 0xAB, 0xCD,   // Major=0xFF（FindService 合法）, TTL=0x00ABCD
    0x00, 0x01, 0x02, 0x03,   // Minor Version = 0x00010203
    0x00, 0x00, 0x00, 0x00,
});

//  OfferService Entry（0x01），instance 必须是具体值
const std::vector<std::uint8_t> kGoldenOfferService = hex_of({
    0x80, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10,
    0x01, 0x00, 0x00, 0x10,   // Type=0x01, Opt1=1, Opt2=0
    0x12, 0x34, 0x00, 0x01,   // Service=0x1234, Instance=0x0001
    0x03, 0x00, 0xAB, 0xCD,
    0x00, 0x01, 0x02, 0x03,   // Minor Version = 0x00010203
    0x00, 0x00, 0x00, 0x00,
});

// ===========================================================================
//  常量与类型判定（A9）
// ===========================================================================

void test_constants() {
    if (!check::selected("constants")) {
        return;
    }
    check::begin("constants");

    CHECK_EQ(sip::kSdServiceId, 0xFFFF);
    CHECK_EQ(sip::kSdMethodId, 0x8100);
    CHECK_EQ(sip::kSdMessageId.service, 0xFFFF);
    CHECK_EQ(sip::kSdMessageId.member, 0x8100);
    CHECK_EQ(sip::kSdMessageId.value(), 0xFFFF8100u);
    CHECK_TRUE(sip::kSdMessageType == sip::MessageType::Notification);
    CHECK_EQ(sip::kSdUdpPort, 30490);

    CHECK_EQ(sip::kSdEntryFindService, 0x00);
    CHECK_EQ(sip::kSdEntryOfferService, 0x01);
    CHECK_EQ(sip::kSdEntrySubscribeEventgroup, 0x06);
    CHECK_EQ(sip::kSdEntrySubscribeEventgroupAck, 0x07);
    CHECK_EQ(sip::kSdTtlInfinite, 0xFFFFFFu);
    CHECK_EQ(static_cast<unsigned>(sip::kSdFlagReboot), 0x80u);

    // 类型判定
    CHECK_TRUE(sip::is_service_entry(0x00));
    CHECK_TRUE(sip::is_service_entry(0x01));
    CHECK_FALSE(sip::is_service_entry(0x06));
    CHECK_TRUE(sip::is_eventgroup_entry(0x06));
    CHECK_TRUE(sip::is_eventgroup_entry(0x07));
    CHECK_FALSE(sip::is_eventgroup_entry(0x00));
    CHECK_FALSE(sip::is_eventgroup_entry(0x02));

    check::end("constants");
}

// ===========================================================================
//  Eventgroup Entry 金标（A10）
// ===========================================================================

void test_eventgroup_entry() {
    if (!check::selected("eventgroup_entry")) {
        return;
    }
    check::begin("eventgroup_entry");

    const auto r = sip::parse_sd_payload(kGoldenEventgroup);

    CHECK_TRUE(r.status == sip::SdStatus::Ok);

    // payload 头部
    CHECK_EQ(static_cast<unsigned>(r.flags), 0x80u);
    CHECK_TRUE((r.flags & sip::kSdFlagReboot) != 0);
    CHECK_EQ(r.options_offset, static_cast<std::size_t>(28));   // 12 + 16（Options 内容起点）
    CHECK_EQ(r.options_length, static_cast<std::size_t>(0));

    CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
    if (r.entries.size() != 1) {
        check::end("eventgroup_entry");
        return;
    }
    const auto &e = r.entries[0];

    CHECK_EQ(static_cast<unsigned>(e.type), 0x06u);
    CHECK_EQ(static_cast<unsigned>(e.index_first_option_run), 0u);
    CHECK_EQ(static_cast<unsigned>(e.index_second_option_run), 1u);
    // entry[3] = 0x12 -> 高 4 位 1、低 4 位 2
    CHECK_EQ(static_cast<unsigned>(e.number_of_options_1), 1u);
    CHECK_EQ(static_cast<unsigned>(e.number_of_options_2), 2u);
    CHECK_EQ(e.service, 0x1234);
    CHECK_EQ(e.instance, 0x0001);
    CHECK_EQ(static_cast<unsigned>(e.major_version), 3u);
    CHECK_EQ(e.ttl, 0x00ABCDu);

    // 最容易错的：Counter 在 entry[13] 的低 4 位
    CHECK_EQ(static_cast<unsigned>(e.counter), 0x0Cu);
    CHECK_TRUE(e.counter != 0xF0u);
    CHECK_TRUE(e.counter != 0x3Cu);

    CHECK_EQ(e.eventgroup, 0x0007);
    CHECK_EQ(e.minor_version, 0u);   // Eventgroup Entry 没有 Minor Version

    // Eventgroup ID 在 payload 偏移 22
    CHECK_EQ(static_cast<unsigned>(kGoldenEventgroup[22]), 0x00u);
    CHECK_EQ(static_cast<unsigned>(kGoldenEventgroup[23]), 0x07u);

    CHECK_FALSE(sip::sd_is_stop(e));   // TTL 非 0

    check::end("eventgroup_entry");
}

// ===========================================================================
//  Service Entry 金标（A11）
// ===========================================================================

void test_service_entry() {
    if (!check::selected("service_entry")) {
        return;
    }
    check::begin("service_entry");

    // ---- FindService：允许通配，12..15 是 Minor Version ----
    {
        const auto r = sip::parse_sd_payload(kGoldenFindService);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
        if (r.entries.size() == 1) {
            const auto &e = r.entries[0];
            CHECK_EQ(static_cast<unsigned>(e.type), 0x00u);
            CHECK_EQ(e.service, 0x1234);
            CHECK_EQ(e.instance, 0xFFFF);              // FindService 的通配合法
            CHECK_EQ(static_cast<unsigned>(e.major_version), 0xFFu);
            CHECK_EQ(e.ttl, 0x00ABCDu);
            CHECK_EQ(e.minor_version, 0x00010203u);    // 不是 counter/eventgroup
            // Service Entry 的专用字段必须为 0
            CHECK_EQ(static_cast<unsigned>(e.counter), 0u);
            CHECK_EQ(e.eventgroup, 0u);
        }
    }

    // ---- OfferService：instance 具体值 ----
    {
        const auto r = sip::parse_sd_payload(kGoldenOfferService);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
        if (r.entries.size() == 1) {
            const auto &e = r.entries[0];
            CHECK_EQ(static_cast<unsigned>(e.type), 0x01u);
            CHECK_EQ(e.instance, 0x0001);
            CHECK_EQ(e.minor_version, 0x00010203u);
            CHECK_EQ(static_cast<unsigned>(e.counter), 0u);
            CHECK_EQ(e.eventgroup, 0u);
        }
    }

    // 证明 12..15 确实按 uint32 读，而不是拆成两个 uint16
    CHECK_EQ(sip::is_service_entry(0x00), true);
    CHECK_EQ(sip::is_eventgroup_entry(0x00), false);

    check::end("service_entry");
}

// ===========================================================================
//  多 entry（A12、A33 混合类型）
// ===========================================================================

void test_multi_entry() {
    if (!check::selected("multi_entry")) {
        return;
    }
    check::begin("multi_entry");

    // 一条报文里：OfferService + SubscribeEventgroup（混合类型）
    const auto payload = hex_of({
        0x80, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x20,   // Entries Length = 32（两条）
        // entry[0] OfferService
        0x01, 0x00, 0x00, 0x10,
        0x12, 0x34, 0x00, 0x01,
        0x03, 0x00, 0xAB, 0xCD,
        0x00, 0x01, 0x02, 0x03,
        // entry[1] SubscribeEventgroup
        0x06, 0x00, 0x01, 0x12,
        0x12, 0x34, 0x00, 0x01,
        0x03, 0x00, 0xAB, 0xCD,
        0xF0, 0x3C, 0x00, 0x07,
        0x00, 0x00, 0x00, 0x00,   // Options Length = 0
    });

    const auto r = sip::parse_sd_payload(payload);
    CHECK_TRUE(r.status == sip::SdStatus::Ok);
    CHECK_EQ(r.entries.size(), static_cast<std::size_t>(2));
    CHECK_EQ(r.options_offset, static_cast<std::size_t>(44));   // 12 + 32

    if (r.entries.size() == 2) {
        // 第 0 条是 Offer：走 Minor Version
        CHECK_EQ(static_cast<unsigned>(r.entries[0].type), 0x01u);
        CHECK_EQ(r.entries[0].minor_version, 0x00010203u);
        CHECK_EQ(r.entries[0].eventgroup, 0u);

        // 第 1 条是 Subscribe：走 Counter / Eventgroup
        CHECK_EQ(static_cast<unsigned>(r.entries[1].type), 0x06u);
        CHECK_EQ(static_cast<unsigned>(r.entries[1].counter), 0x0Cu);
        CHECK_EQ(r.entries[1].eventgroup, 0x0007);
        CHECK_EQ(r.entries[1].minor_version, 0u);   // 不能被上一条的 Minor 污染
    }

    check::end("multi_entry");
}

// ===========================================================================
//  空 entries（A15）
// ===========================================================================

void test_empty_entries() {
    if (!check::selected("empty_entries")) {
        return;
    }
    check::begin("empty_entries");

    const auto payload = hex_of({
        0x00, 0x00, 0x00, 0x00,   // Flags / Reserved
        0x00, 0x00, 0x00, 0x00,   // Entries Length = 0
        0x00, 0x00, 0x00, 0x00,   // Options Length = 0
    });

    const auto r = sip::parse_sd_payload(payload);
    CHECK_TRUE(r.status == sip::SdStatus::Ok);
    CHECK_EQ(r.entries.size(), static_cast<std::size_t>(0));
    CHECK_EQ(r.options_offset, static_cast<std::size_t>(12));   // 12 + 0
    CHECK_EQ(r.options_length, static_cast<std::size_t>(0));
    CHECK_EQ(static_cast<unsigned>(r.flags), 0u);

    check::end("empty_entries");
}

// ===========================================================================
//  错误分类（A14、A32）
// ===========================================================================

void test_errors() {
    if (!check::selected("errors")) {
        return;
    }
    check::begin("errors");

    // ---- TooShort：payload < 8 ----
    {
        const auto r = sip::parse_sd_payload(hex_of({0x00}));
        CHECK_TRUE(r.status == sip::SdStatus::TooShort);
        CHECK_TRUE(r.entries.empty());
        CHECK_EQ(static_cast<unsigned>(r.flags), 0u);
        CHECK_EQ(r.options_offset, static_cast<std::size_t>(0));
        CHECK_EQ(r.options_length, static_cast<std::size_t>(0));
    }
    {
        // 正好 7 字节
        const auto r = sip::parse_sd_payload(hex_of({0, 0, 0, 0, 0, 0, 0}));
        CHECK_TRUE(r.status == sip::SdStatus::TooShort);
    }

    // ---- BadEntriesLength：N 不是 16 的倍数 ----
    {
        const auto r = sip::parse_sd_payload(hex_of({
            0x80, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x0F,   // 15，不是 16 的倍数
            0x00, 0x00, 0x00, 0x00,
        }));
        CHECK_TRUE(r.status == sip::SdStatus::BadEntriesLength);
    }

    // ---- A16：N = 0xFFFFFFFF 不崩溃，被 ② 拦住 ----
    {
        const auto r = sip::parse_sd_payload(hex_of({
            0x80, 0x00, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0xFF,
            0x00, 0x00, 0x00, 0x00,
        }));
        CHECK_TRUE(r.status == sip::SdStatus::BadEntriesLength);
    }

    // ---- Truncated：entries 齐全，但 Options Length 字段只剩 3 字节 ----
    {
        auto payload = kGoldenEventgroup;
        payload.resize(payload.size() - 1);   // 28 -> 27
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Truncated);
    }

    // ---- Truncated：N 合法但条目本身不完整 ----
    {
        const auto r = sip::parse_sd_payload(hex_of({
            0x80, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x10,   // 声称 16 字节
            0x06, 0x00, 0x01, 0x12,   // 只给了 8 字节
        }));
        CHECK_TRUE(r.status == sip::SdStatus::Truncated);
    }

    // ---- BadOptionsLength：合法报文多一个字节 ----
    {
        auto payload = kGoldenEventgroup;
        payload.push_back(0x00);   // 29 字节，但 8+16+4+0 = 28
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::BadOptionsLength);
    }

    // ---- BadOptionsLength：Options Length 声明 1，实际 0 ----
    {
        auto payload = kGoldenEventgroup;
        payload[27] = 0x01;   // options_len 低字节改为 1
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::BadOptionsLength);
    }

    check::end("errors");
}

// ===========================================================================
//  未知 entry 类型（A17、A36）
// ===========================================================================

void test_unknown_type() {
    if (!check::selected("unknown_type")) {
        return;
    }
    check::begin("unknown_type");

    const std::uint8_t unknown_types[] = {0x02, 0x03, 0x05, 0xFF};

    for (const auto type : unknown_types) {
        auto payload = kGoldenEventgroup;
        payload[8] = type;   // entry[0] = Type

        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
        if (r.entries.size() == 1) {
            const auto &e = r.entries[0];
            CHECK_EQ(static_cast<unsigned>(e.type), static_cast<unsigned>(type));
            // 未知类型不解释后 4 字节
            CHECK_EQ(e.minor_version, 0u);
            CHECK_EQ(static_cast<unsigned>(e.counter), 0u);
            CHECK_EQ(e.eventgroup, 0u);
            // 前 12 字节仍然照常解析
            CHECK_EQ(e.service, 0x1234);
            CHECK_EQ(static_cast<unsigned>(e.major_version), 3u);
        }
    }

    check::end("unknown_type");
}

// ===========================================================================
//  TTL 语义（A34：只解析，不动作）
// ===========================================================================

void test_ttl() {
    if (!check::selected("ttl")) {
        return;
    }
    check::begin("ttl");

    // 统一用显式构造，避免下标混乱：
    // entry 从 payload[8] 开始，TTL 在 entry[9..11] = payload[17..19]
    const auto build = [](std::uint8_t type, unsigned ttl_hi, unsigned ttl_mid,
                          unsigned ttl_lo) {
        return hex_of({
            0x80, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x10,
            type, 0x00, 0x01, 0x12,
            0x12, 0x34, 0x00, 0x01,
            0x03, ttl_hi, ttl_mid, ttl_lo,
            0xF0, 0x3C, 0x00, 0x07,
            0x00, 0x00, 0x00, 0x00,
        });
    };

    // 0x06 + TTL=0 -> StopSubscribe
    {
        const auto r = sip::parse_sd_payload(build(0x06, 0x00, 0x00, 0x00));
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(static_cast<unsigned>(r.entries[0].type), 0x06u);
            CHECK_EQ(r.entries[0].ttl, 0u);
            CHECK_TRUE(sip::sd_is_stop(r.entries[0]));
        }
    }

    // 0x01 + TTL=0 -> StopOfferService
    {
        auto payload = build(0x01, 0x00, 0x00, 0x00);
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(static_cast<unsigned>(r.entries[0].type), 0x01u);
            CHECK_TRUE(sip::sd_is_stop(r.entries[0]));
        }
    }

    // 0x07 + TTL=0 -> SubscribeEventgroupNack
    {
        const auto r = sip::parse_sd_payload(build(0x07, 0x00, 0x00, 0x00));
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(static_cast<unsigned>(r.entries[0].type), 0x07u);
            CHECK_TRUE(sip::sd_is_stop(r.entries[0]));
        }
    }

    // 永久 TTL
    {
        const auto r = sip::parse_sd_payload(build(0x06, 0xFF, 0xFF, 0xFF));
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(r.entries[0].ttl, 0xFFFFFFu);
            CHECK_TRUE(r.entries[0].ttl == sip::kSdTtlInfinite);
            CHECK_FALSE(sip::sd_is_stop(r.entries[0]));
        }
    }

    // 普通 TTL 原样保留
    {
        const auto r = sip::parse_sd_payload(build(0x06, 0x00, 0x12, 0x34));
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(r.entries[0].ttl, 0x001234u);
        }
    }

    check::end("ttl");
}

// ===========================================================================
//  回归：v1 的旧布局必须失败（A18、A13）
// ===========================================================================

void test_legacy_layout_rejected() {
    if (!check::selected("legacy")) {
        return;
    }
    check::begin("legacy");

    // v1 把"偏移 0..1 当 Eventgroup ID"的玩具报文
    {
        const auto r = sip::parse_sd_payload(hex_of({0x00, 0x01, 0xFF, 0xFF, 0xFF, 0x00}));
        CHECK_TRUE(r.status == sip::SdStatus::TooShort);
    }

    // 反向验证：旧读法（payload 偏移 0 起的 uint16）在金标上会得到 0x8000，
    // 而不是正确的 0x0007。这条证明"跳过 Flags+Reserved"真的生效了。
    {
        const unsigned old_read = (static_cast<unsigned>(kGoldenEventgroup[0]) << 8) |
                                  static_cast<unsigned>(kGoldenEventgroup[1]);
        CHECK_EQ(old_read, 0x8000u);

        const auto r = sip::parse_sd_payload(kGoldenEventgroup);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(r.entries[0].eventgroup, 0x0007);
            CHECK_TRUE(r.entries[0].eventgroup != old_read);
        }
    }

    // 大端序：entries_len 字节是 00 00 00 10，读成 16 而不是 0x10000000
    {
        const unsigned be = (static_cast<unsigned>(kGoldenEventgroup[4]) << 24) |
                            (static_cast<unsigned>(kGoldenEventgroup[5]) << 16) |
                            (static_cast<unsigned>(kGoldenEventgroup[6]) << 8) |
                            static_cast<unsigned>(kGoldenEventgroup[7]);
        CHECK_EQ(be, 16u);

        const auto r = sip::parse_sd_payload(kGoldenEventgroup);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
        CHECK_EQ(r.options_offset, static_cast<std::size_t>(28));
    }

    check::end("legacy");
}


// ===========================================================================
//  Options 区间语义（回归：options_offset 必须是 Options 内容起点 12+N）
// ===========================================================================

void test_options_region() {
    if (!check::selected("options_region")) {
        return;
    }
    check::begin("options_region");

    // ---- N=16, M=4：严格合法的带 Options 帧 ----
    {
        const auto payload = hex_of({
            0x80, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x10,
            0x06, 0x00, 0x00, 0x00,   // #opt1=0 #opt2=0：本帧不引用 option
            0x12, 0x34, 0x00, 0x01,
            0x03, 0x00, 0xAB, 0xCD,
            0x00, 0x0C, 0x00, 0x07,   // Reserved=0, Counter=0xC, Eventgroup=0x0007
            0x00, 0x00, 0x00, 0x04,   // Options Length = 4
            0xDE, 0xAD, 0xBE, 0xEF,   // Options 内容
        });
        CHECK_EQ(payload.size(), static_cast<std::size_t>(32));

        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.options_offset, static_cast<std::size_t>(28));   // 12 + 16
        CHECK_EQ(r.options_length, static_cast<std::size_t>(4));
        CHECK_EQ(r.options_offset + r.options_length, payload.size());
        // 按 options_offset 读到的第一个字节，必须是 Options 内容的第一个字节
        CHECK_EQ(static_cast<unsigned>(payload[r.options_offset]), 0xDEu);
    }

    // ---- N=0, M=4：有 Options 但没有 entries ----
    {
        const auto payload = hex_of({
            0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x04,
            0x01, 0x02, 0x03, 0x04,
        });
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(0));
        CHECK_EQ(r.options_offset, static_cast<std::size_t>(12));   // 12 + 0
        CHECK_EQ(r.options_length, static_cast<std::size_t>(4));
        CHECK_EQ(static_cast<unsigned>(payload[r.options_offset]), 0x01u);
    }

    check::end("options_region");
}

// ===========================================================================
//  四类失败的输出契约（A35 扩展到全部错误路径）
// ===========================================================================

void test_failure_output() {
    if (!check::selected("failure_output")) {
        return;
    }
    check::begin("failure_output");

    const auto check_failure = [](const sip::SdParseResult &r, sip::SdStatus expected) {
        CHECK_TRUE(r.status == expected);
        CHECK_TRUE(r.entries.empty());
        CHECK_EQ(static_cast<unsigned>(r.flags), 0u);
        CHECK_EQ(r.options_offset, static_cast<std::size_t>(0));
        CHECK_EQ(r.options_length, static_cast<std::size_t>(0));
    };

    // TooShort
    check_failure(sip::parse_sd_payload(hex_of({0x00, 0x00, 0x00})),
                  sip::SdStatus::TooShort);

    // BadEntriesLength
    check_failure(sip::parse_sd_payload(hex_of({
                      0x80, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x0F,
                      0x00, 0x00, 0x00, 0x00,
                  })),
                  sip::SdStatus::BadEntriesLength);

    // Truncated
    check_failure(sip::parse_sd_payload(hex_of({
                      0x80, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x10,
                      0x06, 0x00, 0x01, 0x12,
                  })),
                  sip::SdStatus::Truncated);

    // BadOptionsLength
    {
        auto payload = kGoldenEventgroup;
        payload.push_back(0x00);
        check_failure(sip::parse_sd_payload(payload), sip::SdStatus::BadOptionsLength);
    }

    check::end("failure_output");
}

// ===========================================================================
//  边界：payload 只有 8..11 字节、N 超大
// ===========================================================================

void test_boundaries() {
    if (!check::selected("boundaries")) {
        return;
    }
    check::begin("boundaries");

    // 8..11 字节：够读 N，不够读 Options Length
    for (std::size_t len = 8; len <= 11; ++len) {
        std::vector<std::uint8_t> payload(len, 0x00);
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Truncated);
    }

    // N = 0xFFFFFFF0（16 的倍数但极大）-> 必须被拦住，不崩溃
    {
        const auto r = sip::parse_sd_payload(hex_of({
            0x80, 0x00, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0xF0,
            0x00, 0x00, 0x00, 0x00,
        }));
        CHECK_TRUE(r.status == sip::SdStatus::Truncated);
    }

    // Reserved 字节非 0：不校验，仍然 Ok（CPSWS 7.5：接收时忽略所有 Reserved）
    {
        auto payload = kGoldenEventgroup;
        payload[1] = 0xFF;
        payload[2] = 0xAA;
        payload[3] = 0x55;
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
    }

    check::end("boundaries");
}

// ===========================================================================
//  截断扫描：金标的每个前缀都不能崩溃，且截断时必须报错
// ===========================================================================

void test_truncation_sweep() {
    if (!check::selected("truncation_sweep")) {
        return;
    }
    check::begin("truncation_sweep");

    const std::size_t full = kGoldenEventgroup.size();   // 28
    for (std::size_t len = 0; len < full; ++len) {
        const std::vector<std::uint8_t> payload(kGoldenEventgroup.begin(),
                                                kGoldenEventgroup.begin() +
                                                    static_cast<std::ptrdiff_t>(len));
        const auto r = sip::parse_sd_payload(payload);
        // 截断帧一律不能返回 Ok
        CHECK_TRUE(r.status != sip::SdStatus::Ok);
        CHECK_TRUE(r.entries.empty());
    }

    // 完整帧才是 Ok
    {
        const auto r = sip::parse_sd_payload(kGoldenEventgroup);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        CHECK_EQ(r.entries.size(), static_cast<std::size_t>(1));
    }

    check::end("truncation_sweep");
}

// ===========================================================================
//  entry[3] 的 4 位拆分极值
// ===========================================================================

void test_bitfields() {
    if (!check::selected("bitfields")) {
        return;
    }
    check::begin("bitfields");

    struct Case {
        unsigned packed;
        unsigned opt1;
        unsigned opt2;
    };
    const Case cases[] = {
        {0x00, 0, 0},   {0x0F, 0, 15},  {0xF0, 15, 0},
        {0xFF, 15, 15}, {0x12, 1, 2},
    };

    for (const auto &c : cases) {
        auto payload = kGoldenEventgroup;
        payload[8 + 3] = static_cast<std::uint8_t>(c.packed);
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(static_cast<unsigned>(r.entries[0].number_of_options_1), c.opt1);
            CHECK_EQ(static_cast<unsigned>(r.entries[0].number_of_options_2), c.opt2);
        }
    }

    // Service 金标也要断言 opt 拆分
    {
        const auto r = sip::parse_sd_payload(kGoldenFindService);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(static_cast<unsigned>(r.entries[0].number_of_options_1), 1u);
            CHECK_EQ(static_cast<unsigned>(r.entries[0].number_of_options_2), 0u);
        }
    }

    check::end("bitfields");
}

// ===========================================================================
//  sd_is_stop：FindService 的 TTL 无意义
// ===========================================================================

void test_find_service_ttl() {
    if (!check::selected("find_service_ttl")) {
        return;
    }
    check::begin("find_service_ttl");

    // FindService + TTL=0：不能判定为"停止"
    {
        const auto payload = hex_of({
            0x80, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x10,
            0x00, 0x00, 0x00, 0x10,
            0x12, 0x34, 0xFF, 0xFF,
            0xFF, 0x00, 0x00, 0x00,   // TTL = 0
            0x00, 0x01, 0x02, 0x03,
            0x00, 0x00, 0x00, 0x00,
        });
        const auto r = sip::parse_sd_payload(payload);
        CHECK_TRUE(r.status == sip::SdStatus::Ok);
        if (r.entries.size() == 1) {
            CHECK_EQ(r.entries[0].ttl, 0u);
            CHECK_FALSE(sip::sd_is_stop(r.entries[0]));   // FindService 的 TTL 被忽略
        }
    }

    // 对照：OfferService + TTL=0 才是"停止"
    {
        auto entry = sip::SdEntry{};
        entry.type = sip::kSdEntryOfferService;
        entry.ttl = 0;
        CHECK_TRUE(sip::sd_is_stop(entry));
    }
    {
        auto entry = sip::SdEntry{};
        entry.type = sip::kSdEntryFindService;
        entry.ttl = 0;
        CHECK_FALSE(sip::sd_is_stop(entry));
    }

    check::end("find_service_ttl");
}

// ===========================================================================
//  is_sd_message：判定一条 Message 是不是 SD 报文
// ===========================================================================

void test_is_sd_message() {
    if (!check::selected("is_sd_message")) {
        return;
    }
    check::begin("is_sd_message");

    sip::Message m;
    m.header.message_id = sip::kSdMessageId;
    m.header.message_type = sip::MessageType::Notification;
    CHECK_TRUE(sip::is_sd_message(m));

    m.header.message_type = sip::MessageType::Request;
    CHECK_FALSE(sip::is_sd_message(m));

    m.header.message_type = sip::MessageType::Notification;
    m.header.message_id = sip::MessageId{0x1234, 0x8100};
    CHECK_FALSE(sip::is_sd_message(m));

    m.header.message_id = sip::MessageId{0xFFFF, 0x0001};
    CHECK_FALSE(sip::is_sd_message(m));

    check::end("is_sd_message");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_constants();
    test_eventgroup_entry();
    test_service_entry();
    test_multi_entry();
    test_empty_entries();
    test_errors();
    test_unknown_type();
    test_ttl();
    test_legacy_layout_rejected();
    test_options_region();
    test_failure_output();
    test_boundaries();
    test_truncation_sweep();
    test_bitfields();
    test_find_service_ttl();
    test_is_sd_message();

    return check::summary();
}