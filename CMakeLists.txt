cmake_minimum_required(VERSION 3.20)

project(Lumen
    VERSION 2.0.0
    DESCRIPTION "Lumen - a statically typed, C++-style language with a JIT engine and C++ memory layout"
    LANGUAGES CXX)

option(LUMEN_BUILD_EXAMPLES "Build the host embedding examples" ON)
option(LUMEN_BUILD_TOOLS   "Build the developer tools (h2lum, lumen_check, lmd_inspect)" ON)

if(NOT WIN32)
    message(FATAL_ERROR "Lumen currently targets Windows (Win32/Win64). Build on Windows with MSVC or clang-cl.")
endif()

# ---------------------------------------------------------------------------
# Core language engine (lexer / parser / VM / JIT / builtins / tools + vendored
# AsmJit, built statically) as a single embeddable static library.
# ---------------------------------------------------------------------------
set(ASMJIT_SOURCES
    asmjit/core/arch_traits.cpp
    asmjit/core/assembler.cpp
    asmjit/core/builder.cpp
    asmjit/core/code_holder.cpp
    asmjit/core/code_writer.cpp
    asmjit/core/compiler.cpp
    asmjit/core/const_pool.cpp
    asmjit/core/cpu_info.cpp
    asmjit/core/debug_utils.cpp
    asmjit/core/emit_helper.cpp
    asmjit/core/emitter.cpp
    asmjit/core/emitter_utils.cpp
    asmjit/core/environment.cpp
    asmjit/core/error.cpp
    asmjit/core/error_handler.cpp
    asmjit/core/formatter.cpp
    asmjit/core/func.cpp
    asmjit/core/func_args_context.cpp
    asmjit/core/inst.cpp
    asmjit/core/inst_db.cpp
    asmjit/core/jit_allocator.cpp
    asmjit/core/jit_runtime.cpp
    asmjit/core/logger.cpp
    asmjit/core/pauth.cpp
    asmjit/core/ra_local.cpp
    asmjit/core/ra_pass.cpp
    asmjit/core/ra_stack.cpp
    asmjit/core/string.cpp
    asmjit/core/target.cpp
    asmjit/core/type.cpp
    asmjit/core/virt_mem.cpp
    asmjit/x86/x86_assembler.cpp
    asmjit/x86/x86_builder.cpp
    asmjit/x86/x86_compiler.cpp
    asmjit/x86/x86_emit_helper.cpp
    asmjit/x86/x86_formatter.cpp
    asmjit/x86/x86_func.cpp
    asmjit/x86/x86_inst_api.cpp
    asmjit/x86/x86_inst_db.cpp
    asmjit/x86/x86_ra_pass.cpp
    asmjit/arm/a64_assembler.cpp
    asmjit/arm/a64_builder.cpp
    asmjit/arm/a64_compiler.cpp
    asmjit/arm/a64_emit_helper.cpp
    asmjit/arm/a64_formatter.cpp
    asmjit/arm/a64_func.cpp
    asmjit/arm/a64_inst_api.cpp
    asmjit/arm/a64_inst_db.cpp
    asmjit/arm/a64_ra_pass.cpp
    asmjit/arm/arm_formatter.cpp
    asmjit/axl/arena.cpp
    asmjit/axl/arena_bit_set.cpp
    asmjit/axl/arena_hash.cpp
    asmjit/axl/arena_vector.cpp
    asmjit/ujit/uni_compiler_x86.cpp
    asmjit/ujit/vec_const_table.cpp
)

add_library(lumen STATIC
    LmLexer.cpp
    LmParser.cpp
    LmVm.cpp
    LmJit.cpp
    LmBuiltins.cpp
    LmTools.cpp
    ${ASMJIT_SOURCES}
)

target_compile_features(lumen PUBLIC cxx_std_20)
target_include_directories(lumen PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_compile_definitions(lumen PUBLIC ASMJIT_STATIC PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)

# Keep source encoding UTF-8 on MSVC; GNU-like clang defaults to UTF-8 already.
target_compile_options(lumen PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
)

# ---------------------------------------------------------------------------
# Install: install/<arch>/{include,lib}
# ---------------------------------------------------------------------------
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(LUMEN_ARCH_DIR x64)
else()
    set(LUMEN_ARCH_DIR x86)
endif()

install(TARGETS lumen ARCHIVE DESTINATION install/${LUMEN_ARCH_DIR}/lib)
install(FILES
    LmApi.h
    LmLexer.hpp
    LmParser.hpp
    LmVm.hpp
    LmTools.hpp
    LmJit.hpp
    DESTINATION install/${LUMEN_ARCH_DIR}/include)
install(DIRECTORY asmjit/ DESTINATION install/${LUMEN_ARCH_DIR}/include/asmjit
    FILES_MATCHING PATTERN "*.h")

# ---------------------------------------------------------------------------
# Examples: minimal host embedding demos, all self-contained.
# ---------------------------------------------------------------------------
if(LUMEN_BUILD_EXAMPLES)
    add_executable(HostStlDemo lib/Lmd_And_SLib_Demo/HostStlDemo.cpp)
    target_link_libraries(HostStlDemo PRIVATE lumen)

    add_executable(LumenLibraryDemo lib/Lmd_And_SLib_Demo/LumenLibrary_Demo.cpp)
    target_link_libraries(LumenLibraryDemo PRIVATE lumen)

    # The same source builds the native .lmd extension when LUMEN_BUILD_DLL is set.
    add_library(LumenDemoLmd SHARED lib/Lmd_And_SLib_Demo/LumenLibrary_Demo.cpp)
    target_link_libraries(LumenDemoLmd PRIVATE lumen)
    target_compile_definitions(LumenDemoLmd PRIVATE LUMEN_BUILD_DLL SHARED_API)

    # Host <-> script interop demo: the host passes C++ function pointers into
    # the script through LmVm::execute; the script calls them as native functions.
    add_executable(InteropDemo examples/interop/t.cpp)
    target_link_libraries(InteropDemo PRIVATE lumen)
endif()

# ---------------------------------------------------------------------------
# Tools
# ---------------------------------------------------------------------------
if(LUMEN_BUILD_TOOLS)
    add_executable(h2lum ShareTool/h2lum.cpp)
    target_compile_features(h2lum PRIVATE cxx_std_20)

    add_executable(lumen_check lumen-vscode/tools/lumen_check.cpp)
    target_link_libraries(lumen_check PRIVATE lumen)

    add_executable(lmd_inspect lumen-vscode/tools/lmd_inspect.cpp)
    target_link_libraries(lmd_inspect PRIVATE lumen)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING AND LUMEN_BUILD_EXAMPLES)
    add_test(NAME HostStlDemo COMMAND HostStlDemo)
    add_test(NAME LumenLibraryDemo COMMAND LumenLibraryDemo)
    add_test(NAME InteropDemo
        COMMAND InteropDemo
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/examples/interop)
endif()
