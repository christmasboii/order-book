cmake_minimum_required(VERSION 3.16)
project(order_book CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(LOB_SANITIZE "Build with a sanitizer: address, thread or undefined" "")

find_package(Threads REQUIRED)

add_library(lob src/order_book.cpp src/engine.cpp)
target_include_directories(lob PUBLIC include)
target_compile_options(lob PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(lob PUBLIC Threads::Threads)

if(LOB_SANITIZE)
  add_compile_options(-fsanitize=${LOB_SANITIZE} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${LOB_SANITIZE})
  target_compile_options(lob PRIVATE -fsanitize=${LOB_SANITIZE} -fno-omit-frame-pointer -g)
  target_link_options(lob PUBLIC -fsanitize=${LOB_SANITIZE})
endif()

add_executable(lob_tests tests/test_main.cpp)
target_link_libraries(lob_tests PRIVATE lob)

add_executable(lob_bench bench/bench.cpp)
target_link_libraries(lob_bench PRIVATE lob)

add_executable(lob_server apps/lob_server.cpp)
target_link_libraries(lob_server PRIVATE lob)
if(WIN32)
  target_link_libraries(lob_server PRIVATE ws2_32)
endif()

enable_testing()
add_test(NAME lob_tests COMMAND lob_tests)
