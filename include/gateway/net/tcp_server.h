// SPDX-License-Identifier: MIT
//
//  TcpServer —— 基于 epoll 的 TCP 服务端（单 IO 线程版）
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  接口 + 契约 + 桩。start() 恒返回 false，测试一开始是红的。          │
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
            std::string bind_addr = "0.0.0.0";
            std::uint16_t port = 0;                 // 0 = 让内核分配（测试用）
            int backlog = 128;
            std::size_t max_connections = 256;
            std::size_t max_frame_size = 1U << 20;  // 1 MiB（读侧上限）

            /// 写缓冲上限（字节）。**慢客户端保护**：
            /// 对端不读数据时，内核发送缓冲会满，剩下的积压在 wbuf 里无限增长，
            /// 最终 OOM。超过这个上限就按 §慢客户端策略 处理。
            std::size_t max_write_buffer_bytes = 4U << 20; // 4 MiB
        };

        struct Stats
        {
            std::uint64_t accepted = 0;      // 累计接受的连接数
            std::uint64_t closed = 0;        // 累计关闭的连接数
            std::uint64_t bytes_in = 0;      // 收到的总字节数（含长度前缀）
            std::uint64_t bytes_out = 0;     // 发出的总字节数（含长度前缀）
            std::uint64_t frames_in = 0;     // 成功解析出的完整帧数
            std::uint64_t frames_out = 0;    // 成功入队的帧数（不代表已发出）
            std::uint64_t write_overflow = 0; // 因写缓冲超限被断开/丢弃的次数
            std::size_t connections = 0;     // 当前活跃连接数
        };

        /// 收到一个完整帧时回调。data/len 是 payload（长度前缀已剥掉）。
        /// data 只在回调期间有效，需要保留请自己拷贝。
        using FrameHandler =
            std::function<void(ConnectionId id, const std::uint8_t *data, std::size_t len)>;

        /// 新连接建立 / 连接关闭
        using ConnectionHandler = std::function<void(ConnectionId id)>;

        explicit TcpServer(Options options);
        ~TcpServer();

        TcpServer(const TcpServer &) = delete;
        TcpServer &operator=(const TcpServer &) = delete;
        TcpServer(TcpServer &&) = delete;
        TcpServer &operator=(TcpServer &&) = delete;

        /// 注册回调。必须在 start() 之前调用。
        void on_frame(FrameHandler handler);
        void on_connect(ConnectionHandler handler);
        void on_close(ConnectionHandler handler);

        /// 启动监听并起 IO 线程。
        bool start();
        void stop();
        bool running() const noexcept { return running_.load(std::memory_order_acquire); }

        /// start() 之后返回实际监听端口（Options.port == 0 时由内核分配）。
        std::uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

        /// 发一帧给指定连接。自动加长度前缀。
        /// 线程安全：可从任意线程调用（内部加锁）。
        bool send(ConnectionId id, const void *data, std::size_t len);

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
        ConnectionHandler on_connect_;
        ConnectionHandler on_close_;

        std::atomic<bool> running_{false};
        std::atomic<bool> started_{false};  // 只允许启动一次，永不复位
        std::atomic<std::uint16_t> port_{0};
        std::thread thread_;
    };

} // namespace gateway::net