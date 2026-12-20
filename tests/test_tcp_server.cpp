// TcpServer 验收测试（真实 TCP，跑在 127.0.0.1 上）
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_tcp_server
//   ~/build/debug/tests/test_tcp_server framing   # 只看某组

#include "gateway/net/tcp_server.h"

#include "check.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using gateway::net::ConnectionId;
using gateway::net::TcpServer;

namespace {

// ---------------------------------------------------------------------------
//  测试客户端：会加/剥长度前缀
// ---------------------------------------------------------------------------
class TestClient {
public:
    ~TestClient() { close(); }

    bool connect_to(std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool valid() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    /// 发一帧（自动加 4 字节大端长度前缀）
    bool send_frame(const void *data, std::size_t len) {
        const std::uint32_t be = htonl(static_cast<std::uint32_t>(len));
        std::vector<std::uint8_t> buf(4 + len);
        std::memcpy(buf.data(), &be, 4);
        if (len > 0) {
            std::memcpy(buf.data() + 4, data, len);
        }
        return write_all(buf.data(), buf.size());
    }

    /// 直接发裸字节（测半包/粘包用）
    bool send_raw(const void *data, std::size_t len) { return write_all(data, len); }

    bool write_all(const void *data, std::size_t len) {
        const auto *p = static_cast<const std::uint8_t *>(data);
        std::size_t done = 0;
        while (done < len) {
            const ssize_t n = ::send(fd_, p + done, len - done, MSG_NOSIGNAL);
            if (n <= 0) {
                return false;
            }
            done += static_cast<std::size_t>(n);
        }
        return true;
    }

    /// 收一帧，剥掉长度前缀。超时返回 false。
    bool recv_frame(std::vector<std::uint8_t> &out, int timeout_ms = 2000) {
        std::uint32_t be = 0;
        if (!read_exact(&be, 4, timeout_ms)) {
            return false;
        }
        const std::uint32_t len = ntohl(be);
        out.assign(len, 0);
        if (len == 0) {
            return true;
        }
        return read_exact(out.data(), len, timeout_ms);
    }

    /// 判断连接是否被服务端关闭（读返回 0）
    bool peer_closed(int timeout_ms = 2000) {
        char byte = 0;
        pollfd pfd{fd_, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, timeout_ms);
        if (rc <= 0) {
            return false;
        }
        const ssize_t n = ::recv(fd_, &byte, 1, 0);
        return n == 0;
    }

    /// 读原始字节（Raw 模式测试用，不剥长度前缀）
    bool recv_raw(void *dst, std::size_t len, int timeout_ms = 2000) {
        return read_exact(dst, len, timeout_ms);
    }

private:
    bool read_exact(void *dst, std::size_t len, int timeout_ms) {
        auto *p = static_cast<std::uint8_t *>(dst);
        std::size_t done = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (done < len) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            if (left <= 0) {
                return false;
            }
            pollfd pfd{fd_, POLLIN, 0};
            const int rc = ::poll(&pfd, 1, static_cast<int>(left));
            if (rc <= 0) {
                return false;
            }
            const ssize_t n = ::recv(fd_, p + done, len - done, 0);
            if (n <= 0) {
                return false;
            }
            done += static_cast<std::size_t>(n);
        }
        return true;
    }

    int fd_ = -1;
};

// ---------------------------------------------------------------------------
//  回调收集器（回调在 IO 线程里执行，这里只做计数和简单存储）
// ---------------------------------------------------------------------------
struct Collector {
    std::atomic<int> connects{0};
    std::atomic<int> closes{0};
    std::atomic<int> frames{0};
    std::atomic<std::size_t> last_len{0};
    std::atomic<std::uint8_t> last_byte{0};
    std::atomic<ConnectionId> last_id{0};

