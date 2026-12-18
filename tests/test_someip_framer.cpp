// SOME/IP 流式分帧测试
//
// 运行：
//   ~/build/debug/tests/test_someip_framer
//   ~/build/debug/tests/test_someip_framer broken     # 只跑名字含 broken 的用例

#include "check.h"
#include "gateway/someip/framer.h"

#include <cstdint>
#include <vector>

namespace {

namespace sip = gateway::someip;

std::vector<std::uint8_t> bytes_of(std::initializer_list<unsigned> init) {
    std::vector<std::uint8_t> v;
    v.reserve(init.size());
    for (unsigned x : init) {
        v.push_back(static_cast<std::uint8_t>(x));
    }
    return v;
}

sip::Message make_msg(std::uint16_t service, std::uint16_t member,
                      std::vector<std::uint8_t> payload = {},
                      sip::MessageType type = sip::MessageType::Request) {
    sip::Message m;
    m.header.message_id = sip::MessageId{service, member};
    m.header.request_id = sip::RequestId{0x0001, 0x0001};
    m.header.protocol_version = sip::kProtocolVersion;
    m.header.interface_version = 1;
    m.header.message_type = type;
    m.header.return_code = sip::ReturnCode::Ok;
    m.payload = std::move(payload);
    return m;
}

std::vector<std::uint8_t> make_wire(std::uint16_t service, std::uint16_t member,
                                    std::vector<std::uint8_t> payload = {},
                                    sip::MessageType type = sip::MessageType::Request) {
    return sip::encode_message(make_msg(service, member, std::move(payload), type));
}

// ===========================================================================
//  基本：一条完整报文
// ===========================================================================

void test_single() {
    if (!check::selected("single")) {
        return;
    }
    check::begin("single");

    sip::Framer f;
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
    CHECK_FALSE(f.broken());

    const auto wire = make_wire(0x1234, 0x0001, bytes_of({0xDE, 0xAD}));
    CHECK_EQ(wire.size(), static_cast<std::size_t>(18));  // 16 + 2

    f.feed(wire);
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(18));

    sip::Message out;
    CHECK_TRUE(f.next(out));
    CHECK_EQ(out.header.message_id.service, 0x1234);
    CHECK_EQ(out.header.message_id.member, 0x0001);
    CHECK_EQ(out.payload.size(), static_cast<std::size_t>(2));
    if (out.payload.size() == 2) {
        CHECK_EQ(static_cast<unsigned>(out.payload[0]), 0xDEu);
        CHECK_EQ(static_cast<unsigned>(out.payload[1]), 0xADu);
    }

    // 消费完了
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));

    // 没有更多了
    sip::Message again;
    CHECK_FALSE(f.next(again));
    CHECK_FALSE(f.broken());
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(1));

    check::end("single");
}

// ===========================================================================
//  粘包：一次喂两条
// ===========================================================================

void test_sticky() {
    if (!check::selected("sticky")) {
        return;
    }
    check::begin("sticky");

    sip::Framer f;
    auto a = make_wire(0x1000, 0x0001, bytes_of({0x01}));
    const auto b = make_wire(0x2000, 0x0002, bytes_of({0x02, 0x03}));
    a.insert(a.end(), b.begin(), b.end());

    f.feed(a);
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(a.size()));

    sip::Message m1;
    CHECK_TRUE(f.next(m1));
    CHECK_EQ(m1.header.message_id.service, 0x1000);
    CHECK_EQ(m1.payload.size(), static_cast<std::size_t>(1));

    sip::Message m2;
    CHECK_TRUE(f.next(m2));
    CHECK_EQ(m2.header.message_id.service, 0x2000);
    CHECK_EQ(m2.payload.size(), static_cast<std::size_t>(2));

    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(2));

    check::end("sticky");
}

// ===========================================================================
//  半包：分两次喂
// ===========================================================================

void test_half() {
    if (!check::selected("half")) {
        return;
    }
    check::begin("half");

    sip::Framer f;
    const auto wire = make_wire(0x1234, 0x0001, bytes_of({0xAA, 0xBB, 0xCC}));
    CHECK_EQ(wire.size(), static_cast<std::size_t>(19));

    // 先喂前 10 字节：不足一个头
    f.feed(wire.data(), 10);
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(10));
    sip::Message out;
    CHECK_FALSE(f.next(out));  // 等更多，不是错误
    CHECK_FALSE(f.broken());
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(0));

    // 再喂 5 字节：头够了，但体不够
    f.feed(wire.data() + 10, 5);
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(15));
    CHECK_FALSE(f.next(out));

    // 喂最后 4 字节
    f.feed(wire.data() + 15, 4);
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(19));
    CHECK_TRUE(f.next(out));
    CHECK_EQ(out.payload.size(), static_cast<std::size_t>(3));
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));

    check::end("half");
}

// ===========================================================================
//  逐字节喂：最恶劣的切片
// ===========================================================================

