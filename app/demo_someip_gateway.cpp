// demo_someip_gateway —— CAN → SOME/IP 网关 demo（M3.2.7c）
//
// 角色：SOME/IP 服务端 + CAN 消费者（不是 SOME/IP 客户端）。
//   CAN（vcan0 / 可选模拟器）→ can_source → core.handle_can_frame
//   TCP 客户端（someip_client.py / test_someip_e2e.py）→ peer_bridge → core.handle_peer_event
//   core.on_tick → outbound / close → peer_bridge → TcpServer
//
// 用法：
//   demo_someip_gateway --dbc tests/data/sample.dbc --tcp-port 30501 [--iface vcan0] [--simulate]
//                       [--static-subscribe] [--duration 0] [--period 10]
//
// 固定配置（D3，E2E/金标依赖）：
//   服务 0x1234 v1 / 实例 1；
//   EngineData    0x1234:0x8001 组 1 周期 20ms = f32 rpm + f32 degC
//   VehicleStatus 0x1234:0x8002 组 2 周期 50ms = f32 km/h + u8 brake
//   方法 0x0001 GetEngineData / 0x0002 GetVehicleStatus（未发布过 → RESPONSE NotReady）
//
// 退出：--duration 到期 / SIGINT / SIGTERM → 正常停止，返回 0；参数/启动错误返回 1/2。

#include "can_source.h"
#include "peer_bridge.h"

#include "gateway/can/can_frame.h"
#include "gateway/can/dbc.h"
#include "gateway/core/someip_gateway.h"
#include "gateway/someip/event.h"
#include "gateway/someip/message.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

namespace
{

using Clock = std::chrono::steady_clock;

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int)
{
    g_stop = 1;
}

void print_usage(const char *prog)
{
    std::printf(
        "用法: %s --dbc <file> --tcp-port <p> [--iface vcan0] [--simulate]\n"
        "          [--static-subscribe] [--duration <秒>] [--period <ms>]\n"
        "\n"
        "  --iface             CAN 接口（默认 vcan0）\n"
        "  --dbc               DBC 路径（必填）\n"
        "  --tcp-port          TCP 监听端口（必填，1..65535）\n"
        "  --simulate          启动内置模拟 ECU（ID 1000/1024，默认 10ms 一帧）\n"
        "  --static-subscribe  连接即订阅两个事件组（静态订阅演示模式；无 SD）\n"
        "  --duration          运行秒数；0=一直运行（默认 0）\n"
        "  --period            模拟器发帧周期 ms（默认 10；仅 --simulate 有意义）\n"
        "  --help              显示本帮助\n",
        prog);
}

std::uint64_t elapsed_ms(Clock::time_point start)
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

