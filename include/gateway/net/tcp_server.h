// SPDX-License-Identifier: MIT
//
//  TcpServer —— 基于 epoll 的 TCP 服务端（单 IO 线程版）
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  M3.1 已完成验收（89 checks）：粘包/半包/背压/超长帧/慢客户端。
//  M3.2.7 新增：Options::framing = Raw（不做长度前缀，交给上层 Framer）、
//               on_stream 回调、跨线程 close(ConnectionId)。
//  │  实现放 src/net/tcp_server.cpp。                                   │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【帧格式】长度前缀（给 M3.2 的 SOME/IP 铺路）
//
//    +--------+------------------+
//    | len(4) |    payload(len)  |
//    +--------+------------------+
//     len 是**大端**的 payload 字节数，不含这 4 字节自身
//
//   为什么用长度前缀而不是分隔符：
//     二进制协议里任何字节都可能出现，分隔符不可靠。
//     SOME/IP 的报文头也自带 Length 字段，思路一致。
//
// 【M3.2.7：Raw 帧模式（承载 SOME/IP over TCP）】
//
//   Options::framing = Raw 时：
//     * 不做长度前缀、不做粘包/半包拼接：每读到一块字节直接回调 on_stream
//       （回调次数不保证——TCP 可能把多次写合并成一次 read；上层用 Framer 拼）
//     * rbuf 不累积（不把 Raw 数据 append 进 rbuf，避免内存无上限增长）
//     * 不使用 on_frame；start() 前必须设置 on_stream、on_connect、on_close，
//       否则 start() 返回 false（缺 on_close 会让上层永远收不到断开事件）
//     * max_frame_size 不生效（报文上限由上层 Framer::Options::max_message_size 负责）
//     * send() 原样发送字节（不加 4 字节前缀）；len==0 是 no-op、返回 true
//     * on_stream 返回 false → 服务端关闭该连接（用于上层队列满，不能静默丢字节）
//     * on_stream 必须在释放内部锁之后调用；close_conn 也必须在锁外
//     * 默认 Framing::LengthPrefix 行为与 M3.1 完全一致

