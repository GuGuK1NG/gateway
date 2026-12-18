cmake -B ~/build/arm \
      -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/toolchain-aarch64.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/arm -j$(nproc)