    std::mutex mu;
    std::vector<std::vector<std::uint8_t>> payloads; // 需要保留内容时用
};

bool wait_for(const std::atomic<int> &counter, int target, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

TcpServer make_server(std::size_t max_frame = 1U << 20) {
    TcpServer::Options options;
    options.bind_addr = "127.0.0.1";
    options.port = 0; // 内核分配
    options.max_frame_size = max_frame;
    return TcpServer(options);
}

TcpServer make_raw_server(std::size_t max_frame = 1U << 20) {
    TcpServer::Options options;
    options.bind_addr = "127.0.0.1";
    options.port = 0;
    options.framing = TcpServer::Options::Framing::Raw;
    options.max_frame_size = max_frame;
    return TcpServer(options);
}

// ---------------------------------------------------------------------------
//  Raw 模式收集器：记录每块字节 / 回调次数 / 连接事件
// ---------------------------------------------------------------------------
struct RawCollector {
    std::atomic<int> connects{0};
    std::atomic<int> closes{0};
    std::atomic<int> chunks{0};
    std::atomic<std::size_t> bytes{0};
    std::atomic<ConnectionId> id{0};
    std::atomic<bool> accept{true};
    std::atomic<std::size_t> close_thread_hash{0};
    std::atomic<bool> has_close_thread{false};

    std::mutex mu;
    std::vector<std::vector<std::uint8_t>> parts;

    bool on_stream(ConnectionId cid, const std::uint8_t *data, std::size_t len) {
        {
            std::lock_guard<std::mutex> lock(mu);
            parts.emplace_back(data, data + len);
        }
        id.store(cid, std::memory_order_relaxed);
        chunks.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(len, std::memory_order_relaxed);
        return accept.load(std::memory_order_relaxed);
    }

    std::vector<std::uint8_t> cat() {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<std::uint8_t> all;
        for (const auto &p : parts) {
            all.insert(all.end(), p.begin(), p.end());
        }
        return all;
    }
};

bool wait_bytes(const std::atomic<std::size_t> &counter, std::size_t target,
                int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void wire_raw(TcpServer &server, RawCollector &col) {
    server.on_connect([&col](ConnectionId id) {
        col.id.store(id, std::memory_order_relaxed);
        col.connects.fetch_add(1, std::memory_order_relaxed);
    });
    server.on_close([&col](ConnectionId) {
        col.close_thread_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
                                    std::memory_order_relaxed);
        col.has_close_thread.store(true, std::memory_order_release);
        col.closes.fetch_add(1, std::memory_order_relaxed);
    });
    server.on_stream([&col](ConnectionId id, const std::uint8_t *d, std::size_t n) {
        return col.on_stream(id, d, n);
    });
}

// ---------------------------------------------------------------------------
// 1. 启动 / 端口 / 停止 / 幂等
// ---------------------------------------------------------------------------
void test_start_stop() {
    check::begin("start_stop");

    auto server = make_server();
    CHECK_FALSE(server.running());
    CHECK_EQ(server.port(), static_cast<std::uint16_t>(0));

    CHECK_TRUE(server.start());
    CHECK_TRUE(server.running());
    CHECK_TRUE(server.port() != 0); // 内核分配了端口

    const std::uint16_t port = server.port();

    // 能连上
    TestClient client;
    CHECK_TRUE(client.connect_to(port));

    server.stop();
    CHECK_FALSE(server.running());

    server.stop();               // 幂等
    CHECK_FALSE(server.start()); // 不允许重启

    check::end("start_stop");
}

// ---------------------------------------------------------------------------
// 2. 基本收发：客户端发，服务端收，服务端回
// ---------------------------------------------------------------------------
void test_echo() {
    check::begin("echo");

    auto server = make_server();
    Collector col;

    server.on_frame([&](ConnectionId id, const std::uint8_t *data, std::size_t len) {
        col.frames.fetch_add(1);
        col.last_len.store(len);
        col.last_byte.store(len > 0 ? data[0] : 0);
        col.last_id.store(id);
        // 原样回显
        server.send(id, data, len);
    });

    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    const std::uint8_t payload[] = {0xDE, 0xAD, 0xBE, 0xEF};
    CHECK_TRUE(client.send_frame(payload, sizeof(payload)));

    CHECK_TRUE(wait_for(col.frames, 1));
    CHECK_EQ(col.last_len.load(), sizeof(payload));
    CHECK_EQ(static_cast<int>(col.last_byte.load()), 0xDE);

    std::vector<std::uint8_t> echoed;
    CHECK_TRUE(client.recv_frame(echoed));
    CHECK_EQ(echoed.size(), sizeof(payload));
    if (echoed.size() == sizeof(payload)) {
        CHECK_TRUE(std::memcmp(echoed.data(), payload, sizeof(payload)) == 0);
    }

    server.stop();
    check::end("echo");
}

// ---------------------------------------------------------------------------
// 3. 粘包：一次发两帧，服务端必须回调两次
// ---------------------------------------------------------------------------
void test_sticky_packets() {
    check::begin("sticky_packets");

    auto server = make_server();
    Collector col;
    std::mutex mu;
    std::vector<std::uint8_t> received;

    server.on_frame([&](ConnectionId, const std::uint8_t *data, std::size_t len) {
        std::lock_guard<std::mutex> lock(mu);
        received.insert(received.end(), data, data + len);
        col.frames.fetch_add(1);
    });

    CHECK_TRUE(server.start());
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    // 手工拼两帧，一次性发出
    std::vector<std::uint8_t> raw;
    const std::uint8_t a[] = {0xAA, 0xAA};
    const std::uint8_t b[] = {0xBB};
    auto append_frame = [&raw](const std::uint8_t *p, std::size_t n) {
        const std::uint32_t be = htonl(static_cast<std::uint32_t>(n));
        const auto *bp = reinterpret_cast<const std::uint8_t *>(&be);
        raw.insert(raw.end(), bp, bp + 4);
        raw.insert(raw.end(), p, p + n);
    };
    append_frame(a, sizeof(a));
    append_frame(b, sizeof(b));

    CHECK_TRUE(client.send_raw(raw.data(), raw.size()));

    CHECK_TRUE(wait_for(col.frames, 2));
    CHECK_EQ(col.frames.load(), 2); // 必须切成两帧

    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK_EQ(received.size(), std::size_t{3});
        if (received.size() == 3) {
            CHECK_EQ(static_cast<int>(received[0]), 0xAA);
            CHECK_EQ(static_cast<int>(received[2]), 0xBB);
        }
    }

    server.stop();
    check::end("sticky_packets");
}

// ---------------------------------------------------------------------------
// 4. 半包：分两次发一帧，只有拼完整才回调
// ---------------------------------------------------------------------------
void test_partial_packet() {
    check::begin("partial_packet");

    auto server = make_server();
    Collector col;

    server.on_frame([&](ConnectionId, const std::uint8_t *data, std::size_t len) {
        col.frames.fetch_add(1);
        col.last_len.store(len);
        col.last_byte.store(len > 0 ? data[len - 1] : 0);
    });

    CHECK_TRUE(server.start());
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    const std::uint8_t payload[] = {0x11, 0x22, 0x33, 0x44, 0x55};
    const std::uint32_t be = htonl(static_cast<std::uint32_t>(sizeof(payload)));

    std::vector<std::uint8_t> full;
    const auto *bp = reinterpret_cast<const std::uint8_t *>(&be);
    full.insert(full.end(), bp, bp + 4);
    full.insert(full.end(), payload, payload + sizeof(payload));

    // 先发前 2 字节（连长度前缀都没收全）
    CHECK_TRUE(client.send_raw(full.data(), 2));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(col.frames.load(), 0); // 还没完整

    // 再发 3 字节（长度前缀齐了，payload 不够）
    CHECK_TRUE(client.send_raw(full.data() + 2, 3));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(col.frames.load(), 0);

    // 发完剩下的
    CHECK_TRUE(client.send_raw(full.data() + 5, full.size() - 5));
    CHECK_TRUE(wait_for(col.frames, 1));
    CHECK_EQ(col.frames.load(), 1);
    CHECK_EQ(col.last_len.load(), sizeof(payload));
    CHECK_EQ(static_cast<int>(col.last_byte.load()), 0x55);

    server.stop();
    check::end("partial_packet");
}

// ---------------------------------------------------------------------------
// 5. 多连接互不串扰
// ---------------------------------------------------------------------------
void test_multiple_connections() {
    check::begin("multiple_connections");

    auto server = make_server();
    Collector col;
    std::mutex mu;
    std::vector<std::pair<ConnectionId, std::uint8_t>> seen;

    server.on_frame([&](ConnectionId id, const std::uint8_t *data, std::size_t len) {
        std::lock_guard<std::mutex> lock(mu);
        if (len > 0) {
            seen.emplace_back(id, data[0]);
        }
        col.frames.fetch_add(1);
        server.send(id, data, len);
    });

    CHECK_TRUE(server.start());

    constexpr int kClients = 3;
    std::vector<TestClient> clients(kClients);
    for (int i = 0; i < kClients; ++i) {
        CHECK_TRUE(clients[i].connect_to(server.port()));
    }

    // 每个客户端发一个带自己编号的帧
    for (int i = 0; i < kClients; ++i) {
        const std::uint8_t tag = static_cast<std::uint8_t>(0x10 + i);
        CHECK_TRUE(clients[i].send_frame(&tag, 1));
    }

    CHECK_TRUE(wait_for(col.frames, kClients));

    // 每个客户端只收到自己的 tag
    for (int i = 0; i < kClients; ++i) {
        std::vector<std::uint8_t> out;
        CHECK_TRUE(clients[i].recv_frame(out));
        CHECK_EQ(out.size(), std::size_t{1});
        if (out.size() == 1) {
            CHECK_EQ(static_cast<int>(out[0]), 0x10 + i);
        }
    }

    // 三个不同的连接 ID
    {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<ConnectionId> ids;
        for (const auto &item : seen) {
            bool found = false;
            for (auto id : ids) {
                if (id == item.first) {
                    found = true;
                }
            }
            if (!found) {
                ids.push_back(item.first);
            }
        }
        CHECK_EQ(ids.size(), static_cast<std::size_t>(kClients));
    }

    server.stop();
    check::end("multiple_connections");
}

// ---------------------------------------------------------------------------
// 6. 大帧（100 KiB）
// ---------------------------------------------------------------------------
void test_large_frame() {
    check::begin("large_frame");

    auto server = make_server();
    Collector col;
    std::atomic<std::uint64_t> sum{0};

    server.on_frame([&](ConnectionId id, const std::uint8_t *data, std::size_t len) {
        std::uint64_t s = 0;
        for (std::size_t i = 0; i < len; ++i) {
            s += data[i];
        }
        sum.store(s);
        col.frames.fetch_add(1);
        col.last_len.store(len);
        server.send(id, data, len);
    });

    CHECK_TRUE(server.start());
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    constexpr std::size_t kSize = 100 * 1024;
    std::vector<std::uint8_t> big(kSize);
    std::uint64_t expected = 0;
    for (std::size_t i = 0; i < kSize; ++i) {
        big[i] = static_cast<std::uint8_t>(i & 0xFF);
        expected += big[i];
    }

    CHECK_TRUE(client.send_frame(big.data(), big.size()));
    CHECK_TRUE(wait_for(col.frames, 1, 5000));
    CHECK_EQ(col.last_len.load(), kSize);
    CHECK_EQ(sum.load(), expected);

    std::vector<std::uint8_t> echoed;
    CHECK_TRUE(client.recv_frame(echoed, 5000));
    CHECK_EQ(echoed.size(), kSize);
    if (echoed.size() == kSize) {
        CHECK_TRUE(std::memcmp(echoed.data(), big.data(), kSize) == 0);
    }

    server.stop();
    check::end("large_frame");
}

// ---------------------------------------------------------------------------
// 7. 超长帧必须断开连接（防内存攻击）
// ---------------------------------------------------------------------------
void test_oversized_frame_disconnects() {
    check::begin("oversized_frame");

    constexpr std::size_t kMaxFrame = 4096;
    auto server = make_server(kMaxFrame);

    std::atomic<int> closes{0};
    server.on_frame([](ConnectionId, const std::uint8_t *, std::size_t) {});
    server.on_close([&](ConnectionId) { closes.fetch_add(1); });

    CHECK_TRUE(server.start());
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    // 声称要发 1 MiB，超过 max_frame_size
    const std::uint32_t be = htonl(1024 * 1024);
    CHECK_TRUE(client.send_raw(&be, 4));

    // 服务端必须断开
    CHECK_TRUE(client.peer_closed(3000));
    CHECK_TRUE(wait_for(closes, 1, 1000));

    server.stop();
    check::end("oversized_frame");
}

// ---------------------------------------------------------------------------
// 8. 连接 / 断开回调
// ---------------------------------------------------------------------------
void test_connect_close_callbacks() {
    check::begin("connect_close");

    auto server = make_server();
    Collector col;
    server.on_connect([&](ConnectionId) { col.connects.fetch_add(1); });
    server.on_close([&](ConnectionId) { col.closes.fetch_add(1); });

    CHECK_TRUE(server.start());

    {
        TestClient client;
        CHECK_TRUE(client.connect_to(server.port()));
        CHECK_TRUE(wait_for(col.connects, 1));
        CHECK_EQ(col.connects.load(), 1);
    } // 析构 → close

    CHECK_TRUE(wait_for(col.closes, 1));

    server.stop();
    check::end("connect_close");
}

// ---------------------------------------------------------------------------
// 9. 统计
// ---------------------------------------------------------------------------
void test_stats() {
    check::begin("stats");

    auto server = make_server();
    server.on_frame([](ConnectionId, const std::uint8_t *, std::size_t) {});

    CHECK_TRUE(server.start());
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));

    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    CHECK_TRUE(client.send_frame(payload, sizeof(payload)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto stats = server.stats();
    CHECK_EQ(stats.frames_in, std::uint64_t{1});
    CHECK_EQ(stats.bytes_in, std::uint64_t{4 + sizeof(payload)}); // 含长度前缀
    CHECK_TRUE(stats.connections == 1);
    CHECK_EQ(stats.accepted, std::uint64_t{1});

    server.stop();
    check::end("stats");
}

// ---------------------------------------------------------------------------
// 10. 慢客户端：连上但不读数据，写缓冲必须被限制住
//
//     场景：客户端只连不读 → 内核发送缓冲很快填满 → 剩下的积压在 wbuf。
//     不设上限的话，wbuf 会无限增长直到 OOM。
//
//     期望：某个 send() 返回 false（被拒），连接被断开，
//           stats().write_overflow 累加。
// ---------------------------------------------------------------------------
void test_slow_client_overflow() {
    check::begin("slow_client_overflow");

    TcpServer::Options options;
    options.bind_addr = "127.0.0.1";
    options.port = 0;
    options.max_write_buffer_bytes = 256 * 1024; // 上限压小，测试才跑得快

    TcpServer server(options);

    std::atomic<int> connects{0};
    std::atomic<int> closes{0};
    std::atomic<ConnectionId> client_id{0};

    server.on_connect([&](ConnectionId id) {
        client_id.store(id);
        connects.fetch_add(1);
    });
    server.on_close([&](ConnectionId) { closes.fetch_add(1); });
    server.on_frame([](ConnectionId, const std::uint8_t *, std::size_t) {});

    CHECK_TRUE(server.start());

    // 只连不读 —— 这就是"慢客户端"
    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(connects, 1));

    const ConnectionId id = client_id.load();
    CHECK_TRUE(id != 0);

    // 一直推 1 MiB，直到被服务端拒绝
    const std::size_t chunk = 1024 * 1024;
    std::vector<std::uint8_t> big(chunk, 0xAB);

    bool rejected = false;
    int attempts = 0;
    for (int i = 0; i < 100; ++i) {
        ++attempts;
        if (!server.send(id, big.data(), big.size())) {
            rejected = true;
            break;
        }
    }

    CHECK_TRUE(rejected);       // 必须被拒，而不是一直收下去
    CHECK_TRUE(attempts < 100); // 是"提前被拒"，不是跑满循环才失败

    // 连接应该被断开
    CHECK_TRUE(wait_for(closes, 1, 3000));
    CHECK_EQ(server.stats().write_overflow, std::uint64_t{1});
    CHECK_EQ(server.stats().connections, std::size_t{0});

    server.stop();
    check::end("slow_client_overflow");
}

