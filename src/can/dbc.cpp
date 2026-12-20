// SPDX-License-Identifier: MIT
//
//  DBC 解析 + 解码
//
//  文本解析部分已实现（样板代码）。
//  extract_raw / to_raw_signed / to_physical 是桩，等你实现。

#include "gateway/can/dbc.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>
#include <cstdint>

namespace gateway::can
{

    namespace
    {
        std::string trim(const std::string &text)
        {
            std::size_t begin = 0;
            std::size_t end = text.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0)
            {
                ++begin;
            }
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0)
            {
                --end;
            }
            return text.substr(begin, end - begin);
        }

        bool starts_with(const std::string &text, const char *prefix)
        {
            const std::size_t len = std::strlen(prefix);
            return text.size() >= len && text.compare(0, len, prefix) == 0;
        }

        /// 解析 "BO_ 1000 EngineData: 8 ECU"
        bool parse_message(const std::string &line, MessageDef &out)
        {
            std::istringstream in(line);
            std::string keyword;
            std::string name_with_colon;
            std::string transmitter;

            in >> keyword >> out.id >> name_with_colon >> out.dlc >> transmitter;
            if (!in)
            {
                return false;
            }
            // 名字后面带冒号："EngineData:"
            if (!name_with_colon.empty() && name_with_colon.back() == ':')
            {
                name_with_colon.pop_back();
            }
            out.name = name_with_colon;
            return true;
        }

        /// 解析 "SG_ EngineSpeed : 0|16@1+ (0.25,0) [0|16383] "rpm" ECU"
        bool parse_signal(const std::string &line, SignalDef &out)
        {
            std::istringstream in(line);
            std::string keyword;
            if (!(in >> keyword >> out.name))
            {
                return false;
            }

            // 可能有个多路复用指示符（M / m0），跳过直到 ':'
            std::string token;
            if (!(in >> token) || token != ":")
            {
                while (in >> token)
                {
                    if (token == ":" || (!token.empty() && token.back() == ':'))
                    {
                        break;
                    }
                }
            }

            // 位定义：0|16@1+
            std::string bitdef;
            if (!(in >> bitdef))
            {
                return false;
            }
            const std::size_t pipe = bitdef.find('|');
            const std::size_t at = bitdef.find('@');
            if (pipe == std::string::npos || at == std::string::npos || at < pipe)
            {
                return false;
            }
            out.start_bit = static_cast<std::uint32_t>(std::stoul(bitdef.substr(0, pipe)));
            out.length = static_cast<std::uint32_t>(std::stoul(bitdef.substr(pipe + 1, at - pipe - 1)));
            if (at + 1 < bitdef.size())
            {
                out.little_endian = bitdef[at + 1] == '1';
            }
            if (at + 2 < bitdef.size())
            {
                out.is_signed = bitdef[at + 2] == '-';
            }

            // 因子和偏移：(0.25,0)
            std::string factor_text;
            if (!(in >> factor_text))
            {
                return false;
            }
            const std::size_t open = factor_text.find('(');
            const std::size_t comma = factor_text.find(',');
            const std::size_t close = factor_text.find(')');
            if (open != std::string::npos && comma != std::string::npos)
            {
                out.factor = std::stod(factor_text.substr(open + 1, comma - open - 1));
                if (close != std::string::npos)
                {
                    out.offset = std::stod(factor_text.substr(comma + 1, close - comma - 1));
                }
            }

            // 范围：[0|16383]
            std::string range_text;
            if (in >> range_text)
            {
                if (!range_text.empty() && range_text[0] == '[')
                {
                    const std::size_t bar = range_text.find('|');
                    const std::size_t rb = range_text.find(']');
                    if (bar != std::string::npos)
                    {
                        out.minimum = std::stod(range_text.substr(1, bar - 1));
                        if (rb != std::string::npos)
                        {
                            out.maximum = std::stod(range_text.substr(bar + 1, rb - bar - 1));
                        }
                    }
                }
            }

            // 单位："rpm"
            std::string unit_text;
            if (in >> unit_text && unit_text.size() >= 2 && unit_text.front() == '"')
            {
                if (unit_text.back() == '"' && unit_text.size() > 2)
                {
                    out.unit = unit_text.substr(1, unit_text.size() - 2);
                }
                else
                {
                    // 单位里有空格，继续拼
                    std::string rest;
                    while (in >> rest)
                    {
                        unit_text += ' ' + rest;
                        if (rest.find('"') != std::string::npos)
                        {
                            break;
                        }
                    }
                    const std::size_t first = unit_text.find('"');
                    const std::size_t last = unit_text.rfind('"');
                    if (first != std::string::npos && last > first)
                    {
                        out.unit = unit_text.substr(first + 1, last - first - 1);
                    }
                }
            }
            return true;
        }

    } // namespace

    bool DbcDatabase::load_file(const std::string &path)
    {
        std::ifstream file(path);
        if (!file)
        {
            error_ = "打不开文件: " + path;
            return false;
        }
        std::ostringstream buffer;
        buffer << file.rdbuf();
        return load_string(buffer.str());
    }

    bool DbcDatabase::load_string(const std::string &text)
    {
        messages_.clear();
        error_.clear();

        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line))
        {
            const std::string trimmed = trim(line);
            if (trimmed.empty())
            {
                continue;
            }

            if (starts_with(trimmed, "BO_ "))
            {
                MessageDef message;
                if (parse_message(trimmed, message))
                {
                    messages_.push_back(std::move(message));
                }
            }
            else if (starts_with(trimmed, "SG_ "))
            {
                if (messages_.empty())
                {
                    continue; // 信号前面没有报文，跳过
                }
                SignalDef signal;
                if (parse_signal(trimmed, signal))
                {
                    messages_.back().signals.push_back(std::move(signal));
                }
            }
            // 其它行（VAL_ / CM_ / BA_ / NS_ ...）忽略
        }

        if (messages_.empty())
        {
            error_ = "没有解析到任何报文";
            return false;
        }
        return true;
    }

    const MessageDef *DbcDatabase::find(std::uint32_t id) const
    {
        for (const auto &message : messages_)
        {
            if (message.id == id)
            {
                return &message;
            }
        }
        return nullptr;
    }

    std::vector<DecodedSignal> DbcDatabase::decode(const CanFrame &frame) const
    {
        std::vector<DecodedSignal> result;
        const MessageDef *message = find(frame.id);
        if (message == nullptr)
        {
            return result;
        }

        for (const auto &signal : message->signals)
        {
            // 这一帧的数据长度不够覆盖这个信号就跳过
            if ((signal.start_bit + signal.length + 7) / 8 > frame.dlc)
            {
                continue;
            }
            const std::uint64_t bits =
                extract_raw(frame.data, signal.start_bit, signal.length, signal.little_endian);
            const std::int64_t raw = to_raw_signed(bits, signal.length, signal.is_signed);

            DecodedSignal decoded;
            decoded.def = &signal;
            decoded.raw = raw;
            decoded.physical = to_physical(raw, signal);
            result.push_back(decoded);
        }
        return result;
    }

    // =========================================================================
    //  位提取（Intel / Motorola）
    // =========================================================================

    std::uint64_t extract_raw(const std::uint8_t *data, std::uint32_t start_bit,
                              std::uint32_t length, bool little_endian)
    {
        std::uint64_t value = 0;
        if (little_endian)
        {

            for (std::uint32_t i = 0; i < length; ++i)
            {
                const std::uint32_t bit = start_bit + i;
                const std::uint32_t byte_index = bit / 8;
                const std::uint32_t bit_in_byte = bit % 8;
                if (((data[byte_index] >> bit_in_byte) & 1U) != 0)
                {
                    value |= (std::uint64_t{1} << i);
                }
            }
        }
        if (!little_endian)
        {
            std::uint32_t bit = start_bit;
            for (std::uint32_t i = 0; i < length; ++i)
            {
                const std::uint32_t byte_index = bit / 8;
                const std::uint32_t bit_in_byte = bit % 8;
                const std::uint32_t one = (data[byte_index] >> bit_in_byte) & 1U;

                value |= static_cast<std::uint64_t>(one) << (length - i - 1);
                if(bit_in_byte==0){
                    bit+=15;
                }
                else{
                    bit-=1;
                }
            }
            
        }
        return value;
    }

    std::int64_t to_raw_signed(std::uint64_t bits, std::uint32_t length, bool is_signed)
    {
        if (!is_signed)
        {
            return static_cast<std::int64_t>(bits); // 无符号，原样
        }
        if (length >= 64)
        {
            return static_cast<std::int64_t>(bits); // 64 位不需要扩展
        }
        const std::uint64_t sign_bit = std::uint64_t{1} << (length - 1);
        if ((bits & sign_bit) == 0)
        {
            return static_cast<std::int64_t>(bits); // 正数
        }
        // 负数：把高位全部置 1
        const std::uint64_t mask = ~((std::uint64_t{1} << length) - 1);
        return static_cast<std::int64_t>(bits | mask);
    }

    double to_physical(std::int64_t raw, const SignalDef &signal)
    {
        return static_cast<double>(raw) * signal.factor + signal.offset;
    }

} // namespace gateway::can