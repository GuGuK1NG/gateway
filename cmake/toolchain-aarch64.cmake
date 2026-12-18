# 交叉编译到 RK3568 (aarch64)
#
# 用法：
#   cmake -B ~/build/arm \
#         -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/toolchain-aarch64.cmake \
#         -DCMAKE_BUILD_TYPE=Release
#   cmake --build ~/build/arm -j$(nproc)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# ---- 默认：Ubuntu 自带工具链（glibc 2.35，板子太旧会报 GLIBC 版本错）----
set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

# ---- 方案 A：换厂商工具链（板子报 GLIBC_2.xx not found 时先试这个）----
# set(CMAKE_C_COMPILER   /opt/topeet/toolchain/bin/aarch64-linux-gnu-gcc)
# set(CMAKE_CXX_COMPILER /opt/topeet/toolchain/bin/aarch64-linux-gnu-g++)
#
# ---- 方案 C：用板子上的 sysroot ----
# set(CMAKE_SYSROOT /opt/topeet/sysroot)
#
# ---- 方案 B：全静态兜底（最省事，先注释掉，报错再开）----
# set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
# 或者只静态 libstdc++/libgcc：
# set(CMAKE_EXE_LINKER_FLAGS_INIT "-static-libstdc++ -static-libgcc")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
