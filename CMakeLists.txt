cmake_minimum_required(VERSION 3.16)
project(spinel LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(spinel src/spinel.cpp)
if(WIN32)
    target_link_libraries(spinel PRIVATE ws2_32)
else()
    target_compile_options(spinel PRIVATE -O3)
endif()

enable_testing()
add_executable(spinel_tests tests/test_core.cpp)
add_test(NAME core_tests COMMAND spinel_tests)
