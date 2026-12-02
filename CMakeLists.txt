cmake_minimum_required(VERSION 3.16)
project(file_transfer LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
add_compile_definitions(_POSIX_C_SOURCE=200809L)
add_compile_options(-Wall -Wextra -Wpedantic)

add_library(transfer_common STATIC common.c)
add_executable(file_server file_server.c)
add_executable(file_client file_client.c)
target_link_libraries(file_server PRIVATE transfer_common)
target_link_libraries(file_client PRIVATE transfer_common)

include(CTest)
if(BUILD_TESTING)
    add_executable(test_io test_io.c)
    target_link_libraries(test_io PRIVATE transfer_common)
    add_test(NAME io_timeouts COMMAND test_io)
    set_tests_properties(io_timeouts PROPERTIES TIMEOUT 10)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME file_transfer COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_SOURCE_DIR}/test_transfer.py
                 --bin-dir $<TARGET_FILE_DIR:file_server>)
        set_tests_properties(file_transfer PROPERTIES TIMEOUT 90)
    endif()
endif()
