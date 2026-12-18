// SPDX-License-Identifier: MIT
//
//  DbcDatabase —— DBC 报文/信号数据库
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  DBC 文本解析我已经写好（样板代码，没有算法）。                      │
//  │  你实现这两个核心函数：                                            │
//  │      extract_raw()   —— 从 8 字节里按位抠出一个整数（Intel/Motorola）│
//  │      to_physical()   —— 符号扩展 + factor/offset 换算              │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【DBC 语法速查】
//
//   BO_ 1000 EngineData: 8 ECU
//        ^^^^  ^^^^^^^^^^  ^ ^^^
//        报文ID  名字       DLC 发送节点
//
//   SG_ EngineSpeed : 0|16@1+ (0.25,0) [0|16383] "rpm" ECU
//        ^^^^^^^^^^^ ^ ^^^^^^^^^ ^^^^^^^^^ ^^^^^^^^^ ^^^^^
//        信号名       |    |  |     |    |    |    |   单位
//                     |    |  |     |    |    |   接收节点
//                     |    |  |     |    |   最大值
//                     |    |  |     |   最小值
//                     |    |  |   偏移(offset)
//                     |    |  |  系数(factor)
//                     |    | 字节序与符号：@1+ / @1- / @0+ / @0-
//                     |   长度（位数）
//                    起始位
//
//   @1 = Intel（小端），@0 = Motorola（大端）
//   +  = 无符号，     -  = 有符号（补码）
//
// 【物理值】
//   物理值 = 原始值 × factor + offset
//
// 【位编号】
//   字节数组下标 i，字节内位号 0..7（0 是 LSB）。
//   Intel：起始位是**最低位**，往高位连续取。
//   Motorola：起始位是**最高位**，逐位往低位走，走到 bit0 之后
//              跳到**下一个字节的 bit7**（这就是经典陷阱）。

#pragma once

#include "gateway/can/can_frame.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gateway::can
{

    struct SignalDef
    {
        std::string name;
        std::uint32_t start_bit = 0;
        std::uint32_t length = 0;
        bool little_endian = true; // @1 = Intel
        bool is_signed = false;    // @1- / @0-
        double factor = 1.0;
        double offset = 0.0;
        double minimum = 0.0;
        double maximum = 0.0;
        std::string unit;
    };

    struct MessageDef
    {
        std::uint32_t id = 0;
        std::string name;
        std::uint32_t dlc = 0;
        std::vector<SignalDef> signals;
    };

    struct DecodedSignal
    {
        const SignalDef *def = nullptr;
        std::int64_t raw = 0;    // 符号扩展之后的原始整数值
        double physical = 0.0;   // raw * factor + offset
    };

    class DbcDatabase
    {
    public:
        /// 从文件加载。失败返回 false，error() 给原因。
        bool load_file(const std::string &path);

        /// 从内存里的 DBC 文本加载（测试用）。
        bool load_string(const std::string &text);

        const MessageDef *find(std::uint32_t id) const;

        std::size_t message_count() const noexcept { return messages_.size(); }

        const std::string &error() const noexcept { return error_; }

        /// 把一帧解码成信号列表。
        /// 未知 ID 返回空 vector；DLC 不够的信号按 frame.dlc 能覆盖的位来算。
        std::vector<DecodedSignal> decode(const CanFrame &frame) const;

    private:
        std::vector<MessageDef> messages_;
        std::string error_;
    };

    // =========================================================================
    //  以下两个是你需要实现的
    // =========================================================================

    /// 从 data 里按位抠出一个无符号整数。
    ///
    /// 前置条件：start_bit + length 不超过 data 能覆盖的范围（调用方保证）。
    /// 返回值：低位对齐的原始位模式（没做符号扩展）。
    ///
    /// 实现要点：
    ///   * little_endian == true（Intel）：从 start_bit 开始，位号**递增**。
    ///     start_bit 是结果的最低位（LSB）。
    ///   * little_endian == false（Motorola）：从 start_bit 开始，位号**递减**，
    ///     走到某字节的 bit0 之后，跳到**下一字节的 bit7**。start_bit 是最高位（MSB）。
    ///   * 结果按"先遇到的位放高位"还是"放低位"要看你的实现，但要和测试对齐。
    std::uint64_t extract_raw(const std::uint8_t *data, std::uint32_t start_bit,
                              std::uint32_t length, bool little_endian);

    /// 把原始位模式转成带符号的整数，再换算成物理值。
    ///
    /// 步骤：
    ///   1. 若 signal.is_signed 且 length < 64 且最高位是 1 → 符号扩展到 64 位
    ///   2. 物理值 = raw * factor + offset
    std::int64_t to_raw_signed(std::uint64_t bits, std::uint32_t length, bool is_signed);
    double to_physical(std::int64_t raw, const SignalDef &signal);

} // namespace gateway::can