// ===========================================================================
//  M3.2.7：Raw 帧模式 + 跨线程 close()（A1–A10）
// ===========================================================================

// A2/A3/A8：Raw 下字节原样、按序到达；不剥前缀、不拼帧；max_frame_size 不生效
void test_raw_stream() {
    if (!check::selected("raw_stream")) {
        return;
    }
    check::begin("raw_stream");

    auto server = make_raw_server(8); // 故意小于数据：Raw 下应忽略 max_frame_size
    RawCollector col;
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));

    // 前 4 字节看起来像长度前缀（5），但 Raw 模式必须原样交给上层
    const std::vector<std::uint8_t> data = {0x00, 0x00, 0x00, 0x05, 'h', 'e',
                                            'l',  'l',  'o',  0xDE, 0xAD, 0xBE, 0xEF};
    CHECK_TRUE(client.send_raw(data.data(), data.size()));
    CHECK_TRUE(wait_bytes(col.bytes, data.size()));

    // 再发一段：验证顺序、无丢无重（不承诺 on_stream 回调次数）
    const std::vector<std::uint8_t> data2 = {'A', 'B', 'C'};
    CHECK_TRUE(client.send_raw(data2.data(), data2.size()));
    CHECK_TRUE(wait_bytes(col.bytes, data.size() + data2.size()));

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::vector<std::uint8_t> expect = data;
    expect.insert(expect.end(), data2.begin(), data2.end());
    const auto got = col.cat();
    CHECK_EQ(got.size(), expect.size());
    CHECK_TRUE(got == expect);

    const auto st = server.stats();
    CHECK_EQ(st.bytes_in, static_cast<std::uint64_t>(expect.size()));
    CHECK_EQ(st.frames_in, static_cast<std::uint64_t>(col.chunks.load()));
    CHECK_EQ(st.connections, std::size_t{1});

    client.close();
    CHECK_TRUE(wait_for(col.closes, 1));
    server.stop();
    check::end("raw_stream");
}

