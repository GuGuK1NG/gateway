// SPDX-License-Identifier: MIT
//
//  demo_can_gateway —— 把已完成的模块串成一条真实数据通路
//
//  最终形态（上板后）：
//
//    真实 ECU ──CAN──► RK3568 can0 ──► SocketCan ──► CanCollector
//                                                          │
//                                                          ▼
//                                                   SpscQueue<CanFrame>
//                                                          │
//                                                          ▼
//                                              主循环：DBC 解码 + 统计
//
//  现在（没有板子）：
//
//    模拟器线程 ──► vcan0 ──► 同一条链路（代码一行不改）
//
//  用法：
//    ./demo_can_gateway --iface vcan0 --dbc tests/data/sample.dbc --simulate
//    ./demo_can_gateway --iface vcan0 --dbc tests/data/sample.dbc   # 用 cansend 手动发
//    ./demo_can_gateway --iface can0  --dbc vehicle.dbc             # 上板后
//
//  参数：
//    --iface <名字>     CAN 接口，默认 vcan0
//    --dbc <路径>       DBC 文件，必填
//    --simulate         启动内置模拟 ECU（自己发帧，无需第二节点）
//    --period <毫秒>    模拟器发帧周期，默认 10ms
//    --duration <秒>    运行多久后自动退出，默认 0（一直跑到 Ctrl+C）

#include "gateway/base/spsc_queue.h"
#include "gateway/can/can_collector.h"
#include "gateway/can/dbc.h"
#include "gateway/can/frame_sink.h"
#include "gateway/can/socketcan.h"
#include "gateway/net/tcp_server.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <memory>
#include <mutex>
#include <vector>
#include <algorithm>

namespace {

constexpr std::size_t kQueueCapacity = 1024;

std::atomic<bool> g_stop{false};

void on_signal(int) {
    // 信号处理函数里只做最简单的赋值
    g_stop.store(true, std::memory_order_relaxed);
}

void print_usage(const char *prog) {
    std::printf("用法: %s --dbc <file> [--iface vcan0] [--simulate] [--period 10] [--duration 0]\n",
                prog);
    std::printf("\n");
    std::printf("  --iface     CAN 接口名（默认 vcan0；上板改成 can0）\n");
    std::printf("  --dbc       DBC 文件路径（必填）\n");
    std::printf("  --simulate  启动内置模拟 ECU，不需要第二节点\n");
    std::printf("  --period    模拟器发帧周期，单位毫秒（默认 10）\n");
    std::printf("  --sample-every  每多少帧打印一次解码样例（默认 100，0 表示只打第一次）\n");
    std::printf("  --duration  运行秒数，0 表示一直运行（默认 0）\n");
}

// ---------------------------------------------------------------------------
//  模拟 ECU：按 sample.dbc 的定义周期性发帧
//
//  注意这里要手工「编码」，正好和 decode() 是反过程——
//  写这个的部分能帮你确认真的理解了两种字节序。
// ---------------------------------------------------------------------------
void run_simulator(gateway::can::SocketCan &tx, unsigned period_ms) {
    using clock = std::chrono::steady_clock;

    std::uint32_t tick = 0;
    auto next = clock::now();

    while (!g_stop.load(std::memory_order_relaxed)) {
        // ---- 帧 1000: EngineData ----
        // EngineSpeed : 0|16@1+ (0.25,0)   → raw 0..6000 循环
        // CoolantTemp : 16|8@1- (1,-40)    → raw -20..100 循环（有符号）
        gateway::can::CanFrame engine;
        engine.id = 1000;
        engine.dlc = 8;

        const std::uint32_t speed_raw = (tick * 50) % 6000;      // 0..5950
        engine.data[0] = static_cast<std::uint8_t>(speed_raw & 0xFF);
        engine.data[1] = static_cast<std::uint8_t>((speed_raw >> 8) & 0xFF);
        // Intel 8 位有符号：直接放补码
        const int temp_raw = static_cast<int>(tick % 120) - 20;  // -20..99
        engine.data[2] = static_cast<std::uint8_t>(static_cast<std::int8_t>(temp_raw));
        tx.send(engine);

        // ---- 帧 1024: VehicleSpeed ----
        // WheelSpeed : 7|16@0+ (0.01,0)  → Motorola！高字节在 byte0
        // BrakeActive: 20|1@1+           → bit20 = byte2 的 bit4
        gateway::can::CanFrame vehicle;
        vehicle.id = 1024;
        vehicle.dlc = 8;

        const std::uint32_t wheel_raw = (tick * 20) % 25000;     // 0..24980 → 0..249.8 km/h
        vehicle.data[0] = static_cast<std::uint8_t>((wheel_raw >> 8) & 0xFF); // 高字节
        vehicle.data[1] = static_cast<std::uint8_t>(wheel_raw & 0xFF);        // 低字节
        vehicle.data[2] = static_cast<std::uint8_t>((tick % 100 < 20) ? 0x10 : 0x00); // brake
        tx.send(vehicle);

        ++tick;

        next += std::chrono::milliseconds(period_ms);
        std::this_thread::sleep_until(next);
    }
}

// ---------------------------------------------------------------------------
//  打印一帧的解码结果
// ---------------------------------------------------------------------------
std::string format_decoded(std::uint32_t id, 
    const std::vector<gateway::can::DecodedSignal> &signals)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "0x%03X", id);
        std::string result(buf);
        for (const auto &signal : signals) {
            std::snprintf(buf, sizeof(buf), " %s=%.2f%s", signal.def->name.c_str(),
                 signal.physical, signal.def->unit.c_str());
            result += buf;
        }
        return result;
    }
