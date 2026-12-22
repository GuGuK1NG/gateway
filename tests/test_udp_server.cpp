// UdpServer 验收测试（真实 UDP loopback；不依赖 vcan）
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_udp_server
//   ~/build/debug/tests/test_udp_server endpoint
//
// 对应验收：docs/M3.2.8_UDP传输讨论.md A60（网层）

#include "gateway/net/udp_server.h"
#include "gateway/base/peer_id.h"

#include "check.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using gateway::base::PeerId;
using gateway::base::TransportKind;
using gateway::net::UdpServer;

namespace {

constexpr std::uint32_t kLoopback = 0x7F000001u; // 127.0.0.1（主机序）

// ---------------------------------------------------------------------------
//  原始 UDP 对端（测试用）：绑定 127.0.0.1:0
// ---------------------------------------------------------------------------
class RawUdp {
public:
    RawUdp() {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) {
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        addr.sin_addr.s_addr = htonl(kLoopback);
        if (::bind(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        sockaddr_in actual{};
        socklen_t len = sizeof(actual);
        if (::getsockname(fd_, reinterpret_cast<sockaddr *>(&actual), &len) == 0) {
            port_ = ntohs(actual.sin_port);
        }
    }

    ~RawUdp() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    RawUdp(const RawUdp &) = delete;
    RawUdp &operator=(const RawUdp &) = delete;

    bool ok() const noexcept { return fd_ >= 0; }
    std::uint16_t port() const noexcept { return port_; }

    bool send_to(std::uint16_t port, const std::uint8_t *data, std::size_t len) {
        if (fd_ < 0) {
            return false;
        }
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = htonl(kLoopback);
        const ssize_t n = ::sendto(fd_, data, len, 0,
                                   reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
        return n == static_cast<ssize_t>(len);
    }

    ssize_t recv_from(std::uint8_t *buf, std::size_t cap, int timeout_ms) {
        if (fd_ < 0) {
            return -1;
        }
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        return ::recvfrom(fd_, buf, cap, 0, nullptr, nullptr);
    }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

PeerId peer_of_port(std::uint16_t port) {
    return gateway::net::make_udp_peer_id(kLoopback, port);
}

// ---------------------------------------------------------------------------
//  handler 捕获：回调在接收线程，测试线程只读快照
// ---------------------------------------------------------------------------
struct Captured {
    PeerId peer = 0;
    std::vector<std::uint8_t> data;
};

class Capture {
public:
    void push(PeerId peer, const std::uint8_t *data, std::size_t len) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            Captured c;
            c.peer = peer;
            c.data.assign(data, data + len);
            items_.push_back(std::move(c));
        }
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return items_.size();
    }

    Captured get(std::size_t index) const {
        std::lock_guard<std::mutex> lock(mu_);
        return index < items_.size() ? items_[index] : Captured{};
    }

    bool wait_for(std::size_t n, int timeout_ms = 1500) const {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (size() >= n) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return size() >= n;
    }

private:
    mutable std::mutex mu_;
    std::vector<Captured> items_;
};

UdpServer::DatagramHandler capture_handler(Capture &cap) {
    return [&cap](PeerId peer, const std::uint8_t *data, std::size_t len) {
        cap.push(peer, data, len);
    };
}

UdpServer::Options loopback_options() {
    UdpServer::Options o;
    o.bind_addr = "127.0.0.1";
    o.port = 0;
    return o;
}

// ===========================================================================
//  endpoint 编解码
// ===========================================================================
void test_endpoint() {
    if (!check::selected("endpoint")) {
        return;
    }
    check::begin("endpoint");

    const PeerId p = gateway::net::make_udp_peer_id(kLoopback, 30501);
    CHECK_TRUE(gateway::base::transport_of(p) == TransportKind::Udp);

    std::uint32_t ip = 0;
    std::uint16_t port = 0;
    CHECK_TRUE(gateway::net::udp_endpoint_of(p, ip, port));
    CHECK_EQ(ip, kLoopback);
    CHECK_EQ(port, std::uint16_t{30501});

    CHECK_TRUE(gateway::net::udp_endpoint_of(
        gateway::net::make_udp_peer_id(0xC0A80102u, 12345), ip, port));
    CHECK_EQ(ip, 0xC0A80102u);
    CHECK_EQ(port, std::uint16_t{12345});

    CHECK_FALSE(gateway::net::udp_endpoint_of(
        gateway::base::make_peer_id(TransportKind::Tcp, 7), ip, port));
    CHECK_FALSE(gateway::net::udp_endpoint_of(gateway::base::kInvalidPeerId, ip, port));
    CHECK_FALSE(gateway::net::udp_endpoint_of(
        gateway::net::make_udp_peer_id(kLoopback, 0), ip, port));
    // 高 8 位（48..55）不为 0：非法 endpoint key
    CHECK_FALSE(gateway::net::udp_endpoint_of(
        gateway::base::make_peer_id(
            TransportKind::Udp, (static_cast<std::uint64_t>(1) << 48) | 1234),
        ip, port));

    check::end("endpoint");
}

// ===========================================================================
//  启动/停止/一次性/参数校验
// ===========================================================================
void test_start_stop() {
    if (!check::selected("start_stop")) {
        return;
    }
    check::begin("start_stop");

    {
        UdpServer srv(loopback_options());
        CHECK_FALSE(srv.running());
        CHECK_EQ(srv.port(), std::uint16_t{0});

        // 没设 handler → 拒绝
        CHECK_FALSE(srv.start());
        CHECK_FALSE(srv.error().empty());
        srv.stop(); // 未启动也安全

        Capture cap;
        srv.on_datagram(capture_handler(cap));
        CHECK_TRUE(srv.start());
        CHECK_TRUE(srv.running());
        CHECK_TRUE(srv.port() != 0);

        CHECK_FALSE(srv.start()); // 成功后 one-shot
        CHECK_TRUE(srv.error().find("already") != std::string::npos);

        srv.stop();
        CHECK_FALSE(srv.running());
        CHECK_EQ(srv.port(), std::uint16_t{0});
        srv.stop(); // 幂等
        CHECK_FALSE(srv.start()); // 已成功启动过，stop 后也不能重启
    }

    // 参数校验
    {
        UdpServer::Options o = loopback_options();
        o.max_datagram_size = 15;
        UdpServer srv(o);
        Capture cap;
        srv.on_datagram(capture_handler(cap));
        CHECK_FALSE(srv.start());
        CHECK_TRUE(srv.error().find("max_datagram_size") != std::string::npos);
    }
    {
        UdpServer::Options o = loopback_options();
        o.recv_timeout_ms = 0;
        UdpServer srv(o);
        Capture cap;
        srv.on_datagram(capture_handler(cap));
        CHECK_FALSE(srv.start());
        CHECK_TRUE(srv.error().find("recv_timeout_ms") != std::string::npos);
    }
    {
        UdpServer::Options o = loopback_options();
        o.bind_addr = "not_an_ip";
        UdpServer srv(o);
        Capture cap;
        srv.on_datagram(capture_handler(cap));
        CHECK_FALSE(srv.start());
        CHECK_FALSE(srv.error().empty());
        srv.stop();
    }

    // 启动后不允许换 handler；原 handler 继续生效
    {
        RawUdp tx;
        CHECK_TRUE(tx.ok());
        UdpServer srv(loopback_options());
        Capture first;
        std::atomic<int> second_calls{0};
        srv.on_datagram(capture_handler(first));
        CHECK_TRUE(srv.start());
        srv.on_datagram([&second_calls](PeerId, const std::uint8_t *, std::size_t) {
            ++second_calls;
        });
        CHECK_TRUE(srv.error().find("cannot change") != std::string::npos);

        std::uint8_t msg[16]{};
        msg[0] = 0x12;
        CHECK_TRUE(tx.send_to(srv.port(), msg, sizeof(msg)));
        CHECK_TRUE(first.wait_for(1));
        CHECK_EQ(first.size(), std::size_t{1});
        CHECK_EQ(second_calls.load(), 0); // 运行中更换 handler 被拒绝，原 handler 仍生效
        srv.stop();
    }

    check::end("start_stop");
}

// ===========================================================================
//  send 路径 + 统计
// ===========================================================================
void test_send() {
    if (!check::selected("send")) {
        return;
    }
    check::begin("send");

    RawUdp rx;
    CHECK_TRUE(rx.ok());
    UdpServer srv(loopback_options());
    Capture cap;
    srv.on_datagram(capture_handler(cap));
    CHECK_TRUE(srv.start());

    const PeerId peer = peer_of_port(rx.port());
    const std::uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 0xA5};
    CHECK_TRUE(srv.send(peer, data, sizeof(data)));
    CHECK_EQ(srv.stats().tx_datagrams, std::uint64_t{1});

    std::uint8_t buf[64]{};
    CHECK_EQ(rx.recv_from(buf, sizeof(buf), 1000), static_cast<ssize_t>(sizeof(data)));
    CHECK_TRUE(std::memcmp(buf, data, sizeof(data)) == 0);

    CHECK_FALSE(srv.send(gateway::base::make_peer_id(TransportKind::Tcp, 1),
                         data, sizeof(data)));
    CHECK_FALSE(srv.send(peer, nullptr, 4));
    CHECK_FALSE(srv.send(peer, data, 0));
    CHECK_FALSE(srv.send(gateway::net::make_udp_peer_id(kLoopback, 0),
                         data, sizeof(data)));
    CHECK_EQ(srv.stats().tx_datagrams, std::uint64_t{1});

    srv.stop();
    CHECK_FALSE(srv.send(peer, data, sizeof(data)));
    CHECK_EQ(srv.stats().tx_datagrams, std::uint64_t{1});

    check::end("send");
}

// ===========================================================================
//  recv 路径 + 源 PeerId + 多客户端
// ===========================================================================
void test_recv() {
    if (!check::selected("recv")) {
        return;
    }
    check::begin("recv");

    RawUdp tx1;
    RawUdp tx2;
    CHECK_TRUE(tx1.ok());
    CHECK_TRUE(tx2.ok());

    UdpServer srv(loopback_options());
    Capture cap;
    srv.on_datagram(capture_handler(cap));
    CHECK_TRUE(srv.start());

    std::uint8_t msg1[16]{};
    msg1[0] = 0x11;
    msg1[15] = 0xE1;
    CHECK_TRUE(tx1.send_to(srv.port(), msg1, sizeof(msg1)));
    CHECK_TRUE(cap.wait_for(1));

    Captured c1 = cap.get(0);
    CHECK_EQ(c1.peer, peer_of_port(tx1.port()));
    CHECK_EQ(c1.data.size(), sizeof(msg1));
    CHECK_TRUE(c1.data == std::vector<std::uint8_t>(msg1, msg1 + sizeof(msg1)));

    // 第二个源 endpoint：PeerId 不同、数据不同
    std::uint8_t msg2[20]{};
    msg2[0] = 0x22;
    CHECK_TRUE(tx2.send_to(srv.port(), msg2, sizeof(msg2)));
    CHECK_TRUE(cap.wait_for(2));
    Captured c2 = cap.get(1);
    CHECK_EQ(c2.peer, peer_of_port(tx2.port()));
    CHECK_TRUE(c2.peer != c1.peer);
    CHECK_EQ(c2.data.size(), sizeof(msg2));
    CHECK_TRUE(c2.data == std::vector<std::uint8_t>(msg2, msg2 + sizeof(msg2)));

    // 16 字节（SOME/IP 头大小、空 payload）是合法 datagram；UdpServer 不解析
    std::uint8_t empty_payload[16]{};
    CHECK_TRUE(tx1.send_to(srv.port(), empty_payload, sizeof(empty_payload)));
    CHECK_TRUE(cap.wait_for(3));
    CHECK_EQ(cap.get(2).data.size(), std::size_t{16});

    CHECK_EQ(srv.stats().rx_datagrams, std::uint64_t{3});
    CHECK_EQ(srv.stats().rx_errors, std::uint64_t{0});
    CHECK_EQ(srv.stats().oversize_dropped, std::uint64_t{0});

    srv.stop();
    check::end("recv");
}

// ===========================================================================
//  超限 / 截断 → oversize_dropped，不回调
// ===========================================================================
void test_oversize() {
    if (!check::selected("oversize")) {
        return;
    }
    check::begin("oversize");

    RawUdp tx;
    CHECK_TRUE(tx.ok());

    UdpServer::Options o = loopback_options();
    o.max_datagram_size = 32;
    UdpServer srv(o);
    Capture cap;
    srv.on_datagram(capture_handler(cap));
    CHECK_TRUE(srv.start());

    std::uint8_t big[33];
    std::memset(big, 0xAA, sizeof(big));
    CHECK_TRUE(tx.send_to(srv.port(), big, sizeof(big)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(cap.size(), std::size_t{0});
    CHECK_EQ(srv.stats().rx_datagrams, std::uint64_t{0});
    CHECK_EQ(srv.stats().oversize_dropped, std::uint64_t{1});

    // 恰好等于上限：合法
    std::uint8_t exact[32];
    std::memset(exact, 0x55, sizeof(exact));
    CHECK_TRUE(tx.send_to(srv.port(), exact, sizeof(exact)));
    CHECK_TRUE(cap.wait_for(1));
    CHECK_EQ(cap.get(0).data.size(), std::size_t{32});
    CHECK_EQ(srv.stats().rx_datagrams, std::uint64_t{1});
    CHECK_EQ(srv.stats().oversize_dropped, std::uint64_t{1});

    srv.stop();
    check::end("oversize");
}

// ===========================================================================
//  stats() 快照/累计
// ===========================================================================
void test_stats() {
    if (!check::selected("stats")) {
        return;
    }
    check::begin("stats");

    RawUdp rx;
    CHECK_TRUE(rx.ok());

    UdpServer srv(loopback_options());
    Capture cap;
    srv.on_datagram(capture_handler(cap));

    UdpServer::Stats st = srv.stats();
    CHECK_EQ(st.rx_datagrams, std::uint64_t{0});
    CHECK_EQ(st.rx_errors, std::uint64_t{0});
    CHECK_EQ(st.tx_datagrams, std::uint64_t{0});
    CHECK_EQ(st.oversize_dropped, std::uint64_t{0});

    CHECK_TRUE(srv.start());
    std::uint8_t msg[16]{};
    msg[0] = 0x33;
    CHECK_TRUE(peer_of_port(rx.port()) != 0);
    CHECK_TRUE(rx.send_to(srv.port(), msg, sizeof(msg)));
    CHECK_TRUE(cap.wait_for(1));

    std::uint8_t out[16]{};
    out[0] = 0x44;
    CHECK_TRUE(srv.send(peer_of_port(rx.port()), out, sizeof(out)));

    st = srv.stats();
    CHECK_EQ(st.rx_datagrams, std::uint64_t{1});
    CHECK_EQ(st.tx_datagrams, std::uint64_t{1});
    CHECK_EQ(st.rx_errors, std::uint64_t{0});
    CHECK_EQ(st.oversize_dropped, std::uint64_t{0});

    srv.stop();
    st = srv.stats(); // stop 后保留最终值
    CHECK_EQ(st.rx_datagrams, std::uint64_t{1});
    CHECK_EQ(st.tx_datagrams, std::uint64_t{1});

    check::end("stats");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 1) {
        check::g_filter = argv[1];
    }

    test_endpoint();
    test_start_stop();
    test_send();
    test_recv();
    test_oversize();
    test_stats();

    return check::summary();
}
