cmake_minimum_required(VERSION 3.24)
project(CTStudioExamplePlugins LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CTSTUDIO_SDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    CACHE PATH "Path to CTStudio include directory containing ctstudio_plugin_abi and ctstudio_plugin_sdk")

if(NOT EXISTS "${CTSTUDIO_SDK_INCLUDE_DIR}/ctstudio_plugin_abi/ct_plugin_common.h")
    message(FATAL_ERROR "ct_plugin_common.h not found under CTSTUDIO_SDK_INCLUDE_DIR=${CTSTUDIO_SDK_INCLUDE_DIR}")
endif()

function(ct_add_example_plugin target src_file manifest_file out_subdir)
    add_library(${target} SHARED "${src_file}")
    target_include_directories(${target} PRIVATE "${CTSTUDIO_SDK_INCLUDE_DIR}")
    set_target_properties(${target} PROPERTIES
        PREFIX ""
        OUTPUT_NAME "${target}"
        DEBUG_POSTFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${out_subdir}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${out_subdir}")
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
        target_compile_definitions(${target} PRIVATE NOMINMAX)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/${manifest_file}"
            "$<TARGET_FILE_DIR:${target}>/manifest.json"
        COMMENT "Staging manifest.json for ${target}")
endfunction()

ct_add_example_plugin(
    ct_plugin_algo_gain_offset
    algo_gain_offset/GainOffsetPlugin.cpp
    algo_gain_offset/manifest.json
    algo_gain_offset)

ct_add_example_plugin(
    ct_plugin_sim_detector
    device_sim_detector/SimDetectorPlugin.cpp
    device_sim_detector/manifest.json
    device_sim_detector)
