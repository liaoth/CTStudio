cmake_minimum_required(VERSION 3.24)
project(XRayWorX VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "XRayWorX targets Windows x64")
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(XRAYWORX_BUILD_SHARED "Build DLLs instead of static libraries" ON)
option(XRAYWORX_BUILD_QT "Build Qt Core signal adapter" ON)
option(XRAYWORX_BUILD_EXAMPLES "Build command line and Qt examples" ON)
option(XRAYWORX_BUILD_TESTS "Build offline tests" ON)
option(XRAYWORX_INSTALL "Install XRayWorX targets and documentation" ${PROJECT_IS_TOP_LEVEL})
set(XRAYWORX_SDK_ROOT "$ENV{XRAYWORX_SDK_ROOT}" CACHE PATH
    "Vendor X-COM directory containing XRAYWorXBase.tlb and XRAYWorXBaseCOM.tlb")

set(_xrayworx_tlb_dir "")
if(XRAYWORX_SDK_ROOT)
    if(EXISTS "${XRAYWORX_SDK_ROOT}/XRAYWorXBase.tlb" AND
       EXISTS "${XRAYWORX_SDK_ROOT}/XRAYWorXBaseCOM.tlb")
        set(_xrayworx_tlb_dir "${XRAYWORX_SDK_ROOT}")
    elseif(EXISTS "${XRAYWORX_SDK_ROOT}/ConnectionSampleCOM/ConnectionSampleCOM/XRAYWorXBase.tlb" AND
           EXISTS "${XRAYWORX_SDK_ROOT}/ConnectionSampleCOM/ConnectionSampleCOM/XRAYWorXBaseCOM.tlb")
        set(_xrayworx_tlb_dir "${XRAYWORX_SDK_ROOT}/ConnectionSampleCOM/ConnectionSampleCOM")
    else()
        message(FATAL_ERROR
            "XRAYWORX_SDK_ROOT (${XRAYWORX_SDK_ROOT}) must contain XRAYWorXBase.tlb and XRAYWorXBaseCOM.tlb")
    endif()
endif()

set(_kind STATIC)
if(XRAYWORX_BUILD_SHARED)
    set(_kind SHARED)
endif()

add_library(xrayworx_core ${_kind}
    src/Source.cpp
    src/SimulatedBackend.cpp)
add_library(XRayWorX::Core ALIAS xrayworx_core)
set_target_properties(xrayworx_core PROPERTIES EXPORT_NAME Core DEBUG_POSTFIX d)
target_compile_features(xrayworx_core PUBLIC cxx_std_20)
target_include_directories(xrayworx_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_definitions(xrayworx_core PRIVATE XRAYWORX_BUILD WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(xrayworx_core PRIVATE ole32 oleaut32)
if(NOT XRAYWORX_BUILD_SHARED)
    target_compile_definitions(xrayworx_core PUBLIC XRAYWORX_STATIC)
endif()

if(_xrayworx_tlb_dir)
    target_sources(xrayworx_core PRIVATE src/ComBackend.cpp)
    target_include_directories(xrayworx_core SYSTEM PRIVATE "${_xrayworx_tlb_dir}")
    message(STATUS "XRayWorX: real X-COM backend enabled using TLBs from ${_xrayworx_tlb_dir}")
else()
    target_sources(xrayworx_core PRIVATE src/ComUnavailable.cpp)
    message(STATUS "XRayWorX: no XRAYWORX_SDK_ROOT provided; simulator available, real COM backend returns Unsupported")
endif()

if(MSVC)
    target_compile_options(xrayworx_core PRIVATE /W4 /permissive- /utf-8)
endif()

if(XRAYWORX_INSTALL)
    install(TARGETS xrayworx_core EXPORT XRayWorXCoreTargets
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(EXPORT XRayWorXCoreTargets NAMESPACE XRayWorX::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/XRayWorX)
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()

if(XRAYWORX_BUILD_QT)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Core)
    add_library(xrayworx_qt ${_kind}
        src/QtSource.cpp
        include/xrayworx/QtSource.h)
    add_library(XRayWorX::Qt ALIAS xrayworx_qt)
    set_target_properties(xrayworx_qt PROPERTIES EXPORT_NAME Qt AUTOMOC ON DEBUG_POSTFIX d)
    target_link_libraries(xrayworx_qt PUBLIC XRayWorX::Core Qt6::Core)
    target_compile_definitions(xrayworx_qt PRIVATE XRAYWORX_QT_BUILD)
    if(MSVC)
        target_compile_options(xrayworx_qt PRIVATE /W4 /permissive- /utf-8)
    endif()
    if(XRAYWORX_INSTALL)
        install(TARGETS xrayworx_qt EXPORT XRayWorXQtTargets
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
        install(EXPORT XRayWorXQtTargets NAMESPACE XRayWorX::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/XRayWorX)
    endif()
endif()

if(XRAYWORX_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(XRAYWORX_BUILD_TESTS)
    enable_testing()
    set(XRAYWORX_SDK_ROOT "${_xrayworx_tlb_dir}")
    add_subdirectory(tests)
endif()

if(XRAYWORX_INSTALL)
    configure_package_config_file(cmake/XRayWorXConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/XRayWorXConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/XRayWorX)
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/XRayWorXConfigVersion.cmake
        VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/XRayWorXConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/XRayWorXConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/XRayWorX)
    install(DIRECTORY examples/ DESTINATION ${CMAKE_INSTALL_DATADIR}/XRayWorX/examples)
    install(DIRECTORY docs/ DESTINATION ${CMAKE_INSTALL_DATADIR}/XRayWorX/docs)
    install(FILES README.md DESTINATION ${CMAKE_INSTALL_DATADIR}/XRayWorX)
endif()
