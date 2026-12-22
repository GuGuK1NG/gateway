add_executable(demo_can_gateway demo_can_gateway.cpp)
target_link_libraries(demo_can_gateway PRIVATE gateway_can gateway_net Threads::Threads)

add_executable(demo_someip_gateway
    demo_someip_gateway.cpp
    can_source.cpp
    peer_bridge.cpp)
target_link_libraries(demo_someip_gateway PRIVATE
    gateway_core gateway_net gateway_can gateway_someip Threads::Threads)