void test_byte_by_byte() {
    if (!check::selected("bytewise")) {
        return;
    }
    check::begin("bytewise");

    sip::Framer f;
    const auto wire = make_wire(0x1234, 0x0001, bytes_of({0x11, 0x22, 0x33, 0x44}));
    CHECK_EQ(wire.size(), static_cast<std::size_t>(20));

    std::size_t got = 0;
    sip::Message last;
    for (std::size_t i = 0; i < wire.size(); ++i) {
        f.feed(wire.data() + i, 1);
        sip::Message out;
        if (f.next(out)) {
            ++got;
            last = out;
        }
    }

    CHECK_EQ(got, static_cast<std::size_t>(1));
    CHECK_EQ(last.payload.size(), static_cast<std::size_t>(4));
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));

    check::end("bytewise");
}

// ===========================================================================
//  边界：空 payload、大报文
// ===========================================================================

void test_edges() {
    if (!check::selected("edges")) {
        return;
    }
    check::begin("edges");

    // 空 payload：Length = 8，总长 16
    {
        sip::Framer f;
        const auto wire = make_wire(0x0001, 0x0002);
        CHECK_EQ(wire.size(), static_cast<std::size_t>(16));

        sip::Message out;
        f.feed(wire);
        CHECK_TRUE(f.next(out));
        CHECK_EQ(out.payload.size(), static_cast<std::size_t>(0));
        CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(1));
    }

    // 大报文：1024 字节 payload
    {
        sip::Framer f;
        const auto wire = make_wire(0x0003, 0x0004, std::vector<std::uint8_t>(1024, 0x5A));
        CHECK_EQ(wire.size(), static_cast<std::size_t>(16 + 1024));

        sip::Message out;
        f.feed(wire);
        CHECK_TRUE(f.next(out));
        CHECK_EQ(out.payload.size(), static_cast<std::size_t>(1024));
    }

    // 空喂：nullptr / 0 字节都不能崩
    {
        sip::Framer f;
        f.feed(nullptr, 0);
        f.feed(static_cast<const std::uint8_t*>(nullptr), 0);
        f.feed(std::vector<std::uint8_t>{});
        CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
        CHECK_FALSE(f.broken());
        sip::Message out;
        CHECK_FALSE(f.next(out));
    }

    // 自定义 max_message_size：一条 100 字节的报文被拒绝
    {
        sip::Framer::Options opt;
        opt.max_message_size = 50;
        sip::Framer f(opt);
        const auto wire = make_wire(0x0005, 0x0006, std::vector<std::uint8_t>(100, 0x01));
        f.feed(wire);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());
    }

    check::end("edges");
}

// ===========================================================================
//  长度非法 -> 流损坏，不可恢复
// ===========================================================================

void test_broken() {
    if (!check::selected("broken")) {
        return;
    }
    check::begin("broken");

    // ① Length < 8
    {
        sip::Framer f;
        auto wire = make_wire(0x1234, 0x0001, bytes_of({0x01, 0x02}));
        // 把 Length 改成 4
        wire[4] = 0x00;
        wire[5] = 0x00;
        wire[6] = 0x00;
        wire[7] = 0x04;

        f.feed(wire);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());
        CHECK_EQ(f.stats().broken_streams, static_cast<std::uint64_t>(1));
        CHECK_TRUE(f.stats().discarded_bytes > 0);
        CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
    }

    // ② Length = 0
    {
        sip::Framer f;
        auto wire = make_wire(0x1234, 0x0001);
        wire[4] = 0;
        wire[5] = 0;
        wire[6] = 0;
        wire[7] = 0;
        f.feed(wire);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());
    }

    // ③ 总长超过上限（默认 1 MiB）
    {
        sip::Framer f;
        auto wire = make_wire(0x1234, 0x0001);
        // Length = 0x00200000 (2 MiB)
        wire[4] = 0x00;
        wire[5] = 0x20;
        wire[6] = 0x00;
        wire[7] = 0x00;
        f.feed(wire);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());
        CHECK_EQ(f.stats().broken_streams, static_cast<std::uint64_t>(1));
    }

    // ④ 损坏后继续 feed：全部丢弃，不再解析
    {
        sip::Framer f;
        auto bad = make_wire(0x1234, 0x0001);
        bad[7] = 0x00;  // Length = 0
        f.feed(bad);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());

        const auto before = f.stats().discarded_bytes;
        const auto good = make_wire(0x2000, 0x0002, bytes_of({0xAA}));
        f.feed(good);
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());
        CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(0));
        CHECK_EQ(f.stats().discarded_bytes,
                 before + static_cast<std::uint64_t>(good.size()));
    }

    // ⑤ reset 后可以继续用
    {
        sip::Framer f;
        auto bad = make_wire(0x1234, 0x0001);
        bad[7] = 0x00;
        f.feed(bad);
        sip::Message out;
        CHECK_FALSE(f.next(out));
        CHECK_TRUE(f.broken());

        f.reset();
        CHECK_FALSE(f.broken());
        CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
        // 统计不清
        CHECK_EQ(f.stats().broken_streams, static_cast<std::uint64_t>(1));

        f.feed(make_wire(0x3000, 0x0003, bytes_of({0x01})));
        CHECK_TRUE(f.next(out));
        CHECK_EQ(out.header.message_id.service, 0x3000);
    }

    check::end("broken");
}

