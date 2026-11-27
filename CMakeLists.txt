cmake_minimum_required(VERSION 3.25)
project(mapped_file_io LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "mapped_file_io requires a 64-bit target")
elseif(WIN32 AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR "The Windows backend requires native MSVC")
elseif(NOT WIN32 AND NOT UNIX)
    message(FATAL_ERROR "mapped_file_io requires POSIX or Windows")
endif()

option(MAPPED_FILE_IO_BUILD_TESTS "Build mapped_file_io contract tests" ${PROJECT_IS_TOP_LEVEL})
option(MAPPED_FILE_IO_BUILD_BENCHMARKS "Build mapped_file_io benchmarks" OFF)
option(MAPPED_FILE_IO_DISABLE_ATOMICS "Disable atomic overwrite support" OFF)

find_package(Threads REQUIRED)

# Build the production archive and private instrumented test variants identically.
function(mapped_file_io_library target)
    set(module_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    if(WIN32)
        set(backend windows)
    else()
        set(backend posix)
    endif()
    add_library(${target} STATIC
        "${module_dir}/src/mapped_file_io.cpp"
        "${module_dir}/src/mapped_file_io_${backend}.cpp")
    target_compile_features(${target} PUBLIC cxx_std_23)
    target_include_directories(${target} PUBLIC "${module_dir}/include")
    set_target_properties(${target} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_link_libraries(${target} PRIVATE Threads::Threads)
    if(WIN32)
        target_compile_options(${target} PUBLIC /EHsc)
        target_link_libraries(${target} PRIVATE Ntdll Advapi32)
    else()
        target_compile_definitions(${target} PRIVATE _FILE_OFFSET_BITS=64)
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(${target} INTERFACE
            LINKER:--export-dynamic-symbol=mapped_file_io_dispatcher_v1)
    endif()
    if(MAPPED_FILE_IO_DISABLE_ATOMICS)
        target_compile_definitions(${target} PRIVATE MAPPED_FILE_IO_DISABLE_ATOMICS)
    endif()
endfunction()

mapped_file_io_library(mapped_file_io)
add_library(mapped_file_io::mapped_file_io ALIAS mapped_file_io)

if(MAPPED_FILE_IO_BUILD_TESTS AND (NOT DEFINED BUILD_TESTING OR BUILD_TESTING))
    enable_testing()
    add_subdirectory(tests)
endif()
if(MAPPED_FILE_IO_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
