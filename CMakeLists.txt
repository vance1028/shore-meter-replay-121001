cmake_minimum_required(VERSION 3.16)
project(ShoreMeterFixture LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(wave_check wave_check.cpp)

set(SHOREMETER_LIB_SOURCES
    src/common.cpp
    src/json.cpp
    src/subprocess.cpp
    src/module_replay.cpp
    src/declaration.cpp
    src/bench.cpp)

add_executable(shoremeter src/main.cpp ${SHOREMETER_LIB_SOURCES})
target_include_directories(shoremeter PRIVATE src)
target_compile_options(shoremeter PRIVATE -Wall -Wextra -Wpedantic)

# AddressSanitizer/UBSan 复跑目标：保护零点与模块提前结束路径都用它验证。
add_executable(shoremeter_asan src/main.cpp ${SHOREMETER_LIB_SOURCES})
target_include_directories(shoremeter_asan PRIVATE src)
target_compile_options(shoremeter_asan PRIVATE -Wall -Wextra -Wpedantic -g -O1
    -fsanitize=address,undefined -fno-omit-frame-pointer)
target_link_options(shoremeter_asan PRIVATE -fsanitize=address,undefined)

enable_testing()
add_test(NAME ascending COMMAND wave_check "${CMAKE_CURRENT_SOURCE_DIR}/cases/ascending.txt")
add_test(NAME descending COMMAND wave_check "${CMAKE_CURRENT_SOURCE_DIR}/cases/descending.txt")

# 回放→独立复核：保存的原始回报必须逐字重得。
add_test(NAME module_replay_rerun
         COMMAND shoremeter replay-module
                 "${CMAKE_CURRENT_SOURCE_DIR}/devices/calibrator.elf"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cases/ascending.txt"
                 ascending "${CMAKE_CURRENT_BINARY_DIR}/ascending_record.jsonl")
add_test(NAME module_rerun_verify
         COMMAND shoremeter rerun-module
                 "${CMAKE_CURRENT_BINARY_DIR}/ascending_record.jsonl")
set_tests_properties(module_rerun_verify PROPERTIES DEPENDS module_replay_rerun)

# 双台架回放与分账（rc=3 表示存在超差证据，属预期结果，用正则放行）。
add_test(NAME cross_bench_replay
         COMMAND shoremeter bench-replay
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/bench_a.elf"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/bench_b.elf"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/prospective_input.txt"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/bench_contract.csv"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/accepted_intervals.csv"
                 "${CMAKE_CURRENT_SOURCE_DIR}/cross_bench/probe_windows.csv"
                 "${CMAKE_CURRENT_BINARY_DIR}/bench_out")
set_tests_properties(cross_bench_replay PROPERTIES
                     PASS_REGULAR_EXPRESSION "carry-on")

# 20,000 点全流程预算自检。
add_test(NAME stress_20k
         COMMAND shoremeter stress
                 "${CMAKE_CURRENT_SOURCE_DIR}/devices/calibrator.elf" 20000)
set_tests_properties(stress_20k PROPERTIES
                     PASS_REGULAR_EXPRESSION "missing=0"
                     RUN_SERIAL ON)
