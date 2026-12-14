cmake_minimum_required(VERSION 3.13)
project(libco LANGUAGES C CXX ASM)

set(CMAKE_MACOSX_RPATH 0)
set(LIBCO_VERSION 0.5)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LIBCO_WERROR "Treat compiler warnings as errors on project targets" ON)
set(LIBCO_SANITIZER "none" CACHE STRING
        "Sanitizer mode: none, asan, ubsan, asan_ubsan, tsan")
set_property(CACHE LIBCO_SANITIZER PROPERTY STRINGS
        none asan ubsan asan_ubsan tsan)

if(NOT LIBCO_SANITIZER STREQUAL "none")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR
                "LIBCO_SANITIZER=${LIBCO_SANITIZER} requires Clang or GCC.")
    endif()
    if(LIBCO_SANITIZER STREQUAL "asan")
        set(LIBCO_SANITIZER_FLAGS -fsanitize=address -fno-omit-frame-pointer)
    elseif(LIBCO_SANITIZER STREQUAL "ubsan")
        set(LIBCO_SANITIZER_FLAGS -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    elseif(LIBCO_SANITIZER STREQUAL "asan_ubsan")
        set(LIBCO_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    elseif(LIBCO_SANITIZER STREQUAL "tsan")
        set(LIBCO_SANITIZER_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
    else()
        message(FATAL_ERROR
                "Unsupported LIBCO_SANITIZER='${LIBCO_SANITIZER}'. "
                "Expected one of: none, asan, ubsan, asan_ubsan, tsan.")
    endif()
    foreach(san_flag IN LISTS LIBCO_SANITIZER_FLAGS)
        add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:${san_flag}>)
    endforeach()
    add_link_options(${LIBCO_SANITIZER_FLAGS})
endif()

add_library(libco_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(libco_warnings INTERFACE
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wall>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wextra>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wpedantic>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wshadow>
            $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
            $<$<COMPILE_LANGUAGE:CXX>:-Woverloaded-virtual>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wformat=2>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wimplicit-fallthrough>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wnull-dereference>
            $<$<COMPILE_LANGUAGE:C,CXX>:-Wundef>
    )
    if(LIBCO_WERROR)
        target_compile_options(libco_warnings INTERFACE
                $<$<COMPILE_LANGUAGE:C,CXX>:-Werror>)
    endif()
endif()

set(LIBCO_COMMON_COMPILE_OPTIONS
        -g
        -fno-strict-aliasing
        -O2
        -pipe
        -fPIC)

set(LIBCO_PRIVATE_COMPILE_DEFINITIONS _REENTRANT)
set(LIBCO_PUBLIC_COMPILE_DEFINITIONS)

set(LIBCO_PLATFORM_LIBS pthread)
set(LIBCO_USE_UCONTEXT OFF)

if(APPLE)
    list(APPEND LIBCO_COMMON_COMPILE_OPTIONS
            -Wno-deprecated-declarations)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|i386|i686|arm64|aarch64)$")
        set(LIBCO_USE_UCONTEXT ON)
        list(APPEND LIBCO_PRIVATE_COMPILE_DEFINITIONS
                _XOPEN_SOURCE
                USE_UCONTEXT)
    endif()
else()
    list(APPEND LIBCO_PRIVATE_COMPILE_DEFINITIONS _GNU_SOURCE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
        list(APPEND LIBCO_COMMON_COMPILE_OPTIONS -m64)
    elseif(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(i386|i686|arm64|aarch64)$")
        set(LIBCO_USE_UCONTEXT ON)
        list(APPEND LIBCO_PRIVATE_COMPILE_DEFINITIONS USE_UCONTEXT)
    endif()
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -export-dynamic")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
        list(APPEND LIBCO_PLATFORM_LIBS dl)
    endif()
endif()

set(LIBCO_SOURCE_FILES
        internal/io_backend.cpp
        internal/poll.cpp
        co_cond.cpp
        thread_worker.cpp
        internal/context.cpp
        co_routine.cpp
        co_hook_sys_call.cpp)

if(NOT LIBCO_USE_UCONTEXT)
    list(APPEND LIBCO_SOURCE_FILES
            internal/coctx.cpp
            internal/coctx_swap.S)
endif()

add_library(colib_static STATIC ${LIBCO_SOURCE_FILES})
add_library(colib_shared SHARED ${LIBCO_SOURCE_FILES})

foreach(LIBCO_TARGET colib_static colib_shared)
    target_include_directories(${LIBCO_TARGET} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${LIBCO_TARGET} PRIVATE ${LIBCO_COMMON_COMPILE_OPTIONS})
    target_compile_definitions(${LIBCO_TARGET}
            PUBLIC ${LIBCO_PUBLIC_COMPILE_DEFINITIONS}
            PRIVATE ${LIBCO_PRIVATE_COMPILE_DEFINITIONS})
    target_link_libraries(${LIBCO_TARGET} PRIVATE libco_warnings)
    set_target_properties(${LIBCO_TARGET} PROPERTIES
            OUTPUT_NAME colib
            CLEAN_DIRECT_OUTPUT 1)
endforeach()

set_target_properties(colib_shared PROPERTIES
        VERSION ${LIBCO_VERSION}
        SOVERSION ${LIBCO_VERSION})

macro(add_example_target EXAMPLE_TARGET)
    add_executable("${EXAMPLE_TARGET}" "example/${EXAMPLE_TARGET}.cpp")
    target_compile_options("${EXAMPLE_TARGET}" PRIVATE ${LIBCO_COMMON_COMPILE_OPTIONS})
    target_compile_definitions("${EXAMPLE_TARGET}" PRIVATE ${LIBCO_PRIVATE_COMPILE_DEFINITIONS})
    target_link_libraries("${EXAMPLE_TARGET}" PRIVATE colib_static ${LIBCO_PLATFORM_LIBS} libco_warnings)
endmacro()

add_example_target(example_cond)
add_example_target(example_echocli)
add_example_target(example_echosvr)
add_example_target(example_poll)
add_example_target(example_setenv)
add_example_target(example_thread)

enable_testing()

macro(add_libco_test TEST_TARGET)
    add_executable("${TEST_TARGET}" "test/${TEST_TARGET}.cpp")
    target_compile_options("${TEST_TARGET}" PRIVATE ${LIBCO_COMMON_COMPILE_OPTIONS})
    target_compile_definitions("${TEST_TARGET}" PRIVATE ${LIBCO_PRIVATE_COMPILE_DEFINITIONS})
    target_link_libraries("${TEST_TARGET}" PRIVATE colib_static ${LIBCO_PLATFORM_LIBS} libco_warnings)
    add_test(NAME "${TEST_TARGET}" COMMAND "${TEST_TARGET}")
endmacro()

add_libco_test(test_co_routine)
add_libco_test(test_co_async)
add_libco_test(test_co_poll)
add_libco_test(test_public_api)

add_libco_test(test_runtime_boundaries)
add_libco_test(test_io_backend)
add_libco_test(test_connect)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
        AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/lint_self_test.sh")
    find_program(BASH_EXECUTABLE bash)
    if(NOT BASH_EXECUTABLE)
        message(FATAL_ERROR "bash is required to run lint_self_test")
    endif()
    add_test(NAME lint_self_test
            COMMAND "${BASH_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/test/lint_self_test.sh")
endif()
