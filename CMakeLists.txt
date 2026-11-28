cmake_minimum_required(VERSION 3.24)
project(StageDeck VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(
        /W4 /EHsc /utf-8 /permissive- /Zc:__cplusplus
        "$<$<CONFIG:Release>:/O2;/Ob2;/Oi;/Gw;/Gy;/GF;/Zc:inline>"
    )
    add_link_options("$<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>")
    add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

function(stagedeck_fix_msvc_include_prefix)
    # CMake can decode cl's UTF-8 /showIncludes output as the Windows legacy
    # code page during compiler detection. Ninja matches the prefix byte for byte.
    set(probe_dir "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/StageDeckShowIncludes")
    file(WRITE "${probe_dir}/probe.h" "#pragma once\n")
    file(WRITE "${probe_dir}/probe.cpp" "#include \"probe.h\"\n")
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /showIncludes /c probe.cpp
        WORKING_DIRECTORY "${probe_dir}"
        OUTPUT_VARIABLE includes
        ENCODING NONE
        COMMAND_ERROR_IS_FATAL ANY
    )
    if(NOT includes MATCHES "(^|\n)([^\r\n]+:[ \t]+)[A-Za-z]:")
        message(FATAL_ERROR "Could not recognize the MSVC /showIncludes prefix.")
    endif()

    # Keep CMake's normal decoding when cl actually emits a legacy code page.
    set(raw_prefix "${CMAKE_MATCH_2}")
    file(WRITE "${probe_dir}/prefix.txt" "${raw_prefix}")
    file(STRINGS "${probe_dir}/prefix.txt" utf8_prefix ENCODING UTF-8)
    if(raw_prefix STREQUAL utf8_prefix)
        set(CMAKE_CL_SHOWINCLUDES_PREFIX "${raw_prefix}" PARENT_SCOPE)
    endif()
endfunction()

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_GENERATOR MATCHES "^Ninja")
    stagedeck_fix_msvc_include_prefix()
endif()

add_subdirectory(src)
add_subdirectory(spike)
add_subdirectory(tests)