// 【M3.2.7：跨线程 close()】
//
//   close(ConnectionId) 是"请求关闭"：从任意线程调用，把 id 放进待关列表；
//   IO 线程在下一轮 epoll 返回后（包括超时）在锁外执行 close_conn。
//   延迟 ≤ 一个 epoll 超时周期（当前 100ms）；未知 id / 已关闭 id 是 no-op；重复调用安全。
//   与 close 并发的 send 可能失败或丢数据，由后续 on_close 收敛。
//   on_connect 在 IO 线程回调；on_close 运行期在 IO 线程回调，
//   但 stop() 会在调用 stop() 的线程（通常是主线程）里逐个回调 on_close——上层回调必须线程安全。
//
// 【并发模型】单 IO 线程（先做对，再加线程）
//
//    accept 线程 == IO 线程。所有回调都在这个线程里执行，
//    所以回调里**不要做耗时操作**（会卡住所有连接）。
//
//    下一步（M3.1b）才会拆成 主 Reactor（accept）+ N 个 从 Reactor（IO）。
//
// 【粘包与半包】这是本模块的核心难点
//
//     TCP 是字节流，没有消息边界：
//     客户端发 [帧A][帧B] → 服务端可能一次读到 A+B（粘包）
//     客户端发 [帧A] 分两次 → 服务端先读到半帧（半包）
//
//    所以必须：
//      1. 每个连接有自己的读缓冲
//      2. 数据到达就 append 进去
//      3. 循环尝试解析：够一个完整帧就取走，不够就等下一次
//
// 【失败语义】
//   * start() 返回 false：端口占用 / 权限不足 / 已启动。
//   * send() 返回 false：连接不存在、已关闭，或**写缓冲超限被拒**。
//   * 长度前缀超过 max_frame_size：**主动断开该连接**（防内存攻击）。
//
// 【慢客户端策略】
//   对端连上却不读数据时，内核发送缓冲很快填满，剩下的积压在 wbuf 里。
//   若不设上限，一个慢客户端就能把服务端内存吃光。
//
//   超过 max_write_buffer_bytes 时：**断开该连接**，并累加 stats().write_overflow。
//
//   为什么是断开而不是丢帧：
//     本项目的语义是实时遥测，积压的旧数据已经没有价值；
//     断开会立刻回收内存，且能被对端/运维看见，比"静默丢帧但连接还在"更容易定位。
//   另一种可选策略是「丢弃新帧但保留连接」（返回 false，调用方自己决定），
//   适合"不能断线"的协议；本项目不采用。
//
// 【生命周期】
//   * start() 只能成功一次。
//   * stop() 幂等；返回时线程已 join，所有连接已关闭。
//   * 析构等价于 stop()。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace gateway::net
{

    using ConnectionId = std::uint64_t;

    class TcpServer
    {
    public:
        struct Options
        {
            /// 帧模式（M3.2.7）：
            ///   LengthPrefix（默认）：[4 字节大端长度][payload]
            ///   Raw：整条连接按字节流原样交给 on_stream，由上层（Framer）分帧
            enum class Framing : std::uint8_t
            {
                LengthPrefix = 0,
                Raw = 1,
            };

            Framing framing = Framing::LengthPrefix;

            std::string bind_addr = "0.0.0.0";
            std::uint16_t port = 0;                 // 0 = 让内核分配（测试用）
            int backlog = 128;
            std::size_t max_connections = 256;
            std::size_t max_frame_size = 1U << 20;  // 1 MiB（仅 LengthPrefix 模式生效）

            /// 写缓冲上限（字节）。**慢客户端保护**：
            /// 对端不读数据时，内核发送缓冲会满，剩下的积压在 wbuf 里无限增长，
            /// 最终 OOM。超过这个上限就按 §慢客户端策略 处理。
            std::size_t max_write_buffer_bytes = 4U << 20; // 4 MiB
        };

        struct Stats
        {
            std::uint64_t accepted = 0;      // 累计接受的连接数
            std::uint64_t closed = 0;        // 累计关闭的连接数
            std::uint64_t bytes_in = 0;      // 收到的总字节数（LengthPrefix 含长度前缀；Raw 即原始字节）
            std::uint64_t bytes_out = 0;     // 发出的总字节数（LengthPrefix 含长度前缀；Raw 即原始字节）
            std::uint64_t frames_in = 0;     // LengthPrefix：解析出的完整帧数；Raw：on_stream 回调次数
            std::uint64_t frames_out = 0;    // LengthPrefix：成功入队的帧数；Raw：成功 send 的非空次数
            std::uint64_t write_overflow = 0; // 因写缓冲超限被断开/丢弃的次数
            std::size_t connections = 0;     // 当前活跃连接数
        };

        /// 收到一个完整帧时回调。data/len 是 payload（长度前缀已剥掉）。
        /// data 只在回调期间有效，需要保留请自己拷贝。
        using FrameHandler =
            std::function<void(ConnectionId id, const std::uint8_t *data, std::size_t len)>;

        /// Raw 模式下的字节流回调。每读到一块字节调用一次；**不保证调用次数**
        /// （TCP 会把多次写合并成一次 read）。data 只在回调期间有效。
        /// 返回 true 继续；返回 false → 服务端关闭该连接（供上层队列满时使用）。
        /// 实现约束：必须在释放内部锁之后调用。
        using StreamHandler =
            std::function<bool(ConnectionId id, const std::uint8_t *data, std::size_t len)>;

        /// 新连接建立 / 连接关闭
        using ConnectionHandler = std::function<void(ConnectionId id)>;

        explicit TcpServer(Options options);
        ~TcpServer();

        TcpServer(const TcpServer &) = delete;
        TcpServer &operator=(const TcpServer &) = delete;
        TcpServer(TcpServer &&) = delete;
        TcpServer &operator=(TcpServer &&) = delete;

        /// 注册回调。必须在 start() 之前调用。
        /// on_frame 仅 LengthPrefix 模式使用；Raw 模式使用 on_stream（on_frame 被忽略）。
        void on_frame(FrameHandler handler);
        void on_connect(ConnectionHandler handler);
        void on_close(ConnectionHandler handler);

        /// Raw 模式字节流回调。必须在 start() 之前调用；start() 成功后不得清空
        /// （Raw 模式下回调为空会导致读到的字节被丢弃，而 frames_in 仍会计数）。
        void on_stream(StreamHandler handler);

        /// 启动监听并起 IO 线程。
        /// Raw 模式要求 on_stream、on_connect、on_close 都已设置，否则返回 false。
        /// 失败不会消耗"只能启动一次"的机会（可补齐回调/换端口后重试）；
        /// 成功启动后再调用 start() 返回 false（stop() 后也不能重启）。
        bool start();
        void stop();
        bool running() const noexcept { return running_.load(std::memory_order_acquire); }

        /// start() 之后返回实际监听端口（Options.port == 0 时由内核分配）。
        std::uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

        /// 发数据给指定连接。
        ///   LengthPrefix：自动加 4 字节大端长度前缀（M3.1 行为）
        ///   Raw：原样发送字节；len == 0 为 no-op 并返回 true
        /// 线程安全：可从任意线程调用（内部加锁）。
        /// 返回 true 只代表已入队/已发出，不代表对端已读到。
        bool send(ConnectionId id, const void *data, std::size_t len);

        /// 请求关闭指定连接（线程安全；可从任意线程调用）。
        /// 实际关闭由 IO 线程在下一个 epoll 周期内执行（最迟约一个 epoll 超时，当前 100ms）。
        /// 未知 id / 已关闭 id 是 no-op；重复调用安全；on_close 恰好回调一次。
        /// 与 close 并发的 send 可能失败或丢数据，由后续 on_close 收敛。
        void close(ConnectionId id);

        Stats stats() const;

    private:
        /// IO 线程主循环（accept + 读写都在这里）
        void io_loop();
        /// 把 listen 队列里的连接全部接出来
        void accept_all();
        /// 可读：读到 EAGAIN，然后交给 parse_frames
        void handle_read(int fd);
        /// 可写：把积压的 wbuf 尽量发出去
        void handle_write(int fd);
        /// 从 rbuf 里切出完整帧，逐个回调 on_frame
        void parse_frames(ConnectionId id);
        /// 关闭一个连接（从表里摘、摘 epoll、回调、关 fd）
        void close_conn(ConnectionId id);
        /// 按 fd 查连接 id；不存在返回 0
        ConnectionId find_id(int fd);

        struct Impl;                       // 把实现细节藏在 .cpp 里（PIMPL）
        std::unique_ptr<Impl> impl_;

        Options options_;
        FrameHandler on_frame_;
        StreamHandler on_stream_;
        ConnectionHandler on_connect_;
        ConnectionHandler on_close_;

        std::atomic<bool> running_{false};
        std::atomic<bool> started_{false};  // 只允许启动一次，永不复位
        std::atomic<std::uint16_t> port_{0};
        std::thread thread_;
    };

} // namespace gateway::net