find_package(Threads REQUIRED)

add_executable(bench_spsc bench_spsc.cpp)
target_link_libraries(bench_spsc PRIVATE gateway_base Threads::Threads)
