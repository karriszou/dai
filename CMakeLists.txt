cmake_minimum_required(VERSION 3.20)
project(Dai LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# LLVM discovery: prefer the vendored copy, then -DDAI_LLVM_ROOT, then
# LLVM_ROOT env, then the platform's default install location.
set(DAI_VENDOR_LLVM "${CMAKE_CURRENT_SOURCE_DIR}/vendor/llvm")
set(DAI_LLVM_ROOT "" CACHE PATH "LLVM installation root")
if(NOT DAI_LLVM_ROOT)
    if(EXISTS "${DAI_VENDOR_LLVM}/include/llvm-c/Core.h")
        set(DAI_LLVM_ROOT "${DAI_VENDOR_LLVM}")
    elseif(DEFINED ENV{LLVM_ROOT} AND EXISTS "$ENV{LLVM_ROOT}/include/llvm-c/Core.h")
        set(DAI_LLVM_ROOT "$ENV{LLVM_ROOT}")
    elseif(WIN32 AND EXISTS "C:/Program Files/LLVM/include/llvm-c/Core.h")
        set(DAI_LLVM_ROOT "C:/Program Files/LLVM")
    elseif(UNIX)
        # Distributions install LLVM under /usr/lib/llvm-<version>.
        find_program(DAI_LLVM_CONFIG NAMES llvm-config
                     HINTS ENV LLVM_CONFIG
                     DOC "llvm-config used to locate LLVM")
        if(DAI_LLVM_CONFIG)
            execute_process(COMMAND "${DAI_LLVM_CONFIG}" --prefix
                            OUTPUT_VARIABLE DAI_LLVM_PREFIX
                            OUTPUT_STRIP_TRAILING_WHITESPACE
                            ERROR_QUIET)
            if(DAI_LLVM_PREFIX AND EXISTS "${DAI_LLVM_PREFIX}/include/llvm-c/Core.h")
                set(DAI_LLVM_ROOT "${DAI_LLVM_PREFIX}")
            endif()
        endif()
        if(NOT DAI_LLVM_ROOT)
            file(GLOB DAI_LLVM_DIRS "/usr/lib/llvm-*")
            list(SORT DAI_LLVM_DIRS COMPARE NATURAL ORDER DESCENDING)
            foreach(candidate IN LISTS DAI_LLVM_DIRS)
                if(EXISTS "${candidate}/include/llvm-c/Core.h")
                    set(DAI_LLVM_ROOT "${candidate}")
                    break()
                endif()
            endforeach()
        endif()
        if(NOT DAI_LLVM_ROOT AND EXISTS "/usr/include/llvm-c/Core.h")
            set(DAI_LLVM_ROOT "/usr")
        endif()
    endif()
endif()

if(NOT DAI_LLVM_ROOT)
    message(FATAL_ERROR "LLVM not found. Configure with -DDAI_LLVM_ROOT=<llvm root>")
endif()

message(STATUS "Dai: using LLVM at ${DAI_LLVM_ROOT}")

file(GLOB DAI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
add_executable(dai ${DAI_SOURCES})

target_include_directories(dai PRIVATE "${DAI_LLVM_ROOT}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")

if(MSVC)
    target_compile_definitions(dai PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(dai PRIVATE /W3 /Zc:__cplusplus)
else()
    target_compile_options(dai PRIVATE -Wall -Wextra)
endif()

set(DAI_LLVM_LIBS "")
find_library(DAI_LLVM_C_LIB NAMES LLVM-C LLVM-C.lib libLLVM-C.so
             PATHS "${DAI_LLVM_ROOT}/lib" NO_DEFAULT_PATH)
if(NOT DAI_LLVM_C_LIB)
    file(GLOB DAI_LLVM_C_CANDIDATES
         "${DAI_LLVM_ROOT}/lib/LLVM-C*.lib"
         "${DAI_LLVM_ROOT}/lib/libLLVM-C*")
    if(DAI_LLVM_C_CANDIDATES)
        list(GET DAI_LLVM_C_CANDIDATES 0 DAI_LLVM_C_LIB)
    endif()
endif()

if(DAI_LLVM_C_LIB)
    list(APPEND DAI_LLVM_LIBS "${DAI_LLVM_C_LIB}")
elseif(UNIX AND DAI_LLVM_CONFIG)
    # Distributions usually ship the C API inside libLLVM-<version>.so.
    execute_process(COMMAND "${DAI_LLVM_CONFIG}" --libs --system-libs --link-shared
                    OUTPUT_VARIABLE DAI_LLVM_CONFIG_LIBS
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(NOT DAI_LLVM_CONFIG_LIBS)
        execute_process(COMMAND "${DAI_LLVM_CONFIG}" --libs --system-libs
                        OUTPUT_VARIABLE DAI_LLVM_CONFIG_LIBS
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
    separate_arguments(DAI_LLVM_CONFIG_LIBS UNIX_COMMAND "${DAI_LLVM_CONFIG_LIBS}")
    set(DAI_LLVM_LIBS ${DAI_LLVM_CONFIG_LIBS})
endif()

if(NOT DAI_LLVM_LIBS)
    file(GLOB DAI_LLVM_SHARED
         "${DAI_LLVM_ROOT}/lib/libLLVM-*.so"
         "${DAI_LLVM_ROOT}/lib/libLLVM.so")
    if(DAI_LLVM_SHARED)
        list(GET DAI_LLVM_SHARED 0 DAI_LLVM_SHARED_LIB)
        set(DAI_LLVM_LIBS "${DAI_LLVM_SHARED_LIB}")
    endif()
endif()

if(NOT DAI_LLVM_LIBS)
    message(FATAL_ERROR "LLVM-C import library not found under ${DAI_LLVM_ROOT}/lib")
endif()

target_link_libraries(dai PRIVATE ${DAI_LLVM_LIBS})

if(WIN32)
    if(EXISTS "${DAI_LLVM_ROOT}/bin/LLVM-C.dll")
        add_custom_command(TARGET dai POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${DAI_LLVM_ROOT}/bin/LLVM-C.dll"
                "$<TARGET_FILE_DIR:dai>/LLVM-C.dll")
    endif()
else()
    find_package(Threads REQUIRED)
    target_link_libraries(dai PRIVATE Threads::Threads ${CMAKE_DL_LIBS})

    # "dai" links user programs against this runtime object by default, so it
    # must sit next to the compiler executable.
    add_custom_command(TARGET dai POST_BUILD
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++17 -O2 -DDAI_RUNTIME_OBJECT
                -I"${CMAKE_CURRENT_SOURCE_DIR}/src"
                -c "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime.cpp"
                -o "$<TARGET_FILE_DIR:dai>/runtime.o"
        VERBATIM)
endif()
