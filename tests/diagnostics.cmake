# Directory options cover the library, test executables and independently linked plugins.
# This file is included only by standalone test builds.
option(MAPPED_FILE_IO_STRICT_WARNINGS "Treat maintainer warnings as errors" ON)
if(MAPPED_FILE_IO_STRICT_WARNINGS)
    if(MSVC)
        add_compile_options(/W4 /WX -Wshadow)
        add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    elseif(CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        add_compile_options(-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion
            -Wshadow -Wformat=2 -Wundef -Wcast-qual -Wcast-align -Wnull-dereference
            -Wswitch-enum -Wfloat-equal -Wvla -Wdouble-promotion -Wstrict-prototypes)
        if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
            add_compile_options(-Wduplicated-cond -Wduplicated-branches -Wlogical-op
                -Wformat-overflow=2 -Wformat-truncation=2 -Wcast-align=strict)
        else()
            add_compile_options(-Wthread-safety -Wconditional-uninitialized -Wextra-semi)
        endif()
    endif()
endif()

set(MAPPED_FILE_IO_SANITIZER "none" CACHE STRING "Instrument the library and its tests")
set(profiles none address,undefined address undefined thread memory leak)
set_property(CACHE MAPPED_FILE_IO_SANITIZER PROPERTY STRINGS ${profiles})
if(NOT MAPPED_FILE_IO_SANITIZER IN_LIST profiles)
    message(FATAL_ERROR "Unknown MAPPED_FILE_IO_SANITIZER: ${MAPPED_FILE_IO_SANITIZER}")
endif()
if(MAPPED_FILE_IO_SANITIZER STREQUAL "none")
    return()
endif()
if(MSVC AND NOT MAPPED_FILE_IO_SANITIZER MATCHES "^(undefined|address|address,undefined)$")
    message(FATAL_ERROR "clang-cl supports the address and undefined profiles")
endif()
if(MAPPED_FILE_IO_SANITIZER STREQUAL "memory" AND
   NOT (CMAKE_C_COMPILER_ID STREQUAL "Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    message(FATAL_ERROR "The memory profile requires Clang on Linux")
endif()
add_compile_options("-fsanitize=${MAPPED_FILE_IO_SANITIZER}" -fno-sanitize-recover=all)
if(NOT MSVC)
    add_compile_options(-fno-omit-frame-pointer)
    add_link_options("-fsanitize=${MAPPED_FILE_IO_SANITIZER}")
else()
    # CMake drives the linker directly. Make the clang-cl runtimes available
    # to the linker for the executables and the independently loaded modules.
    execute_process(COMMAND "${CMAKE_C_COMPILER}" /clang:--print-resource-dir
        OUTPUT_VARIABLE resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set(sanitizer_runtime_dir "${resource_dir}/lib/windows")
    add_link_options("/libpath:${sanitizer_runtime_dir}")
    if(MAPPED_FILE_IO_SANITIZER MATCHES "address")
        set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
        add_link_options(clang_rt.asan_dynamic-x86_64.lib
            /wholearchive:clang_rt.asan_dynamic_runtime_thunk-x86_64.lib)
    endif()
endif()

function(mapped_file_io_test_environment)
    get_property(tests DIRECTORY PROPERTY TESTS)
    if(UNIX)
        # The fixtures use real SIGBUS to exercise the library's recovery handler.
        foreach(runtime IN ITEMS ASAN LSAN MSAN TSAN)
            set_property(TEST ${tests} APPEND PROPERTY ENVIRONMENT "${runtime}_OPTIONS=handle_sigbus=0:halt_on_error=1")
        endforeach()
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET plugin_test_host AND
           MAPPED_FILE_IO_SANITIZER MATCHES "address")
            set_property(TEST plugin_lifetime plugin_race APPEND PROPERTY ENVIRONMENT
                "PYTHONMALLOC=malloc" "MAPPED_FILE_IO_CHECK_PLUGIN_LEAKS=1")
        endif()
    elseif(MSVC AND MAPPED_FILE_IO_SANITIZER MATCHES "address")
        string(REPLACE ";" "\;" runtime_path "${sanitizer_runtime_dir};$ENV{PATH}")
        set_property(TEST ${tests} APPEND PROPERTY ENVIRONMENT "PATH=${runtime_path}")
    endif()
endfunction()
cmake_language(DEFER CALL mapped_file_io_test_environment)
