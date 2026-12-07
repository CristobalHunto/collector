cmake_minimum_required(VERSION 3.20)

set(CMAKE_C_COMPILER "C:/msys64/ucrt64/bin/gcc.exe")
set(CMAKE_CXX_COMPILER "C:/msys64/ucrt64/bin/g++.exe")

project(collector CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(collector
    src/main.cpp
    src/session.cpp
    src/process_collector.cpp
    src/reg_collector.cpp
)

target_link_libraries(collector PRIVATE ws2_32 ole32 ntdll advapi32)

include(CTest)
enable_testing()