// A4/A9：Raw 下 send 原样发（不加前缀）；len==0 no-op；frames_out/bytes_out 语义
void test_raw_send() {
    if (!check::selected("raw_send")) {
        return;
    }
    check::begin("raw_send");

    auto server = make_raw_server();
    RawCollector col;
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));
    const ConnectionId id = col.id.load();
    CHECK_TRUE(id != 0);

    // 故意带一个像 4 字节长度前缀的开头：客户端必须原样收到
    const std::vector<std::uint8_t> msg = {0x00, 0x00, 0x00, 0x07, 'a', 'b', 'c'};
    CHECK_TRUE(server.send(id, msg.data(), msg.size()));
    std::vector<std::uint8_t> got(msg.size(), 0);
    CHECK_TRUE(client.recv_raw(got.data(), got.size()));
    CHECK_TRUE(got == msg);

    const auto st1 = server.stats();
    CHECK_EQ(st1.bytes_out, static_cast<std::uint64_t>(msg.size()));
    CHECK_EQ(st1.frames_out, std::uint64_t{1});

    // len == 0：no-op、返回 true、不改 bytes_out/frames_out
    CHECK_TRUE(server.send(id, nullptr, 0));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto st2 = server.stats();
    CHECK_EQ(st2.bytes_out, st1.bytes_out);
    CHECK_EQ(st2.frames_out, st1.frames_out);

    // 连接仍然可用
    const char ok[] = {'O', 'K'};
    CHECK_TRUE(server.send(id, ok, 2));
    char buf[2] = {0, 0};
    CHECK_TRUE(client.recv_raw(buf, 2));
    CHECK_TRUE(buf[0] == 'O' && buf[1] == 'K');

    // 未知连接
    CHECK_FALSE(server.send(999999, ok, 2));

    client.close();
    CHECK_TRUE(wait_for(col.closes, 1));
    server.stop();
    check::end("raw_send");
}

