# 文件：test/CMakeLists.txt
#
# 独立于 common/CMakeLists.txt 构建。
# 构建方式：
#   cd test && mkdir build && cd build
#   cmake -DCMAKE_BUILD_TYPE=Debug ..
#   make -j$(nproc)
#   ./lbcommon_test
#
cmake_minimum_required(VERSION 3.10)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(
    -Wall
    -Wextra
    -Wno-unused-result
    -Wno-unused-parameter
    -D__linux__
    -D_LINUX
    -DLINUX
)
add_compile_definitions(_GNU_SOURCE)

set(CMAKE_CXX_FLAGS
    "--std=c++17 -march=native -mtune=native -mprefer-vector-width=256 \
     -mpopcnt -m64 -ffast-math -frename-registers \
     -mno-tls-direct-seg-refs -Wall -Wno-nonnull -Wno-reorder \
     -Wpointer-arith -D_LINUX -DLINUX")

set(CMAKE_CXX_FLAGS_DEBUG   "-O0 -ggdb ${CMAKE_CXX_FLAGS} -D_DEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -fomit-frame-pointer -funroll-loops \
                            -ffunction-sections -fdata-sections \
                            -fno-unwind-tables ${CMAKE_CXX_FLAGS} -DNDEBUG")

set(CMAKE_EXE_LINKER_FLAGS_DEBUG   "-lpthread -lrt -ldl")
set(CMAKE_EXE_LINKER_FLAGS_RELEASE "-Wl,--gc-sections -Wl,-z,relro,-z,now -lpthread -lrt -ldl")

# 链接 lbcommon（链接 ../lib/liblbcommon.a 已编好的静态库）
add_library(lbcommon STATIC IMPORTED)
set_target_properties(lbcommon PROPERTIES
    IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/../lib/liblbcommon.a)
target_include_directories(lbcommon INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include)

# lib_loader 测试需要的 plugin.so
add_library(test_plugin SHARED fixtures/test_so/plugin.c)
set_target_properties(test_plugin PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/fixtures/test_so/plugin.c
    PROPERTIES COMPILE_OPTIONS "-Wno-nonnull;-Wno-unused-parameter")  # -Wno-reorder is C++ only

# 收集测试 cpp
file(GLOB TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp)

if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp)
    message(FATAL_ERROR "test/main.cpp missing")
endif()

add_executable(lbcommon_test
    ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp
    ${TEST_SOURCES})

target_link_libraries(lbcommon_test PRIVATE
    lbcommon test_plugin pthread rt dl)

target_include_directories(lbcommon_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)

set_target_properties(lbcommon_test PROPERTIES
    ENABLE_EXPORTS OFF
    POSITION_INDEPENDENT_CODE ON)

# ctest 集成
enable_testing()
add_test(NAME lbcommon_test COMMAND lbcommon_test)
set_tests_properties(lbcommon_test PROPERTIES TIMEOUT 120)