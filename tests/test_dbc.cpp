// DBC 解析 + 位提取 验收测试
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_dbc
//   ~/build/debug/tests/test_dbc intel     # 只看某组

#include "gateway/can/dbc.h"

#include "check.h"

#include <cstdint>
#include <string>
#include <vector>

using gateway::can::DbcDatabase;
using gateway::can::DecodedSignal;
using gateway::can::SignalDef;
using gateway::can::extract_raw;
using gateway::can::to_physical;
using gateway::can::to_raw_signed;

namespace {

// ---------------------------------------------------------------------------
// 一、Intel（@1，小端）：start_bit 是最低位，位号递增
// ---------------------------------------------------------------------------

void test_intel_basic() {
    check::begin("intel_basic");

    // data = {0x34, 0x12}，Intel start=0 len=16 → 0x1234
    const std::uint8_t data[8] = {0x34, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    CHECK_EQ(extract_raw(data, 0, 16, true), std::uint64_t{0x1234});
    CHECK_EQ(extract_raw(data, 0, 8, true), std::uint64_t{0x34});
    CHECK_EQ(extract_raw(data, 8, 8, true), std::uint64_t{0x12});

    // 单 bit
    CHECK_EQ(extract_raw(data, 0, 1, true), std::uint64_t{0}); // 0x34 bit0 = 0
    CHECK_EQ(extract_raw(data, 2, 1, true), std::uint64_t{1}); // 0x34 bit2 = 1

    check::end("intel_basic");
}

void test_intel_unaligned() {
    check::begin("intel_unaligned");

    // data[0] = 0b1011'0100 = 0xB4
    const std::uint8_t data[8] = {0xB4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    // start=2, len=3 → bit2,bit3,bit4 = 1,0,1（bit2 是 LSB）→ 0b101 = 5
    CHECK_EQ(extract_raw(data, 2, 3, true), std::uint64_t{5});
    // start=0, len=4 → bit0..3 = 0,1,0,0 → 0b0100 = 4
    CHECK_EQ(extract_raw(data, 0, 4, true), std::uint64_t{4});
    // start=4, len=4 → bit4..7 = 1,0,1,1 → 0b1011 = 11
    CHECK_EQ(extract_raw(data, 4, 4, true), std::uint64_t{11});

    check::end("intel_unaligned");
}

// ---------------------------------------------------------------------------
// 二、Motorola（@0，大端）：start_bit 是最高位，位号递减，跨字节要跳到下一字节 bit7
// ---------------------------------------------------------------------------

void test_motorola_byte_aligned() {
    check::begin("motorola_byte_aligned");

    const std::uint8_t data[8] = {0x12, 0x34, 0x56, 0x78, 0x00, 0x00, 0x00, 0x00};

    // start=7 len=8 → 正好是 byte0 = 0x12
    CHECK_EQ(extract_raw(data, 7, 8, false), std::uint64_t{0x12});
    // start=15 len=8 → byte1 = 0x34
    CHECK_EQ(extract_raw(data, 15, 8, false), std::uint64_t{0x34});
    // start=7 len=16 → byte0+byte1 大端 = 0x1234
    CHECK_EQ(extract_raw(data, 7, 16, false), std::uint64_t{0x1234});
    // start=7 len=32 → 0x12345678
    CHECK_EQ(extract_raw(data, 7, 32, false), std::uint64_t{0x12345678});

    check::end("motorola_byte_aligned");
}

void test_motorola_cross_byte() {
    check::begin("motorola_cross_byte");

    const std::uint8_t data[8] = {0x12, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    // 0x12 = 0001 0010   bit7..0 = 0,0,0,1,0,0,1,0
    // 0x34 = 0011 0100   bit7..0 = 0,0,1,1,0,1,0,0
    //
    // Motorola start=4 len=8 取位顺序：
    //   (byte0,4) (byte0,3) (byte0,2) (byte0,1) (byte0,0) (byte1,7) (byte1,6) (byte1,5)
    //      1         0         0         1         0         0         0         1
    //   拼成 0b10010001 = 0x91 = 145
    //
    // 这就是「走到 bit0 之后要跳到下一字节 bit7」的经典陷阱。
    CHECK_EQ(extract_raw(data, 4, 8, false), std::uint64_t{145});

    // 反向对照：同样的 start=4 len=8 用 Intel 解释
    //   bit4..bit11 = byte0 bit4..7 = 0b0001，byte1 bit0..3 = 0b0100
    //   低位在 bit4：0b0100 << 4 | 0b0001 = 0x41 = 65
    CHECK_EQ(extract_raw(data, 4, 8, true), std::uint64_t{65});

    check::end("motorola_cross_byte");
}

// ---------------------------------------------------------------------------
// 三、符号扩展
// ---------------------------------------------------------------------------

void test_sign_extension() {
    check::begin("sign_extension");

    // 无符号：原样返回
    CHECK_EQ(to_raw_signed(0xEC, 8, false), std::int64_t{0xEC});

    // 有符号，最高位是 1 → 负数
    CHECK_EQ(to_raw_signed(0xEC, 8, true), std::int64_t{-20});   // 0xEC = -20
    CHECK_EQ(to_raw_signed(0x80, 8, true), std::int64_t{-128});
    CHECK_EQ(to_raw_signed(0xFF, 8, true), std::int64_t{-1});

    // 有符号，最高位是 0 → 正数
    CHECK_EQ(to_raw_signed(0x7F, 8, true), std::int64_t{127});
    CHECK_EQ(to_raw_signed(0x01, 8, true), std::int64_t{1});

    // 12 位有符号：0xFFF = -1
    CHECK_EQ(to_raw_signed(0xFFF, 12, true), std::int64_t{-1});
    CHECK_EQ(to_raw_signed(0x7FF, 12, true), std::int64_t{2047});
    CHECK_EQ(to_raw_signed(0x800, 12, true), std::int64_t{-2048});

    // 32 位有符号
    CHECK_EQ(to_raw_signed(0xFFFFFFFFULL, 32, true), std::int64_t{-1});
    CHECK_EQ(to_raw_signed(0x7FFFFFFFULL, 32, true), std::int64_t{2147483647});

    // 64 位有符号：不做移位（否则 UB），直接按补码解释
    CHECK_EQ(to_raw_signed(0xFFFFFFFFFFFFFFFFULL, 64, true), std::int64_t{-1});

    check::end("sign_extension");
}

// ---------------------------------------------------------------------------
// 四、物理值换算
// ---------------------------------------------------------------------------

void test_physical() {
    check::begin("physical");

    SignalDef speed;
    speed.factor = 0.25;
    speed.offset = 0.0;
    CHECK_NEAR(to_physical(1000, speed), 250.0, 1e-9);

    SignalDef temp;
    temp.factor = 1.0;
    temp.offset = -40.0;
    CHECK_NEAR(to_physical(-20, temp), -60.0, 1e-9);

    SignalDef wheel;
    wheel.factor = 0.01;
    wheel.offset = 0.0;
    CHECK_NEAR(to_physical(4660, wheel), 46.6, 1e-6);

    SignalDef zero;
    zero.factor = 0.0;
    zero.offset = 5.0;
    CHECK_NEAR(to_physical(1234, zero), 5.0, 1e-9);

    check::end("physical");
}

// ---------------------------------------------------------------------------
// 五、DBC 文本解析
// ---------------------------------------------------------------------------

const char *kInlineDbc = R"(
VERSION ""
NS_ :
BO_ 1000 EngineData: 8 ECU
 SG_ EngineSpeed : 0|16@1+ (0.25,0) [0|16383] "rpm" ECU
 SG_ CoolantTemp : 16|8@1- (1,-40) [-40|215] "degC" ECU
BO_ 1024 VehicleSpeed: 8 Test
 SG_ WheelSpeed : 7|16@0+ (0.01,0) [0|250] "km/h" Test
 SG_ BrakeActive : 20|1@1+ (1,0) [0|1] "" Test
CM_ BO_ 1000 "ignored line";
VAL_ 1000 CoolantTemp 0 "Cold";
)";

void test_parse_text() {
    check::begin("parse_text");

    DbcDatabase db;
    CHECK_TRUE(db.load_string(kInlineDbc));
    CHECK_EQ(db.message_count(), std::size_t{2});

    const auto *engine = db.find(1000);
    CHECK_TRUE(engine != nullptr);
    if (engine != nullptr) {
        CHECK_EQ(engine->name, std::string("EngineData"));
        CHECK_EQ(engine->dlc, 8u);
        CHECK_EQ(engine->signals.size(), std::size_t{2});
        if (engine->signals.size() == 2) {
            const auto &s0 = engine->signals[0];
            CHECK_EQ(s0.name, std::string("EngineSpeed"));
            CHECK_EQ(s0.start_bit, 0u);
            CHECK_EQ(s0.length, 16u);
            CHECK_TRUE(s0.little_endian);
            CHECK_FALSE(s0.is_signed);
            CHECK_NEAR(s0.factor, 0.25, 1e-9);
            CHECK_NEAR(s0.offset, 0.0, 1e-9);
            CHECK_EQ(s0.unit, std::string("rpm"));

            const auto &s1 = engine->signals[1];
            CHECK_EQ(s1.name, std::string("CoolantTemp"));
            CHECK_EQ(s1.start_bit, 16u);
            CHECK_EQ(s1.length, 8u);
            CHECK_TRUE(s1.is_signed);
            CHECK_NEAR(s1.offset, -40.0, 1e-9);
        }
    }

    const auto *speed = db.find(1024);
    CHECK_TRUE(speed != nullptr);
    if (speed != nullptr && speed->signals.size() == 2) {
        const auto &wheel = speed->signals[0];
        CHECK_EQ(wheel.start_bit, 7u);
        CHECK_EQ(wheel.length, 16u);
        CHECK_FALSE(wheel.little_endian); // @0 = Motorola
        CHECK_NEAR(wheel.factor, 0.01, 1e-9);
    }

    // 不存在的 ID
    CHECK_TRUE(db.find(9999) == nullptr);

    check::end("parse_text");
}

void test_parse_file() {
    check::begin("parse_file");

    DbcDatabase db;
    CHECK_TRUE(db.load_file(std::string(DBC_TEST_DATA_DIR) + "/sample.dbc"));
    CHECK_TRUE(db.message_count() >= 2);
    CHECK_TRUE(db.find(1000) != nullptr);

    // 打不开的文件必须优雅失败
    DbcDatabase missing;
    CHECK_FALSE(missing.load_file("/nonexistent/nope.dbc"));
    CHECK_TRUE(!missing.error().empty());

    check::end("parse_file");
}

// ---------------------------------------------------------------------------
// 六、端到端解码
// ---------------------------------------------------------------------------

void test_decode_frame() {
    check::begin("decode_frame");

    DbcDatabase db;
    CHECK_TRUE(db.load_string(kInlineDbc));

    // EngineData：EngineSpeed=0x0BB8(3000) → 3000*0.25 = 750 rpm
    //             CoolantTemp=0xEC(-20) → -20 + (-40) = -60 degC
    gateway::can::CanFrame frame;
    frame.id = 1000;
    frame.dlc = 8;
    frame.data[0] = 0xB8;
    frame.data[1] = 0x0B; // Intel: 0x0BB8 = 3000
    frame.data[2] = 0xEC; // -20 有符号

    const std::vector<DecodedSignal> decoded = db.decode(frame);
    CHECK_EQ(decoded.size(), std::size_t{2});
    if (decoded.size() == 2) {
        CHECK_EQ(decoded[0].raw, std::int64_t{3000});
        CHECK_NEAR(decoded[0].physical, 750.0, 1e-9);
        CHECK_EQ(decoded[1].raw, std::int64_t{-20});
        CHECK_NEAR(decoded[1].physical, -60.0, 1e-9);
    }

    // VehicleSpeed：WheelSpeed Motorola 7|16 占 byte0..byte1 = 0x1234 = 4660 → 46.6 km/h
    //               BrakeActive 在 bit20 = byte2 的 bit4，不与 WheelSpeed 重叠
    gateway::can::CanFrame speed;
    speed.id = 1024;
    speed.dlc = 8;
    speed.data[0] = 0x12;
    speed.data[1] = 0x34;
    speed.data[2] = 0x10; // bit20 置 1 → BrakeActive

    const auto speed_signals = db.decode(speed);
    CHECK_EQ(speed_signals.size(), std::size_t{2});
    if (speed_signals.size() == 2) {
        CHECK_EQ(speed_signals[0].raw, std::int64_t{4660});
        CHECK_NEAR(speed_signals[0].physical, 46.6, 1e-6);
        CHECK_EQ(speed_signals[1].raw, std::int64_t{1}); // BrakeActive
    }

    check::end("decode_frame");
}

void test_decode_edge_cases() {
    check::begin("decode_edge");

    DbcDatabase db;
    CHECK_TRUE(db.load_string(kInlineDbc));

    // 未知 ID → 空
    gateway::can::CanFrame unknown;
    unknown.id = 4321;
    unknown.dlc = 8;
    CHECK_TRUE(db.decode(unknown).empty());

    // DLC 太短，CoolantTemp（start=16）覆盖不到 → 只剩 EngineSpeed
    gateway::can::CanFrame short_frame;
    short_frame.id = 1000;
    short_frame.dlc = 2;
    short_frame.data[0] = 0x10;
    short_frame.data[1] = 0x00;
    const auto partial = db.decode(short_frame);
    CHECK_EQ(partial.size(), std::size_t{1});
    if (partial.size() == 1) {
        CHECK_EQ(partial[0].def->name, std::string("EngineSpeed"));
    }

    check::end("decode_edge");
}

} // namespace

int main(int argc, char **argv) {
    check::g_filter = (argc > 1) ? argv[1] : nullptr;

    // selected() 在过滤为空时恒为 true，所以不需要额外的“全跑”分支
    if (check::selected("intel")) {
        test_intel_basic();
        test_intel_unaligned();
    }
    if (check::selected("motorola")) {
        test_motorola_byte_aligned();
        test_motorola_cross_byte();
    }
    if (check::selected("sign")) {
        test_sign_extension();
    }
    if (check::selected("physical")) {
        test_physical();
    }
    if (check::selected("parse")) {
        test_parse_text();
        test_parse_file();
    }
    if (check::selected("decode")) {
        test_decode_frame();
        test_decode_edge_cases();
    }

    return check::summary();
}