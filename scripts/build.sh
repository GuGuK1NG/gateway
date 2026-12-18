cmake -B ~/build/debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build ~/build/debug -j$(nproc)