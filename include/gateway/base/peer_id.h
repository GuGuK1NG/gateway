// PeerId：跨传输的对端标识
//
// 为什么需要它：
//   TCP 的对端是一条连接（ConnectionId），UDP 的对端是一个地址端点（ip:port）。
//   SOME/IP 的业务层（订阅表、事件投递）必须能统一指代"谁"，
//   否则 event.h 就要同时依赖 net/tcp_server.h 和未来的 net/udp_server.h。
//
// 设计要点：
//   1. **不透明句柄**：业务层只负责传递，不解释内部结构
//   2. **跨传输全局唯一**：高 8 位编码传输类型，低 56 位是传输内部编号
//   3. **由传输适配器分配**：TCP 适配器把 ConnectionId 编码进来；
//      UDP 适配器按 (ip, port) 分配并缓存
//   4. **UDP 重连即新 PeerId**：端点失效后其 PeerId 作废，
//      避免旧订阅被新连接继承
//
// 依赖方向：本文件属于 base 层，不依赖任何其它模块。
// someip / net / core 都可以包含它，不会造成反向依赖。

#pragma once

#include <cstdint>

namespace gateway::base {

/// 对端标识。不透明——业务层不要拆它的位，需要路由时用下面的辅助函数。
using PeerId = std::uint64_t;

/// 传输类型。编码在 PeerId 的高 8 位。
enum class TransportKind : std::uint8_t {
    Unknown = 0,
    Tcp = 1,
    Udp = 2,
};

namespace peer_detail {
inline constexpr unsigned kTransportShift = 56;
inline constexpr std::uint64_t kTransportMask = 0xFFull << kTransportShift;
inline constexpr std::uint64_t kNativeMask = 0x00FFFFFFFFFFFFFFull;  // 低 56 位
}  // namespace peer_detail

/// 由传输适配器调用：把"传输类型 + 该传输内部的编号"打包成 PeerId。
///
/// 契约：
///   - `native` 必须能放进 56 位。TCP 的 fd / ConnectionId 远小于此，
///     UDP 适配器分配自增序号即可。
///   - `kind` 不能是 TransportKind::Unknown。
constexpr PeerId make_peer_id(TransportKind kind, std::uint64_t native) noexcept {
    return (static_cast<std::uint64_t>(kind) << peer_detail::kTransportShift) |
           (native & peer_detail::kNativeMask);
}

/// 取 PeerId 里的传输类型（app 的路由表用它决定走哪个适配器发送）。
constexpr TransportKind transport_of(PeerId id) noexcept {
    return static_cast<TransportKind>((id & peer_detail::kTransportMask) >>
                                      peer_detail::kTransportShift);
}

/// 取传输内部编号（传输适配器自己解释它）。
constexpr std::uint64_t native_of(PeerId id) noexcept {
    return id & peer_detail::kNativeMask;
}

/// 是否是本模块认可的合法 PeerId。
constexpr bool is_valid_peer_id(PeerId id) noexcept {
    const auto kind = transport_of(id);
    return kind == TransportKind::Tcp || kind == TransportKind::Udp;
}



/// 无效值。用于"没有对端"的场景（例如本地定时器触发）
inline constexpr PeerId kInvalidPeerId = 0;

}  // namespace gateway::base