// A5：on_stream 返回 false → 关闭连接、on_close 恰好一次
void test_raw_reject() {
    if (!check::selected("raw_reject")) {
        return;
    }
    check::begin("raw_reject");

    auto server = make_raw_server();
    RawCollector col;
    col.accept.store(false);
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));

    const char x = 'x';
    CHECK_TRUE(client.send_raw(&x, 1));
    CHECK_TRUE(wait_for(col.closes, 1, 1000));
    CHECK_TRUE(client.peer_closed());
    CHECK_EQ(col.closes.load(), 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(col.closes.load(), 1); // 不重复回调
    CHECK_EQ(server.stats().closed, std::uint64_t{1});
    CHECK_EQ(server.stats().connections, std::size_t{0});

    server.stop();
    check::end("raw_reject");
}

// A7：Raw 模式必须设置 on_stream + on_connect + on_close；LengthPrefix 不要求
void test_raw_handlers() {
    if (!check::selected("raw_handlers")) {
        return;
    }
    check::begin("raw_handlers");

    // 默认 framing 必须是 LengthPrefix（C2：M3.1 行为不变）
    {
        TcpServer::Options def;
        CHECK_TRUE(def.framing == TcpServer::Options::Framing::LengthPrefix);
    }

    const auto try_start = [](bool stream, bool connect, bool close, bool frame) {
        auto server = make_raw_server();
        if (frame) {
            server.on_frame([](ConnectionId, const std::uint8_t *, std::size_t) {});
        }
        if (stream) {
            server.on_stream([](ConnectionId, const std::uint8_t *, std::size_t) { return true; });
        }
        if (connect) {
            server.on_connect([](ConnectionId) {});
        }
        if (close) {
            server.on_close([](ConnectionId) {});
        }
        const bool ok = server.start();
        if (ok) {
            server.stop();
        }
        return ok;
    };

    CHECK_TRUE(try_start(true, true, true, false));
    CHECK_FALSE(try_start(false, true, true, false)); // 缺 on_stream
    CHECK_FALSE(try_start(true, false, true, false)); // 缺 on_connect
    CHECK_FALSE(try_start(true, true, false, false)); // 缺 on_close
    CHECK_FALSE(try_start(false, true, true, true));  // 只设 on_frame 不够

    // 失败不消耗"只能启动一次"：补齐回调后允许重试成功
    {
        auto server = make_raw_server();
        server.on_stream([](ConnectionId, const std::uint8_t *, std::size_t) { return true; });
        CHECK_FALSE(server.start());
        server.on_connect([](ConnectionId) {});
        server.on_close([](ConnectionId) {});
        CHECK_TRUE(server.start());
        server.stop();
    }

    // LengthPrefix 模式保持 M3.1 行为：不要求任何 handler
    {
        TcpServer::Options options;
        options.bind_addr = "127.0.0.1";
        options.port = 0;
        TcpServer server(options);
        CHECK_TRUE(server.start());
        server.stop();
    }

    check::end("raw_handlers");
}

