// SOME/IP over TCP 流式分帧
//
// TCP 是字节流，没有消息边界。本类负责把任意切分的字节拼成完整的
// SOME/IP 报文。
//
// 分帧依据：SOME/IP 头里的 Length 字段（覆盖偏移 8 到报文末尾）
//           总长度 = Length + 8
//
// 两种错误的处理完全不同：
//
//   Length 非法（< 8 或超过上限）  -> 流损坏，不可恢复
//                                     之后 feed() 全部丢弃，调用方应断连
//   Length 合法但内容非法           -> 跳过这一条，继续解析后面的
//     （如协议版本错、报文类型未知）
//
// 为什么长度非法就不可恢复：TCP 没有帧边界，一旦按错误的长度吃掉字节，
// 后面全部错位，无法重新同步。
//
// 分工：
//   本头文件（接口 + 契约）    已完成
//   src/someip/framer.cpp      待实现
//   tests/test_someip_framer.cpp 已完成，现在是红的

#pragma once

#include "gateway/someip/message.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gateway::someip {

class Framer {
public:
    struct Options {
        /// 单条报文的最大字节数（含 16 字节头）。
        /// 超过视为流损坏——否则对方一个 8 字节的头就能让你分配 4GB。
        std::size_t max_message_size = 1024 * 1024;  // 1 MiB
    };

    /// 默认：max_message_size = 1 MiB
    Framer();
    explicit Framer(Options options);

    // ---- 喂数据 ----

    /// 追加收到的字节。任意长度、任意切分都可以。
    /// 流已损坏时：丢弃全部输入，只累加 stats().discarded_bytes。
    void feed(const std::uint8_t* data, std::size_t size);
    void feed(const std::vector<std::uint8_t>& data);

    // ---- 取报文 ----

    /// 取出下一条完整报文。
    ///
    /// 返回 true：out 是一条完整报文，内部已消费掉它。
    /// 返回 false：缓冲区里没有完整报文（半包），等更多数据。
    ///             流已损坏时也返回 false。
    ///
    /// 内容非法（decode_message 失败）的报文会被跳过——此时继续尝试
    /// 后面的报文，所以一次 next() 可能消费多条。
    bool next(Message& out);

    /// 取出当前缓冲区里所有完整报文
    std::vector<Message> take_all();

    // ---- 状态 ----

    /// 缓冲区里还剩多少**未消费**的字节（不是 buf_.size()）
    std::size_t buffered() const noexcept { return buf_.size() - pos_; }

    /// 流是否已损坏（长度字段非法）。损坏后调用方应断开连接。
    bool broken() const noexcept { return broken_; }

    /// 清空流状态（缓冲区 + 损坏标记），但**不清统计**
    void reset() noexcept;

    struct Stats {
        std::uint64_t messages = 0;       // 成功切出的报文数
        std::uint64_t decode_errors = 0;  // 切出来了但内容非法，被跳过
        std::uint64_t broken_streams = 0; // 因长度非法被判损坏的次数
        std::uint64_t discarded_bytes = 0;// 损坏时丢弃的字节数
    };

    Stats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = Stats{}; }

private:
    Options opts_{};

    /// 收到的原始字节
    std::vector<std::uint8_t> buf_;
    /// 已消费到的位置（读偏移）。
    /// 用偏移而不是每次 erase，避免每帧拷贝剩余字节；
    /// 已消费超过一半时压缩一次，防止缓冲区无限增长。
    std::size_t pos_ = 0;

    bool broken_ = false;
    Stats stats_{};
};

}  // namespace gateway::someip