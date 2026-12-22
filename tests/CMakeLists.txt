add_executable(test_spsc_queue test_spsc_queue.cpp)
target_link_libraries(test_spsc_queue PRIVATE gateway_base Threads::Threads)
add_test(NAME base.spsc_queue COMMAND test_spsc_queue)

add_executable(test_mpmc_queue test_mpmc_queue.cpp)
target_link_libraries(test_mpmc_queue PRIVATE gateway_base Threads::Threads)
add_test(NAME base.mpmc_queue COMMAND test_mpmc_queue)

add_executable(test_thread_pool test_thread_pool.cpp)
target_link_libraries(test_thread_pool PRIVATE gateway_base Threads::Threads)
add_test(NAME base.thread_pool COMMAND test_thread_pool)

add_executable(test_socketcan test_socketcan.cpp)
target_link_libraries(test_socketcan PRIVATE gateway_can Threads::Threads)
add_test(NAME can.socketcan COMMAND test_socketcan)

add_executable(test_can_collector test_can_collector.cpp)
target_link_libraries(test_can_collector PRIVATE gateway_can Threads::Threads)
add_test(NAME can.collector COMMAND test_can_collector)

add_executable(test_dbc test_dbc.cpp)
target_link_libraries(test_dbc PRIVATE gateway_can Threads::Threads)
target_compile_definitions(test_dbc PRIVATE
    DBC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME can.dbc COMMAND test_dbc)

add_executable(test_tcp_server test_tcp_server.cpp)
target_link_libraries(test_tcp_server PRIVATE gateway_net Threads::Threads)
add_test(NAME net.tcp_server COMMAND test_tcp_server)

add_executable(test_udp_server test_udp_server.cpp)
target_link_libraries(test_udp_server PRIVATE gateway_net Threads::Threads)
add_test(NAME net.udp_server COMMAND test_udp_server)

add_executable(test_someip_message test_someip_message.cpp)
target_link_libraries(test_someip_message PRIVATE gateway_someip)
add_test(NAME someip.message COMMAND test_someip_message)

add_executable(test_someip_service test_someip_service.cpp)
target_link_libraries(test_someip_service PRIVATE gateway_someip)
add_test(NAME someip.service COMMAND test_someip_service)

add_executable(test_someip_client test_someip_client.cpp)
target_link_libraries(test_someip_client PRIVATE gateway_someip)
add_test(NAME someip.client COMMAND test_someip_client)

add_executable(test_someip_event test_someip_event.cpp)
target_link_libraries(test_someip_event PRIVATE gateway_someip)
add_test(NAME someip.event COMMAND test_someip_event)

add_executable(test_someip_framer test_someip_framer.cpp)
target_link_libraries(test_someip_framer PRIVATE gateway_someip)
add_test(NAME someip.framer COMMAND test_someip_framer)

add_executable(test_someip_sd test_someip_sd.cpp)
target_link_libraries(test_someip_sd PRIVATE gateway_someip)
add_test(NAME someip.sd COMMAND test_someip_sd)

add_executable(test_gateway_core test_gateway_core.cpp)
target_link_libraries(test_gateway_core PRIVATE gateway_core)
target_compile_definitions(test_gateway_core PRIVATE
    DBC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME core.someip_gateway COMMAND test_gateway_core)