// A6：跨线程 close：≤1s 内关闭（实际 ≤ 一个 epoll 超时）、回调一次、重复/未知 id 安全
void test_close_thread() {
    if (!check::selected("close_thread")) {
        return;
    }
    check::begin("close_thread");

    auto server = make_raw_server();
    RawCollector col;
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));
    const ConnectionId id = col.id.load();
    CHECK_TRUE(id != 0);

    const auto t0 = std::chrono::steady_clock::now();
    server.close(id);
    CHECK_TRUE(wait_for(col.closes, 1, 1000));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    CHECK_TRUE(elapsed_ms < 1000);
    CHECK_TRUE(client.peer_closed());
    CHECK_EQ(col.closes.load(), 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(server.stats().closed, std::uint64_t{1});
    CHECK_EQ(server.stats().connections, std::size_t{0});

    // 重复 close：安全，不重复回调；未知 id：no-op
    server.close(id);
    server.close(999999);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_EQ(col.closes.load(), 1);

    // 服务端仍可接受新连接；用旧 id 调 close 不能误杀新连接
    TestClient c2;
    CHECK_TRUE(c2.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 2));
    CHECK_EQ(server.stats().connections, std::size_t{1});
    server.close(id);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(server.stats().connections, std::size_t{1});
    const char z = 'Z';
    CHECK_TRUE(server.send(col.id.load(), &z, 1));
    char got = 0;
    CHECK_TRUE(c2.recv_raw(&got, 1));
    CHECK_TRUE(got == 'Z');

    c2.close();
    CHECK_TRUE(wait_for(col.closes, 2));

    server.stop();
    check::end("close_thread");
}