void print_decoded(std::uint32_t id, 
    const std::vector<gateway::can::DecodedSignal> &signals) {
    std::printf("  %s\n", format_decoded(id, signals).c_str());
}

}  // namespace

int main(int argc, char **argv) {
    std::string iface = "vcan0";
    std::string dbc_path;
    bool simulate = false;
    unsigned period_ms = 10;
    std::uint64_t sample_every = 100;
    int duration_s = 0;

    std::uint16_t tcp_port = 0;  // 0 = 不启用 TCP


    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next_arg = [&](const char *name) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s 需要一个参数\n", name);
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--iface") {
            iface = next_arg("--iface");
        } else if (arg == "--dbc") {
            dbc_path = next_arg("--dbc");
        } else if (arg == "--simulate") {
            simulate = true;
        } else if (arg == "--period") {
            period_ms = static_cast<unsigned>(std::atoi(next_arg("--period").c_str()));
            if (period_ms == 0) {
                period_ms = 10;
            }
        } else if (arg == "--sample-every") {
            sample_every = static_cast<std::uint64_t>(std::atoll(next_arg("--sample-every").c_str()));
        } else if (arg == "--duration") {
            duration_s = std::atoi(next_arg("--duration").c_str());
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            std::printf("  --tcp-port  启动 TCP 服务并监听该端口（默认 0 = 不启用）\n");
            return 0;
        }else if(arg == "--tcp-port") {
            tcp_port = static_cast<std::uint16_t>(std::atoi(next_arg("--tcp-port").c_str()));
        }
        else {
            std::fprintf(stderr, "未知参数: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 2;
        }
    }

    if (dbc_path.empty()) {
        std::fprintf(stderr, "必须指定 --dbc <file>\n\n");
        print_usage(argv[0]);
        return 2;
    }

    // ---- 1. 加载 DBC ----
    gateway::can::DbcDatabase db;
    if (!db.load_file(dbc_path)) {
        std::fprintf(stderr, "DBC 加载失败: %s\n", db.error().c_str());
        return 1;
    }
    std::printf("DBC 已加载: %s（%zu 个报文）\n", dbc_path.c_str(), db.message_count());

    // ---- 2. 打开 CAN 接口 ----
    gateway::can::SocketCan rx(iface);
    if (!rx.is_open()) {
        std::fprintf(stderr, "打开 %s 失败: %s\n", iface.c_str(), rx.reason().c_str());
        std::fprintf(stderr, "提示：先执行 sudo ./scripts/setup_vcan.sh\n");
        return 1;
    }
    std::printf("接口已打开: %s (ifindex=%u)\n", iface.c_str(), rx.ifindex());


    // ---- 3. 队列 + sink ----
    gateway::base::SpscQueue<gateway::can::CanFrame, kQueueCapacity> queue;
    gateway::can::SpscQueueSink<kQueueCapacity> sink(queue);

    // ---- 4. 启动采集线程 ----
    gateway::can::CanCollector collector(rx, sink);
    if (!collector.start()) {
        std::fprintf(stderr, "采集器启动失败\n");
        return 1;
    }
    std::printf("采集线程已启动\n");

    
    std::mutex conn_mutex;
    std::vector<gateway::net::ConnectionId> conns;
    std::unique_ptr<gateway::net::TcpServer> tcp_server;
    if(tcp_port != 0) {
        gateway::net::TcpServer::Options tcp_options;
        tcp_options.bind_addr = "0.0.0.0";
        tcp_options.port = tcp_port;
        tcp_server = std::make_unique<gateway::net::TcpServer>(tcp_options);
        tcp_server->on_connect([&](gateway::net::ConnectionId id) {
            std::lock_guard<std::mutex> lock(conn_mutex);
            conns.push_back(id);
            std::printf("TCP 客户端已连接: %llu\n", static_cast<unsigned long long>(id));
        });
        tcp_server->on_close([&](gateway::net::ConnectionId id) {
            std::lock_guard<std::mutex> lock(conn_mutex);
            conns.erase(std::remove(conns.begin(), conns.end(), id), conns.end());
            std::printf("TCP 客户端已断开: %llu\n", static_cast<unsigned long long>(id));
        });

        // start() 会因为端口被占用、权限不足失败，必须检查
        if (!tcp_server->start()) {
            std::fprintf(stderr, "TCP 启动失败（端口 %u 可能被占用）\n",
                         static_cast<unsigned>(tcp_port));
            return 1;
        }
        std::printf("TCP 服务已启动: 端口 %u\n", static_cast<unsigned>(tcp_server->port()));
    }

    // ---- 5. 可选：内置模拟器 ----
    std::thread simulator;
    if (simulate) {
        static gateway::can::SocketCan tx(iface);
        if (!tx.is_open()) {
            std::fprintf(stderr, "模拟器打开 %s 失败: %s\n", iface.c_str(), tx.reason().c_str());
            return 1;
        }
        tx.set_recv_own(false); // 发送方自己不收自己的帧
        simulator = std::thread([period_ms] { run_simulator(tx, period_ms); });
        std::printf("模拟 ECU 已启动（每 %u ms 发 2 帧）\n", period_ms);
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::printf("\n运行中，Ctrl+C 停止\n");
    std::printf("--------------------------------------------------------------\n");

    // =========================================================================
    //  主循环：队列 → 解码 → 统计
    // =========================================================================
    const auto start_time = std::chrono::steady_clock::now();
    auto last_report = start_time;

    std::uint64_t total = 0;
    std::uint64_t decoded_count = 0;
    std::uint64_t unknown_count = 0;
    std::uint64_t window = 0; // 本秒处理的帧数
    bool printed_sample = false;

    while (!g_stop.load(std::memory_order_relaxed)) {
        gateway::can::CanFrame frame;

        if (queue.try_pop(frame)) {
            const auto signals = db.decode(frame);

            ++total;
            ++window;

            if (signals.empty()) {
                ++unknown_count; // 未知 ID，或 DLC 覆盖不到信号
            } else {
                ++decoded_count;
                // 按 sample_every 周期性打样例；0 表示只打第一次
                const bool due = (sample_every == 0) ? !printed_sample
                                                     : (total % sample_every == 0);
                if (due) {
                    print_decoded(frame.id, signals);
                    printed_sample = true;
                }
                if (tcp_server) {
                    // 格式化一次，复用给所有连接（别在循环里反复构造 std::string）
                    const std::string line = format_decoded(frame.id, signals);

                    // 锁内只拷贝快照，锁外才发送
                    std::vector<gateway::net::ConnectionId> conns_copy;
                    {
                        std::lock_guard<std::mutex> lock(conn_mutex);
                        conns_copy = conns;
                    }

                    for (const auto id : conns_copy) {
                        if (!tcp_server->send(id, line.data(), line.size())) {
                            // 连接已失效（服务端已关闭），从名单里划掉，不重试
                            std::lock_guard<std::mutex> lock(conn_mutex);
                            conns.erase(std::remove(conns.begin(), conns.end(), id), conns.end());
                        }
                    }
                }
            }
            // 队列里可能还有，不要睡
        } else {
            // 队列空才退避
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const auto now = std::chrono::steady_clock::now();

        // 每秒汇报一次（放在取帧之外，这样即使一直有数据也会按时打印）
        if (now - last_report >= std::chrono::seconds(1)) {
            const auto collector_stats = collector.stats();
            std::printf("[%3llds] rx=%llu/s  total=%llu  decoded=%llu  unknown=%llu  dropped=%llu  q=%zu\n",
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                   now - start_time)
                                                   .count()),
                        static_cast<unsigned long long>(window),
                        static_cast<unsigned long long>(total),
                        static_cast<unsigned long long>(decoded_count),
                        static_cast<unsigned long long>(unknown_count),
                        static_cast<unsigned long long>(collector_stats.dropped),
                        queue.size());
            window = 0;
            last_report = now;
        }

        // 到期退出（duration_s == 0 表示无限）
        if (duration_s > 0 && now - start_time >= std::chrono::seconds(duration_s)) {
            break;
        }
    }

    // ---- 6. 收尾 ----
    g_stop.store(true, std::memory_order_relaxed);
    if (simulator.joinable()) {
        simulator.join();
    }
    collector.stop();
    if (tcp_server) {
        tcp_server->stop();
    }

    const auto collector_stats = collector.stats();
    std::printf("--------------------------------------------------------------\n");
    std::printf("总计: rx=%llu delivered=%llu dropped=%llu wakeups=%llu idle=%llu\n",
                static_cast<unsigned long long>(collector_stats.rx_frames),
                static_cast<unsigned long long>(collector_stats.delivered),
                static_cast<unsigned long long>(collector_stats.dropped),
                static_cast<unsigned long long>(collector_stats.wakeups),
                static_cast<unsigned long long>(collector_stats.idle_loops));

    return 0;
}