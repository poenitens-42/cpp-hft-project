cmake_minimum_required(VERSION 3.20)
project(HFT_Project VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for clangd / IDE support
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to Release if not specified
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(HFT_COMPILE_OPTIONS
    -O3
    -march=native
    -fno-plt
    -fomit-frame-pointer
    -Wall
    -Wextra
    -Wpedantic
)

# ------------------------------------------------------------
# Dependencies — ASIO (header-only, no Boost)
# ------------------------------------------------------------
include(FetchContent)
FetchContent_Declare(
    asio
    GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
    GIT_TAG        asio-1-24-0
)
FetchContent_MakeAvailable(asio)

# Tests: -O2 -g plus optional ASan/UBSan (cmake -DHFT_SANITIZE=ON ..)
option(HFT_SANITIZE "Build tests with AddressSanitizer + UBSan" OFF)
set(HFT_TEST_OPTIONS -O2 -g -UNDEBUG -Wall -Wextra -Wpedantic)
set(HFT_TEST_LINK_OPTIONS "")
if(HFT_SANITIZE)
    list(APPEND HFT_TEST_OPTIONS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    list(APPEND HFT_TEST_LINK_OPTIONS -fsanitize=address,undefined)
endif()

enable_testing()

# ------------------------------------------------------------
# Sources — explicit list, NOT GLOB
# GLOB anti-pattern: cmake won't re-run when you add a new .cpp,
# so the build silently misses the file until you re-cmake manually.
# ------------------------------------------------------------
set(HFT_SOURCES
    src/main.cpp
    # Add new translation units here explicitly:
    # src/order_book.cpp
    # src/market_data.cpp
     )

add_executable(hft_app ${HFT_SOURCES})
target_compile_options(hft_app PRIVATE ${HFT_COMPILE_OPTIONS})
target_include_directories(hft_app PRIVATE
    include
    ${asio_SOURCE_DIR}/asio/include
)
target_compile_definitions(hft_app PRIVATE
    ASIO_STANDALONE
    ASIO_HAS_CO_AWAIT
)

add_executable(bench_client src/benchmark/bench_client.cpp)
target_compile_options(bench_client PRIVATE ${HFT_COMPILE_OPTIONS})
target_include_directories(bench_client PRIVATE include ${asio_SOURCE_DIR}/asio/include)
target_compile_definitions(bench_client PRIVATE ASIO_STANDALONE ASIO_HAS_CO_AWAIT)

# NOTE: CMake's default Release build type injects -DNDEBUG, which
# compiles away every assert(). These three targets are ASSERTION-BASED
# tests, not benchmarks, so -UNDEBUG is mandatory here regardless of
# the overall build type — otherwise they "pass" by doing nothing.
add_executable(order_book_test
    src/tests/order_book_test.cpp
)
target_compile_options(order_book_test PRIVATE ${HFT_TEST_OPTIONS})
target_link_options(order_book_test PRIVATE ${HFT_TEST_LINK_OPTIONS})
target_include_directories(order_book_test PRIVATE include)
add_test(NAME order_book_test COMMAND order_book_test)

add_executable(itch_messages_test
    src/tests/itch_messages_test.cpp
)
target_compile_options(itch_messages_test PRIVATE ${HFT_TEST_OPTIONS})
target_link_options(itch_messages_test PRIVATE ${HFT_TEST_LINK_OPTIONS})
target_include_directories(itch_messages_test PRIVATE include)
add_test(NAME itch_messages_test COMMAND itch_messages_test)

# In-process LOB benchmark: no sockets, measures the book alone.
add_executable(book_bench src/benchmark/book_bench.cpp)
target_compile_options(book_bench PRIVATE ${HFT_COMPILE_OPTIONS})
target_include_directories(book_bench PRIVATE include)

add_executable(itch_stats
    src/tools/itch_stats.cpp
)
target_compile_options(itch_stats PRIVATE ${HFT_COMPILE_OPTIONS})
target_include_directories(itch_stats PRIVATE include)

# Rebuild order books from an ITCH 5.0 file, report throughput + validation.
add_executable(itch_replay
    src/tools/itch_replay.cpp
)
target_compile_options(itch_replay PRIVATE ${HFT_COMPILE_OPTIONS})
target_include_directories(itch_replay PRIVATE include)

add_executable(market_data_tap_test
    src/tests/market_data_tap_test.cpp
)
target_compile_options(market_data_tap_test PRIVATE ${HFT_TEST_OPTIONS})
target_link_options(market_data_tap_test PRIVATE ${HFT_TEST_LINK_OPTIONS})
target_include_directories(market_data_tap_test PRIVATE include src/tests)
add_test(NAME market_data_tap_test COMMAND market_data_tap_test)

add_executable(itch_replay_test
    src/tests/itch_replay_test.cpp
)
target_compile_options(itch_replay_test PRIVATE ${HFT_TEST_OPTIONS})
target_link_options(itch_replay_test PRIVATE ${HFT_TEST_LINK_OPTIONS})
target_include_directories(itch_replay_test PRIVATE include src/tests)
add_test(NAME itch_replay_test COMMAND itch_replay_test)

# ------------------------------------------------------------
# kdb+ smoke test (optional). Built only if the kdb+ C API object is
# present: third_party/kdb/c.o is NOT committed, download the platform
# build from https://github.com/KxSystems/kdb (see README). Its own
# executable, so main.cpp never depends on k.h / KXVER.
# ------------------------------------------------------------
set(KDB_C_OBJ ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kdb/c.o)
if(EXISTS ${KDB_C_OBJ})
    add_executable(kdb_test
        src/tests/kdb_test.cpp
        src/analytics/kdb_client.cpp
    )
    target_compile_options(kdb_test PRIVATE ${HFT_COMPILE_OPTIONS} -UNDEBUG)
    target_include_directories(kdb_test PRIVATE include third_party/kdb)
    target_compile_definitions(kdb_test PRIVATE KXVER=3)
    target_link_libraries(kdb_test PRIVATE ${KDB_C_OBJ})

    # ITCH -> rebuilt books -> trades + quotes -> q (needs a running q with q/schema.q)
    find_package(Threads REQUIRED)
    add_executable(itch_to_kdb
        src/tools/itch_to_kdb.cpp
        src/analytics/kdb_publisher.cpp
    )
    target_compile_options(itch_to_kdb PRIVATE ${HFT_COMPILE_OPTIONS})
    target_include_directories(itch_to_kdb PRIVATE include)
    target_include_directories(itch_to_kdb SYSTEM PRIVATE third_party/kdb)   # k.h isn't -Wpedantic clean
    target_compile_definitions(itch_to_kdb PRIVATE KXVER=3)
    target_link_libraries(itch_to_kdb PRIVATE ${KDB_C_OBJ} Threads::Threads)

    # Publisher test: a forked fake q process, no real q needed
    add_executable(kdb_publisher_test
        src/tests/kdb_publisher_test.cpp
        src/analytics/kdb_publisher.cpp
    )
    target_compile_options(kdb_publisher_test PRIVATE ${HFT_TEST_OPTIONS})
    target_include_directories(kdb_publisher_test PRIVATE include)
    target_include_directories(kdb_publisher_test SYSTEM PRIVATE third_party/kdb)
    target_compile_definitions(kdb_publisher_test PRIVATE KXVER=3)
    target_link_libraries(kdb_publisher_test PRIVATE ${KDB_C_OBJ} Threads::Threads)
    add_test(NAME kdb_publisher_test COMMAND kdb_publisher_test)
else()
    message(STATUS "kdb+ c.o not found at ${KDB_C_OBJ}: skipping kdb_test, itch_to_kdb, kdb_publisher_test")
endif()