// A10：Raw 下 stop() 关闭所有连接、不 hang、可重复调用
void test_raw_stop() {
    if (!check::selected("raw_stop")) {
        return;
    }
    check::begin("raw_stop");

    auto server = make_raw_server();
    RawCollector col;
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));

    server.stop();
    CHECK_FALSE(server.running());
    CHECK_TRUE(wait_for(col.closes, 1));
    CHECK_TRUE(client.peer_closed());
    // stop() 在调用线程（这里主线程）回调 on_close（ARCHITECTURE 的线程契约）
    CHECK_TRUE(col.has_close_thread.load());
    CHECK_EQ(col.close_thread_hash.load(),
             std::hash<std::thread::id>{}(std::this_thread::get_id()));
    server.stop(); // 幂等

    check::end("raw_stop");
}

// 回调在锁外：在 on_stream 里直接 send —— 若实现持锁回调会死锁
void test_raw_callback_send() {
    if (!check::selected("raw_callback")) {
        return;
    }
    check::begin("raw_callback");

    auto server = make_raw_server();
    RawCollector col;
    wire_raw(server, col);
    server.on_stream([&server, &col](ConnectionId id, const std::uint8_t *d, std::size_t n) {
        const bool accepted = col.on_stream(id, d, n);
        if (n == 4 && std::memcmp(d, "ping", 4) == 0) {
            server.send(id, "pong", 4);
        }
        return accepted;
    });
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));
    CHECK_TRUE(client.send_raw("ping", 4));

    char buf[4] = {0, 0, 0, 0};
    CHECK_TRUE(client.recv_raw(buf, 4, 2000));
    CHECK_TRUE(std::memcmp(buf, "pong", 4) == 0);
    CHECK_TRUE(wait_bytes(col.bytes, 4));

    client.close();
    CHECK_TRUE(wait_for(col.closes, 1));
    server.stop();
    check::end("raw_callback");
}

