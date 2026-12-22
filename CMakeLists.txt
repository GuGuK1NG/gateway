cmake_minimum_required(VERSION 3.16)
project(gateway LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# clangd / C/C++ 补全靠这个
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(GATEWAY_BUILD_TESTS "构建单元测试" ON)
option(GATEWAY_BUILD_BENCH "构建基准测试" ON)
# 把警告当错误。学习阶段开着，逼自己一次写对（缺 return、传错类型这类会被当场拦住）。
option(GATEWAY_WERROR "把编译警告当作错误" ON)
set(GATEWAY_SANITIZER "none" CACHE STRING "none | asan | tsan | ubsan")

# ---- 基础库（头文件库，当前阶段只有接口） ----
add_library(gateway_base INTERFACE)
target_include_directories(gateway_base INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(gateway_base INTERFACE cxx_std_17)

if(MSVC)
    target_compile_options(gateway_base INTERFACE /W4)
else()
    target_compile_options(gateway_base INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow
        -Wnon-virtual-dtor -Wold-style-cast)
    if(GATEWAY_WERROR)
        target_compile_options(gateway_base INTERFACE -Werror)
    endif()
endif()

if(GATEWAY_SANITIZER STREQUAL "asan")
    target_compile_options(gateway_base INTERFACE -fsanitize=address -fno-omit-frame-pointer -g)
    target_link_options(gateway_base INTERFACE -fsanitize=address)
elseif(GATEWAY_SANITIZER STREQUAL "tsan")
    target_compile_options(gateway_base INTERFACE -fsanitize=thread -g)
    target_link_options(gateway_base INTERFACE -fsanitize=thread)
elseif(GATEWAY_SANITIZER STREQUAL "ubsan")
    target_compile_options(gateway_base INTERFACE -fsanitize=undefined -g)
    target_link_options(gateway_base INTERFACE -fsanitize=undefined)
endif()

# ---- CAN 层（非模板类，.h/.cpp 分离）----
find_package(Threads REQUIRED)

add_library(gateway_can STATIC
    src/can/socketcan.cpp
    src/can/can_collector.cpp
    src/can/dbc.cpp)
target_link_libraries(gateway_can PUBLIC gateway_base Threads::Threads)

# ---- 网络层 ----
add_library(gateway_net STATIC
    src/net/tcp_server.cpp
    src/net/udp_server.cpp)
target_link_libraries(gateway_net PUBLIC gateway_base Threads::Threads)

# ---- SOME/IP 层 ----
add_library(gateway_someip STATIC
    src/someip/message.cpp
    src/someip/service.cpp
    src/someip/client.cpp
    src/someip/event.cpp
    src/someip/framer.cpp
    src/someip/sd.cpp)
target_link_libraries(gateway_someip PUBLIC gateway_base)

# ---- 应用核心（M3.2.7b：单线程事件循环，不依赖 net/） ----
add_library(gateway_core STATIC
    src/core/someip_gateway.cpp)
target_link_libraries(gateway_core PUBLIC gateway_base gateway_can gateway_someip)

# ---- 可执行程序 ----
add_subdirectory(app)

# ---- 测试 ----
if(GATEWAY_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---- 基准测试 ----
if(GATEWAY_BUILD_BENCH)
    add_subdirectory(bench)
endif()
