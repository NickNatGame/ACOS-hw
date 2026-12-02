cmake_minimum_required(VERSION 3.16)
project(philosophers_udp LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

foreach(role server client observer)
    add_executable(philosophers_udp_${role} src/udp/udp_main.c src/udp/udp_io.c
        src/common/console.c)
    target_include_directories(philosophers_udp_${role} PRIVATE inc/common inc/udp)
    target_compile_definitions(philosophers_udp_${role} PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(philosophers_udp_${role} PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(philosophers_udp_${role} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bin")
endforeach()
target_sources(philosophers_udp_server PRIVATE src/udp/udp_server.c src/common/parameters.c)
target_sources(philosophers_udp_client PRIVATE src/udp/udp_client.c)
target_sources(philosophers_udp_observer PRIVATE src/udp/udp_client.c)
target_compile_definitions(philosophers_udp_server PRIVATE UDP_SERVER_MAIN)
target_compile_definitions(philosophers_udp_observer PRIVATE UDP_OBSERVER_MAIN)
