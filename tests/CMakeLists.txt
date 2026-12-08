cmake_minimum_required(VERSION 3.21)
project(InputBufferPolicyTests LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()
file(GLOB POLICY_TESTS CONFIGURE_DEPENDS "*_test.cpp")

option(INPUT_BUFFER_MAIN_REGRESSIONS "Test extracted production input/simulation/motion control flow" ON)
if(INPUT_BUFFER_MAIN_REGRESSIONS)
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    set(main_fixture "${CMAKE_CURRENT_BINARY_DIR}/main_runtime_test.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/main.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/main_runtime_test.cpp.in"
        "${CMAKE_CURRENT_SOURCE_DIR}/extract_main_regressions.py")
    execute_process(COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/extract_main_regressions.py" "${main_fixture}"
        RESULT_VARIABLE extract_result)
    if(NOT extract_result EQUAL 0)
        message(FATAL_ERROR "Could not extract production runtime regressions")
    endif()
    list(APPEND POLICY_TESTS "${main_fixture}")
    set(motion_fixture "${CMAKE_CURRENT_BINARY_DIR}/motion_runtime_test.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/motion_runtime_test.cpp.in"
        "${CMAKE_CURRENT_SOURCE_DIR}/extract_motion_regressions.py")
    execute_process(COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/extract_motion_regressions.py" "${motion_fixture}"
        RESULT_VARIABLE motion_extract_result)
    if(NOT motion_extract_result EQUAL 0)
        message(FATAL_ERROR "Could not extract production motion regressions")
    endif()
    list(APPEND POLICY_TESTS "${motion_fixture}")
endif()

foreach(source IN LISTS POLICY_TESTS)
    get_filename_component(test_name "${source}" NAME_WE)
    add_executable("${test_name}" "${source}")
    target_include_directories("${test_name}" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
    # These tests use assert(), including when the caller chooses a Release build.
    if(MSVC)
        target_compile_options("${test_name}" PRIVATE /W4 /UNDEBUG)
    else()
        target_compile_options("${test_name}" PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    endif()
    add_test(NAME "${test_name}" COMMAND "${test_name}")
endforeach()