// 多连接隔离：A 的字节/关闭不影响 B
void test_raw_multi() {
    if (!check::selected("raw_multi")) {
        return;
    }
    check::begin("raw_multi");

    auto server = make_raw_server();
    std::atomic<int> connects{0};
    std::atomic<int> closes{0};
    std::mutex mu;
    std::vector<ConnectionId> ids;
    std::map<ConnectionId, std::vector<std::uint8_t>> parts;

    server.on_connect([&](ConnectionId id) {
        std::lock_guard<std::mutex> lock(mu);
        ids.push_back(id);
        connects.fetch_add(1, std::memory_order_relaxed);
    });
    server.on_close([&](ConnectionId) { closes.fetch_add(1, std::memory_order_relaxed); });
    server.on_stream([&](ConnectionId id, const std::uint8_t *d, std::size_t n) {
        std::lock_guard<std::mutex> lock(mu);
        auto &v = parts[id];
        v.insert(v.end(), d, d + n);
        return true;
    });
    CHECK_TRUE(server.start());

    TestClient a;
    TestClient b;
    CHECK_TRUE(a.connect_to(server.port()));
    CHECK_TRUE(b.connect_to(server.port()));
    CHECK_TRUE(wait_for(connects, 2));

    ConnectionId id_a = 0;
    ConnectionId id_b = 0;
    {
        std::lock_guard<std::mutex> lock(mu);
        id_a = ids[0];
        id_b = ids[1];
    }

    CHECK_TRUE(a.send_raw("AAA", 3));
    CHECK_TRUE(b.send_raw("BBBB", 4));

    const auto wait_parts = [&](std::size_t na, std::size_t nb) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            std::lock_guard<std::mutex> lock(mu);
            if (parts[id_a].size() >= na && parts[id_b].size() >= nb) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    CHECK_TRUE(wait_parts(3, 4));

    a.close();
    CHECK_TRUE(wait_for(closes, 1));
    CHECK_TRUE(b.send_raw("CC", 2));
    CHECK_TRUE(wait_parts(3, 6));

    {
        std::lock_guard<std::mutex> lock(mu);
        const std::string sa(parts[id_a].begin(), parts[id_a].end());
        const std::string sb(parts[id_b].begin(), parts[id_b].end());
        CHECK_EQ(sa, std::string("AAA"));
        CHECK_EQ(sb, std::string("BBBBCC"));
    }
    CHECK_EQ(server.stats().connections, std::size_t{1});

    b.close();
    CHECK_TRUE(wait_for(closes, 2));
    server.stop();
    check::end("raw_multi");
}

// pending close 存在时立即 stop：不 hang、on_close 不重复
void test_raw_stop_pending() {
    if (!check::selected("raw_stop_pending")) {
        return;
    }
    check::begin("raw_stop_pending");

    auto server = make_raw_server();
    RawCollector col;
    wire_raw(server, col);
    CHECK_TRUE(server.start());

    TestClient client;
    CHECK_TRUE(client.connect_to(server.port()));
    CHECK_TRUE(wait_for(col.connects, 1));
    const ConnectionId id = col.id.load();
    CHECK_TRUE(id != 0);

    server.close(id); // 先挂一个 pending close
    const auto t0 = std::chrono::steady_clock::now();
    server.stop(); // 紧接着 stop：不得 hang
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    CHECK_TRUE(ms < 1000);
    CHECK_FALSE(server.running());
    CHECK_TRUE(wait_for(col.closes, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(col.closes.load(), 1);
    server.stop(); // 幂等

    check::end("raw_stop_pending");
}

} // namespace

int main(int argc, char **argv) {
    check::g_filter = (argc > 1) ? argv[1] : nullptr;

    if (check::selected("start_stop")) {
        test_start_stop();
    }
    if (check::selected("echo")) {
        test_echo();
    }
    if (check::selected("sticky")) {
        test_sticky_packets();
    }
    if (check::selected("partial")) {
        test_partial_packet();
    }
    if (check::selected("multiple")) {
        test_multiple_connections();
    }
    if (check::selected("large")) {
        test_large_frame();
    }
    if (check::selected("oversized")) {
        test_oversized_frame_disconnects();
    }
    if (check::selected("connect_close")) {
        test_connect_close_callbacks();
    }
    if (check::selected("stats")) {
        test_stats();
    }
    if (check::selected("slow_client")) {
        test_slow_client_overflow();
    }
    if (check::selected("raw_stream")) {
        test_raw_stream();
    }
    if (check::selected("raw_send")) {
        test_raw_send();
    }
    if (check::selected("raw_reject")) {
        test_raw_reject();
    }
    if (check::selected("raw_handlers")) {
        test_raw_handlers();
    }
    if (check::selected("close_thread")) {
        test_close_thread();
    }
    if (check::selected("raw_stop")) {
        test_raw_stop();
    }
    if (check::selected("raw_callback")) {
        test_raw_callback_send();
    }
    if (check::selected("raw_multi")) {
        test_raw_multi();
    }
    if (check::selected("raw_stop_pending")) {
        test_raw_stop_pending();
    }

    return check::summary();
}