cmake_minimum_required(VERSION 3.20)
project(JmSharp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /W4)
else()
    add_compile_options(-Wall -Wextra -O2)
endif()

# Header-only shared definitions (IR format, opcodes, program model).
add_library(jms_core INTERFACE)
target_include_directories(jms_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

# Shared binary formats that BOTH sides read: the class description files
# (JCLS) are written by the compiler and parsed by the runtime, so the code
# lives in one library instead of being duplicated.
add_library(jms_common STATIC
    common/classfile.cpp)
target_link_libraries(jms_common PUBLIC jms_core)

# JDK front end: .msa assembly text AND the stage-2 .jms source compiler,
# both producing the same Program model -> .msrt v2.
add_library(jms_jdk STATIC
    jdk/assembler.cpp
    jdk/lexer.cpp
    jdk/parser.cpp
    jdk/codegen.cpp
    jdk/superalloc.cpp
    jdk/recur_opt.cpp
    jdk/stack_array.cpp
    jdk/range_opt.cpp
    jdk/bundle.cpp)
target_link_libraries(jms_jdk PUBLIC jms_core jms_common)

# ---------------------------------------------------------------------------
# libffi: a real foreign-function-interface library (upstream 3.8.0, MSYS2
# mingw-w64 package). The vendored Windows x64 build supplies headers plus a
# GNU import library (MinGW) and an MSVC import library generated from the
# DLL's export table with lib.exe. On other platforms the system libffi is
# located via find_path/find_library instead.
# ---------------------------------------------------------------------------
set(JMS_LIBFFI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mingw64")
add_library(jms_libffi INTERFACE)
set(JMS_LIBFFI_DLL "")
if(WIN32 AND EXISTS "${JMS_LIBFFI_ROOT}/include/ffi.h")
    target_include_directories(jms_libffi INTERFACE "${JMS_LIBFFI_ROOT}/include")
    if(MSVC)
        set(JMS_LIBFFI_IMPORT "${JMS_LIBFFI_ROOT}/lib/libffi_msvc.lib")
    else()
        set(JMS_LIBFFI_IMPORT "${JMS_LIBFFI_ROOT}/lib/libffi.dll.a")
    endif()
    if(NOT EXISTS "${JMS_LIBFFI_IMPORT}")
        message(FATAL_ERROR "missing libffi import library: ${JMS_LIBFFI_IMPORT}")
    endif()
    target_link_libraries(jms_libffi INTERFACE "${JMS_LIBFFI_IMPORT}")
    set(JMS_LIBFFI_DLL "${JMS_LIBFFI_ROOT}/bin/libffi-8.dll")
else()
    # Linux / macOS. Two obstacles on the Unix side:
    #   1. Homebrew ships libffi **keg-only** on macOS, so it is not on the
    #      default include/lib search path;
    #   2. the header and the library can live in different prefixes.
    # pkg-config solves both where it exists; the HINTS below cover macOS
    # installs that have no .pc file.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBFFI QUIET libffi)
    endif()
    if(LIBFFI_FOUND)
        target_include_directories(jms_libffi INTERFACE ${LIBFFI_INCLUDE_DIRS})
        target_link_directories(jms_libffi INTERFACE ${LIBFFI_LIBRARY_DIRS})
        target_link_libraries(jms_libffi INTERFACE ${LIBFFI_LIBRARIES})
    else()
        find_path(LIBFFI_INCLUDE_DIR ffi.h
            HINTS /opt/homebrew/opt/libffi/include
                  /usr/local/opt/libffi/include)
        find_library(LIBFFI_LIBRARY NAMES ffi libffi
            HINTS /opt/homebrew/opt/libffi/lib
                  /usr/local/opt/libffi/lib)
        if(NOT LIBFFI_INCLUDE_DIR OR NOT LIBFFI_LIBRARY)
            message(FATAL_ERROR
                "libffi not found. Install it first://n"
                "  Debian/Ubuntu : sudo apt-get install libffi-dev pkg-config\n"
                "  Fedora        : sudo dnf install libffi-devel\n"
                "  macOS         : brew install libffi pkg-config")
        endif()
        target_include_directories(jms_libffi INTERFACE "${LIBFFI_INCLUDE_DIR}")
        target_link_libraries(jms_libffi INTERFACE "${LIBFFI_LIBRARY}")
    endif()
endif()

# ---------------------------------------------------------------------------
# JER backend plugins (C ABI v1, pinned to JMS_IR_PROTOCOL_VERSION).
# Each platform backend is an independent library implementing
# jer/backend_api.h. A JER binary can link ALL of them (static registration,
# selected by platform fingerprint) or just ONE (single-platform JER), or
# load a .so/.dll exporting jms_backend_entry() at runtime.
# ---------------------------------------------------------------------------
option(JMS_BACKEND_X64   "Build the x86-64 (Win64/SysV) JER backend" ON)
option(JMS_BACKEND_ARM64 "Build the AArch64 JER backend" ON)
option(JMS_BACKEND_RISCV "Build the RISC-V refusal stub backend" ON)

add_library(jms_backend_api INTERFACE)
target_link_libraries(jms_backend_api INTERFACE jms_core)

add_library(jms_backend_support STATIC jer/backends/rwx.cpp)
target_link_libraries(jms_backend_support PUBLIC jms_backend_api)

set(JMS_BACKEND_LIBS jms_backend_support)
if(JMS_BACKEND_X64)
    add_library(jms_backend_x64 STATIC jer/backends/backend_x64.cpp)
    target_compile_definitions(jms_backend_x64 PUBLIC JMS_HAS_BACKEND_X64)
    target_link_libraries(jms_backend_x64 PUBLIC jms_backend_api)
    list(APPEND JMS_BACKEND_LIBS jms_backend_x64)
endif()
if(JMS_BACKEND_ARM64)
    add_library(jms_backend_arm64 STATIC jer/backends/backend_arm64.cpp)
    target_compile_definitions(jms_backend_arm64 PUBLIC JMS_HAS_BACKEND_ARM64)
    target_link_libraries(jms_backend_arm64 PUBLIC jms_backend_api)
    list(APPEND JMS_BACKEND_LIBS jms_backend_arm64)
endif()
if(JMS_BACKEND_RISCV)
    add_library(jms_backend_riscv STATIC jer/backends/backend_riscv.cpp)
    target_compile_definitions(jms_backend_riscv PUBLIC JMS_HAS_BACKEND_RISCV)
    target_link_libraries(jms_backend_riscv PUBLIC jms_backend_api)
    list(APPEND JMS_BACKEND_LIBS jms_backend_riscv)
endif()

# Optional loadable DSO plugins for JMS_BACKEND_PLUGIN / JMS_BACKEND_DIR.
# A DSO is built with the SAME toolchain as the host so its STL/image layout
# fingerprint matches; cross-STL mixing is refused by the handshake.
option(JMS_BACKEND_DSO "Build loadable DSO backend plugins" OFF)
if(JMS_BACKEND_DSO)
    # Independent of the static JMS_BACKEND_* switches: a single-platform JER
    # can statically link only x64 and load ARM64 on demand from a DSO.
    add_library(jms_backend_arm64_dso SHARED
        jer/backends/backend_arm64.cpp jer/backends/rwx.cpp)
    target_compile_definitions(jms_backend_arm64_dso PRIVATE JMS_BACKEND_DSO)
    target_link_libraries(jms_backend_arm64_dso PRIVATE jms_backend_api)
    set_target_properties(jms_backend_arm64_dso PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

# Minimal JER: read-only loader + interpreting runtime + libffi-driven bridge.
# JER core links NO compiler (jdk) code; only the frozen IR protocol in
# common/ and the registered backend plugins.
add_library(jms_jer STATIC jer/runtime.cpp jer/ffi.cpp jer/native.cpp
    jer/backend_registry.cpp jer/filesys.cpp jer/archive.cpp jer/disasm.cpp)
# i2wC is the vendored compressor behind `.irp` archives; only archive.cpp
# includes it, so the include path stays PRIVATE.
target_include_directories(jms_jer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/i2wC)
target_link_libraries(jms_jer PUBLIC jms_core jms_common jms_libffi
    ${JMS_BACKEND_LIBS})

# Pipe Layer: self-developed cross-platform named-pipe IPC (Windows Named Pipe
# / POSIX Unix domain socket), framing with JMP1 + CRC32.
add_library(jms_pipe STATIC pipe/pipe.cpp)
target_link_libraries(jms_pipe PUBLIC jms_core)

# LSP Layer: independent analysis layer producing the compact JLSF short file,
# bridged over the Pipe Layer. It reads the front end but is not linked into
# the runtime (JER).
add_library(jms_lsp STATIC
    lsp/lsp_short.cpp lsp/lsp_layer.cpp lsp/lsp_bridge.cpp)
target_link_libraries(jms_lsp PUBLIC jms_jdk jms_pipe)

# Unified CLI: build / dump / run / trace / selftest / lsp-*.
add_executable(jms cli/main.cpp)
target_link_libraries(jms PRIVATE jms_jdk jms_jer jms_lsp jms_pipe ${CMAKE_DL_LIBS})
if(JMS_LIBFFI_DLL)
    add_custom_command(TARGET jms POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${JMS_LIBFFI_DLL}" "$<TARGET_FILE_DIR:jms>")
endif()

# Native C ABI sample library, loaded at runtime through .abi declarations.
# Kept next to the executable so os_dlopen() can find it platform-independently.
add_library(ffi_sample SHARED native/ffi_sample.cpp)
set_target_properties(ffi_sample PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}")

# Convenience: put the binary at the project root so tests can find it easily.
set_target_properties(jms PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}")

# CTest entry point: run the same end-to-end regression against this build's binary.
# Usage: ctest --test-dir <build-dir> -C Release --output-on-failure
include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME e2e
                 COMMAND "${Python3_EXECUTABLE}"
                         "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.py"
                         "--bin" "$<TARGET_FILE:jms>"
                 WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
endif()