// ===========================================================================
//  内容非法 -> 跳过，继续解析后面
// ===========================================================================

void test_skip_bad_content() {
    if (!check::selected("skip")) {
        return;
    }
    check::begin("skip");

    sip::Framer f;

    // 第一条：协议版本改成 0x02 -> 内容非法但长度正确
    auto bad = make_wire(0x1000, 0x0001, bytes_of({0x01}));
    bad[12] = 0x02;
    // 第二条：正常
    const auto good = make_wire(0x2000, 0x0002, bytes_of({0x02, 0x03}));

    auto stream = bad;
    stream.insert(stream.end(), good.begin(), good.end());
    f.feed(stream);

    // 跳过第一条，直接返回第二条
    sip::Message out;
    CHECK_TRUE(f.next(out));
    CHECK_EQ(out.header.message_id.service, 0x2000);
    CHECK_EQ(out.payload.size(), static_cast<std::size_t>(2));

    CHECK_EQ(f.stats().decode_errors, static_cast<std::uint64_t>(1));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(1));
    CHECK_FALSE(f.broken());  // 长度没错，流没坏

    // 缓冲区清空
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));

    // 未知报文类型也一样跳过
    auto bad2 = make_wire(0x3000, 0x0003, bytes_of({0x05}));
    bad2[14] = 0x55;
    f.feed(bad2);
    CHECK_FALSE(f.next(out));
    CHECK_EQ(f.stats().decode_errors, static_cast<std::uint64_t>(2));
    CHECK_FALSE(f.broken());

    check::end("skip");
}

// ===========================================================================
//  take_all 与统计
// ===========================================================================

void test_take_all() {
    if (!check::selected("take_all")) {
        return;
    }
    check::begin("take_all");

    sip::Framer f;

    // 空缓冲
    CHECK_EQ(f.take_all().size(), static_cast<std::size_t>(0));

    // 三条完整 + 一条半包
    const auto s1 = make_wire(0x1000, 0x0001, bytes_of({0x01}));
    const auto s2 = make_wire(0x2000, 0x0002, bytes_of({0x02}));
    const auto s3 = make_wire(0x3000, 0x0003);
    const auto s4 = make_wire(0x4000, 0x0004, bytes_of({0x04, 0x05}));

    std::vector<std::uint8_t> stream;
    const std::vector<std::uint8_t>* const pieces[] = {&s1, &s2, &s3};
    for (const auto* p : pieces) {
        stream.insert(stream.end(), p->begin(), p->end());
    }
    // 半包只喂一半
    stream.insert(stream.end(), s4.begin(), s4.begin() + 8);

    f.feed(stream);

    const auto all = f.take_all();
    CHECK_EQ(all.size(), static_cast<std::size_t>(3));
    if (all.size() == 3) {
        CHECK_EQ(all[0].header.message_id.service, 0x1000);
        CHECK_EQ(all[1].header.message_id.service, 0x2000);
        CHECK_EQ(all[2].header.message_id.service, 0x3000);
        CHECK_EQ(all[2].payload.size(), static_cast<std::size_t>(0));
    }

    // 半包还在缓冲区
    CHECK_TRUE(f.buffered() > 0);
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(3));

    // 补上剩下的
    f.feed(s4.data() + 8, s4.size() - 8);
    const auto rest = f.take_all();
    CHECK_EQ(rest.size(), static_cast<std::size_t>(1));
    if (rest.size() == 1) {
        CHECK_EQ(rest[0].header.message_id.service, 0x4000);
    }
    CHECK_EQ(f.buffered(), static_cast<std::size_t>(0));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(4));

    check::end("take_all");
}

// ===========================================================================
//  统计
// ===========================================================================

void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    sip::Framer f;
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(0));
    CHECK_EQ(f.stats().decode_errors, static_cast<std::uint64_t>(0));
    CHECK_EQ(f.stats().broken_streams, static_cast<std::uint64_t>(0));
    CHECK_EQ(f.stats().discarded_bytes, static_cast<std::uint64_t>(0));

    f.feed(make_wire(0x1000, 0x0001, bytes_of({0x01})));
    sip::Message out;
    CHECK_TRUE(f.next(out));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(1));

    f.feed(make_wire(0x2000, 0x0002, bytes_of({0x02})));
    CHECK_TRUE(f.next(out));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(2));

    // 重置统计不影响缓冲
    f.feed(make_wire(0x3000, 0x0003));
    f.reset_stats();
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(0));
    CHECK_TRUE(f.next(out));
    CHECK_EQ(f.stats().messages, static_cast<std::uint64_t>(1));

    check::end("stats");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_single();
    test_sticky();
    test_half();
    test_byte_by_byte();
    test_edges();
    test_broken();
    test_skip_bad_content();
    test_take_all();
    test_stats();

    return check::summary();
}