bool parse_long(const std::string &text, long &out)
{
    if (text.empty())
    {
        return false;
    }
    char *end = nullptr;
    errno = 0;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0')
    {
        return false;
    }
    out = value;
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    std::string iface = "vcan0";
    std::string dbc_path;
    bool simulate = false;
    bool static_subscribe = false;
    unsigned period_ms = 10;
    std::uint16_t tcp_port = 0;
    long duration_s = 0;

    auto need_value = [&](int &i, const char *name) -> std::string {
        if (i + 1 >= argc)
        {
            std::fprintf(stderr, "%s 需要一个参数\n", name);
            std::exit(2);
        }
        return argv[++i];
    };

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--iface")
        {
            iface = need_value(i, "--iface");
        }
        else if (arg == "--dbc")
        {
            dbc_path = need_value(i, "--dbc");
        }
        else if (arg == "--tcp-port")
        {
            long value = 0;
            if (!parse_long(need_value(i, "--tcp-port"), value) || value < 1 || value > 65535)
            {
                std::fprintf(stderr, "--tcp-port 必须是 1..65535\n");
                return 2;
            }
            tcp_port = static_cast<std::uint16_t>(value);
        }
        else if (arg == "--simulate")
        {
            simulate = true;
        }
        else if (arg == "--static-subscribe")
        {
            static_subscribe = true;
        }
        else if (arg == "--duration")
        {
            long value = 0;
            if (!parse_long(need_value(i, "--duration"), value) || value < 0)
            {
                std::fprintf(stderr, "--duration 必须是非负整数（秒）\n");
                return 2;
            }
            duration_s = value;
        }
        else if (arg == "--period")
        {
            long value = 0;
            if (!parse_long(need_value(i, "--period"), value) || value < 1 || value > 60000)
            {
                std::fprintf(stderr, "--period 必须是 1..60000（ms）\n");
                return 2;
            }
            period_ms = static_cast<unsigned>(value);
        }
        else if (arg == "--help" || arg == "-h")
        {
            print_usage(argv[0]);
            return 0;
        }
        else
        {
            std::fprintf(stderr, "未知参数: %s\n\n", arg.c_str());
            print_usage(argv[0]);
            return 2;
        }
    }

    if (dbc_path.empty())
    {
        std::fprintf(stderr, "必须指定 --dbc <file>\n\n");
        print_usage(argv[0]);
        return 2;
    }
    if (tcp_port == 0)
    {
        std::fprintf(stderr, "必须指定 --tcp-port <p>（1..65535）\n\n");
        print_usage(argv[0]);
        return 2;
    }

    // 尽量早接管信号：启动阶段收到 SIGTERM/SIGINT 也能走到收尾逻辑（返回 0）。
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    // ---- 1. DBC（生命周期必须比 core 长：core 里 Config::db 是裸指针） ----
    gateway::can::DbcDatabase db;
    if (!db.load_file(dbc_path))
    {
        std::fprintf(stderr, "DBC 加载失败: %s\n", db.error().c_str());
        return 1;
    }

    // ---- 2. core 配置（D3：20ms / 50ms 周期） ----
    gateway::core::Config config;
    config.db = &db;
    config.local_instance = 1;
    config.services = {gateway::core::ServiceConfig{0x1234, 1}};

    gateway::core::EventRule engine;
    engine.event = gateway::someip::MessageId{0x1234, 0x8001};
    engine.eventgroup = 0x0001;
    engine.period_ms = 20;
    engine.fields = {
        gateway::core::SignalField{1000, "EngineSpeed", gateway::core::FieldType::F32,
                                   gateway::core::ValueSource::Physical},
        gateway::core::SignalField{1000, "CoolantTemp", gateway::core::FieldType::F32,
                                   gateway::core::ValueSource::Physical},
    };

    gateway::core::EventRule vehicle;
    vehicle.event = gateway::someip::MessageId{0x1234, 0x8002};
    vehicle.eventgroup = 0x0002;
    vehicle.period_ms = 50;
    vehicle.fields = {
        gateway::core::SignalField{1024, "WheelSpeed", gateway::core::FieldType::F32,
                                   gateway::core::ValueSource::Physical},
        gateway::core::SignalField{1024, "BrakeActive", gateway::core::FieldType::U8,
                                   gateway::core::ValueSource::Raw},
    };

    config.events = {engine, vehicle};
    config.latest_methods = {
        gateway::core::LatestMethodConfig{gateway::someip::MessageId{0x1234, 0x0001},
                                          gateway::someip::MessageId{0x1234, 0x8001}},
        gateway::core::LatestMethodConfig{gateway::someip::MessageId{0x1234, 0x0002},
                                          gateway::someip::MessageId{0x1234, 0x8002}},
    };
    if (static_subscribe)
    {
        config.static_subscriptions = {
            gateway::someip::SubscriptionKey{0x1234, 1, 0x0001},
            gateway::someip::SubscriptionKey{0x1234, 1, 0x0002},
        };
    }

    // ---- 3. 组件（声明顺序保证析构：core → bridge → source → db） ----
    gateway::can::CanSource can_source;
    gateway::app::PeerBridge bridge;
    gateway::core::SomeIpGateway core(std::move(config));

    if (!core.init())
    {
        std::fprintf(stderr, "SomeIpGateway::init 失败（配置/接线错误）\n");
        return 1;
    }

    if (!can_source.start(iface, simulate, period_ms))
    {
        std::fprintf(stderr, "CAN 源启动失败: %s\n", can_source.error().c_str());
        std::fprintf(stderr, "提示：先执行 sudo ./scripts/setup_vcan.sh\n");
        return 1;
    }

    if (!bridge.start("0.0.0.0", tcp_port))
    {
        std::fprintf(stderr, "TCP 启动失败: %s\n", bridge.error().c_str());
        can_source.stop();
        return 1;
    }

    std::printf("SOME/IP 网关已启动: iface=%s tcp=0.0.0.0:%u simulate=%s static-subscribe=%s\n",
                iface.c_str(), static_cast<unsigned>(tcp_port),
                simulate ? "on" : "off", static_subscribe ? "on" : "off");
    std::printf("事件: EngineData 0x1234:0x8001/20ms, VehicleStatus 0x1234:0x8002/50ms\n");
    std::fflush(stdout);

    // ---- 4. 主循环（顺序固定：PeerEvent → CanFrame → on_tick → outbound/close） ----
    const Clock::time_point start_time = Clock::now();
    Clock::time_point last_report = start_time;
    std::uint64_t now_ms = 0;

    auto print_stats = [&](std::uint64_t ms) {
        const auto cs = core.stats();
        const auto ss = core.service_stats();
        const auto es = core.event_stats();
        const auto col = can_source.collector_stats();
        std::printf(
            "[stats] t=%.1fs peers=%llu can=%llu rx=%llu q=%zu msgs_in=%llu msgs_out=%llu sd=%llu "
            "req=%llu resp=%llu err=%llu rnr=%llu ev_pub=%llu ev_del=%llu broken=%llu drop=%llu "
            "ctrl_drop=%llu\n",
            static_cast<double>(ms) / 1000.0,
            static_cast<unsigned long long>(cs.peers_active),
            static_cast<unsigned long long>(cs.can_frames),
            static_cast<unsigned long long>(col.rx_frames),
            can_source.queue_size(),
            static_cast<unsigned long long>(cs.messages_in),
            static_cast<unsigned long long>(cs.messages_out),
            static_cast<unsigned long long>(cs.messages_sd),
            static_cast<unsigned long long>(ss.requests),
            static_cast<unsigned long long>(ss.responses),
            static_cast<unsigned long long>(ss.errors),
            static_cast<unsigned long long>(ss.no_return),
            static_cast<unsigned long long>(es.published),
            static_cast<unsigned long long>(es.delivered),
            static_cast<unsigned long long>(cs.broken_streams),
            static_cast<unsigned long long>(col.dropped),
            static_cast<unsigned long long>(bridge.dropped_control_events()));
        std::fflush(stdout);
    };

    while (g_stop == 0)
    {
        const Clock::time_point loop_now = Clock::now();
        now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(loop_now - start_time).count());

        if (duration_s > 0 &&
            now_ms >= static_cast<std::uint64_t>(duration_s) * 1000ULL)
        {
            break;
        }

        std::size_t work = 0;

        // 1) TCP PeerEvent → core
        work += bridge.drain_events(core, 256);

        // 2) CAN 帧 → core（每轮最多 256 帧，保证公平）
        gateway::can::CanFrame frame;
        for (int i = 0; i < 256 && can_source.try_pop(frame); ++i)
        {
            core.handle_can_frame(frame);
            ++work;
        }

        // 3) 周期事件
        core.on_tick(now_ms);

        // 4) 出站发送 + 按 core 要求关闭 peer
        bridge.pump(core);

        // 5) 统计（每秒一行）与空闲退避
        const Clock::time_point after = Clock::now();
        if (after - last_report >= std::chrono::seconds(1))
        {
            print_stats(now_ms);
            last_report = after;
        }

        if (work == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        else
        {
            std::this_thread::yield();
        }
    }

    // ---- 5. 收尾：先停模拟器/CAN 采集，再停 TCP；最后 core/db 析构 ----
    print_stats(elapsed_ms(start_time));
    can_source.stop();
    bridge.stop();
    std::printf("SOME/IP 网关已停止\n");
    return 0;
}
