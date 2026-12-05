# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
# Copyright (c) 2026 Sam Aaron
#
# Fetches WABT at the pinned release and builds its wasm2c tool for the build
# machine. wasm2c translates the sandbox module to C
# (CLOCKWORK_SANDBOX_MODULE). A native host compiles that C together with two
# things from the same checkout: the wasm2c runtime (wasm2c/wasm-rt*) and the
# SIMD headers the generated C includes (third_party/simde).
#
# The sandbox's memory checks are all code that wasm2c generates, so the pin
# is a commit hash and not just a tag: we fetch the tag and fail the
# configure if it does not resolve to the commit named below.
#
#   include(external/fetch-wabt.cmake)
#   clockwork_fetch_wabt()
#
# Sets CLOCKWORK_WABT_SOURCE_DIR and CLOCKWORK_WASM2C in the caller's scope,
# and defines the target clockwork_wasm2c, which builds the tool.

include(FetchContent)
include(ExternalProject)

# The commit that the GIT_TAG below must resolve to. scripts/sbom.mjs reads
# the tag from the FetchContent_Declare() call and compares it with the WABT
# entry in docs/components.cdx.json, so the tag is written there literally.
set(CLOCKWORK_WABT_COMMIT ff0ef7e0009402740c805a9744c09b05be063e48)

function(clockwork_fetch_wabt)
    message(STATUS "WABT: fetching the pinned release (Apache-2.0)")
    # Only two of WABT's submodules are needed: picosha2 (to build wasm2c) and
    # simde (included by the generated C).
    FetchContent_Declare(WABT
        GIT_REPOSITORY https://github.com/WebAssembly/wabt.git
        GIT_TAG        1.0.42
        GIT_SHALLOW    TRUE
        GIT_SUBMODULES third_party/picosha2 third_party/simde)
    FetchContent_GetProperties(WABT)
    if(NOT wabt_POPULATED)
        FetchContent_Populate(WABT)
    endif()
    find_package(Git REQUIRED)
    execute_process(COMMAND ${GIT_EXECUTABLE} -C "${wabt_SOURCE_DIR}" rev-parse HEAD
                    OUTPUT_VARIABLE _wabt_at OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE _wabt_rc)
    if(NOT _wabt_rc EQUAL 0 OR NOT _wabt_at STREQUAL CLOCKWORK_WABT_COMMIT)
        message(FATAL_ERROR
            "The WABT tag fetched is commit '${_wabt_at}', and the pin is "
            "${CLOCKWORK_WABT_COMMIT} (external/fetch-wabt.cmake)")
    endif()

    # wasm2c runs on the build machine even when configuring for another
    # target, so build it as a separate project with the build machine's
    # compiler. An Emscripten toolchain file is not passed on to it.
    set(_wabt_build "${CMAKE_BINARY_DIR}/wabt-host")
    set(_wasm2c "${_wabt_build}/wasm2c${CMAKE_HOST_EXECUTABLE_SUFFIX}")
    if(NOT TARGET clockwork_wasm2c)
        ExternalProject_Add(clockwork_wasm2c
            SOURCE_DIR "${wabt_SOURCE_DIR}"
            BINARY_DIR "${_wabt_build}"
            CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF -DBUILD_LIBWASM=OFF
                       -DBUILD_FUZZ_TOOLS=OFF -DWITH_WASI=OFF
            BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --config Release --target wasm2c
            INSTALL_COMMAND ""
            BUILD_BYPRODUCTS "${_wasm2c}")
    endif()
    set(CLOCKWORK_WABT_SOURCE_DIR "${wabt_SOURCE_DIR}" PARENT_SCOPE)
    set(CLOCKWORK_WASM2C "${_wasm2c}" PARENT_SCOPE)
endfunction()
