cmake_minimum_required(VERSION 3.25)
project(CTStudio VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# QWindowKit uses Qt private headers; this must be set before find_package.
set(QT_FIND_PRIVATE_MODULES ON)
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Svg)
qt_standard_project_setup()

# OpenCV 4.12 (core, imgproc, photo, ximgproc, xphoto), rafat/wavelib, and ZLIB (.nii.gz)
find_package(OpenCV REQUIRED COMPONENTS core imgproc photo ximgproc xphoto)
find_package(wavelib CONFIG REQUIRED)
find_package(ZLIB REQUIRED)

include(FetchContent)
include(CMakePackageConfigHelpers)

# ---------------------------------------------------------------------------
# QWindowKit 1.5.1 (Apache-2.0), pinned to the merged #258 fix.
#
# SARibbon's bundled QWK 1.5.0 has the #256 native-child stripe/flicker bug on
# Qt 6.10+; 1.5.1 (commit 99f08b1) only applies the custom frame to the
# managed top-level window. Build it statically so no QWK DLL is deployed.
# ---------------------------------------------------------------------------
set(QWINDOWKIT_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_WIDGETS ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_QUICK OFF CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QWINDOWKIT_BUILD_DOCUMENTATIONS OFF CACHE BOOL "" FORCE)
set(QWINDOWKIT_INSTALL ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_ENABLE_WINDOWS_SYSTEM_BORDERS ON CACHE BOOL "" FORCE)
FetchContent_Declare(qwindowkit
    GIT_REPOSITORY https://github.com/stdware/qwindowkit.git
    GIT_TAG 99f08b16f74b957fd1c66919db48e949475e344f
    GIT_PROGRESS TRUE)
FetchContent_MakeAvailable(qwindowkit)

# ---------------------------------------------------------------------------
# Qt Advanced Docking System 5.1.1 (LGPL-2.1)
# Shared build keeps the LGPL relinking obligation straightforward.
# ---------------------------------------------------------------------------
set(BUILD_STATIC OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QTADS_VERSION 5.1.1)
FetchContent_Declare(qt_advanced_docking
    URL https://codeload.github.com/githubuser0xFFFF/Qt-Advanced-Docking-System/tar.gz/refs/tags/v5.1.1
    URL_HASH SHA256=9ce947acbb1984946f9145c976e42e6984f99b98fb414dd7354a290af6d4ff04
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(qt_advanced_docking)

# ---------------------------------------------------------------------------
# SARibbon 2.9.7 (MIT). Static build avoids a second runtime DLL.
#
# Fetched via Git rather than the GitHub tar.gz archive: the archive contains
# entries that CMake 4.0/libarchive cannot extract on Windows ("Invalid empty
# pathname"). The commit below is the v2.9.7 tag commit.
# ---------------------------------------------------------------------------
set(SARIBBON_BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(SARIBBON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SARIBBON_INSTALL_IN_CURRENT_DIR OFF CACHE BOOL "" FORCE)
set(SARIBBON_USE_FRAMELESS_LIB ON CACHE BOOL "" FORCE)
set(SARIBBON_ENABLE_SNAPLAYOUT ON CACHE BOOL "" FORCE)
set(SARIBBON_QWK_AUTO_INIT_SUBMODULE OFF CACHE BOOL "" FORCE)
# SARibbon passes CMAKE_DEBUG_POSTFIX directly to set_target_properties(); an
# empty value is a CMake error on reconfigure. Keep a non-empty dependency
# postfix here and clear DEBUG_POSTFIX on our own targets below.
set(CMAKE_DEBUG_POSTFIX "d" CACHE STRING "Debug postfix for dependency targets" FORCE)
FetchContent_Declare(saribbon
    GIT_REPOSITORY https://github.com/czyt1988/SARibbon.git
    GIT_TAG 959e2049197ba1a5561e42832c2f9c1671196df7
    GIT_PROGRESS TRUE)
FetchContent_MakeAvailable(saribbon)

# ---------------------------------------------------------------------------
# spdlog 1.17.0 (MIT)
# ---------------------------------------------------------------------------
set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(spdlog
    URL https://codeload.github.com/gabime/spdlog/tar.gz/refs/tags/v1.17.0
    URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(spdlog)

# Resolve the ADS target and put the shared DLL next to the application and
# test executables so no PATH changes are needed.
if(TARGET qtadvanceddocking-qt6)
    set(CT_ADS_TARGET qtadvanceddocking-qt6)
elseif(TARGET ads::qtadvanceddocking)
    set(CT_ADS_TARGET ads::qtadvanceddocking)
else()
    message(FATAL_ERROR "Qt Advanced Docking System target was not created")
endif()
if(TARGET qtadvanceddocking-qt6)
    set_target_properties(qtadvanceddocking-qt6 PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}")
endif()

function(ct_enable_utf8 target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8)
    endif()
endfunction()

# The reusable workbench has no CTStudio headers in its public interface.
add_library(WorkbenchCore SHARED
    workbench/core/Logging.cpp
    workbench/core/SettingsStore.cpp
    include/workbench/ApplicationInfo.h
    include/workbench/Logging.h
    include/workbench/SettingsStore.h)
add_library(WorkbenchKit::Core ALIAS WorkbenchCore)
target_include_directories(WorkbenchCore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(WorkbenchCore PUBLIC Qt6::Core PRIVATE spdlog::spdlog)
target_compile_definitions(WorkbenchCore PRIVATE WORKBENCH_CORE_BUILD)
ct_enable_utf8(WorkbenchCore)

add_library(WorkbenchWidgets SHARED
    workbench/widgets/CommandRegistry.cpp
    workbench/widgets/CommandSearch.cpp
    workbench/widgets/DockLayout.cpp
    workbench/widgets/DockFocusFrame.cpp
    workbench/widgets/DocumentHost.cpp
    workbench/widgets/Services.cpp
    workbench/widgets/WorkbenchShell.cpp
    include/workbench/CommandRegistry.h
    include/workbench/CommandSearch.h
    include/workbench/DocumentHost.h
    include/workbench/DockLayout.h
    include/workbench/DockFocusFrame.h
    include/workbench/Services.h
    include/workbench/WorkbenchContext.h
    include/workbench/WorkbenchShell.h)
add_library(WorkbenchKit::Widgets ALIAS WorkbenchWidgets)
target_include_directories(WorkbenchWidgets PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(WorkbenchWidgets
    PUBLIC WorkbenchCore Qt6::Widgets
    PRIVATE ${CT_ADS_TARGET} SARibbonBar Qt6::Svg)
target_compile_definitions(WorkbenchWidgets PRIVATE WORKBENCH_WIDGETS_BUILD)
ct_enable_utf8(WorkbenchWidgets)
set_target_properties(WorkbenchCore WorkbenchWidgets PROPERTIES
    DEBUG_POSTFIX "" EXPORT_NAME Core)
set_target_properties(WorkbenchWidgets PROPERTIES EXPORT_NAME Widgets)

# ---------------------------------------------------------------------------
# Device Adapters & Industrial Acquisition Core (Section 5.2 of Spec)
# ---------------------------------------------------------------------------
option(CTSTUDIO_BUILD_VAREX4343HE "Build Varex 4343HE detector library" ON)
if(CTSTUDIO_BUILD_VAREX4343HE)
    set(VAREX4343HE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(VAREX4343HE_BUILD_QT OFF CACHE BOOL "" FORCE)
    set(VAREX4343HE_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(VAREX4343HE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(devices/varex4343he)
endif()

option(CTSTUDIO_BUILD_XRAYWORX "Build X-RAY WorX source library" ON)
if(CTSTUDIO_BUILD_XRAYWORX)
    set(XRAYWORX_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(XRAYWORX_BUILD_QT OFF CACHE BOOL "" FORCE)
    set(XRAYWORX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(XRAYWORX_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(devices/xrayworx)
endif()

add_library(ct_adapter_s300 STATIC
    devices/s300_xcom/S300XComSource.cpp
    devices/s300_xcom/S300XComSource.h)
target_include_directories(ct_adapter_s300 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/s300_xcom)
target_link_libraries(ct_adapter_s300 PUBLIC XRayWorX::Core)
ct_enable_utf8(ct_adapter_s300)
set_target_properties(ct_adapter_s300 PROPERTIES DEBUG_POSTFIX "")

add_library(ct_adapter_s600 STATIC
    devices/s600/S600Source.cpp
    devices/s600/S600Source.h)
target_include_directories(ct_adapter_s600 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/s600)
ct_enable_utf8(ct_adapter_s600)
set_target_properties(ct_adapter_s600 PROPERTIES DEBUG_POSTFIX "")

add_library(ct_adapter_dline STATIC
    devices/dline/DLineDetector.cpp
    devices/dline/DLineDetector.h)
target_include_directories(ct_adapter_dline PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/dline)
ct_enable_utf8(ct_adapter_dline)
set_target_properties(ct_adapter_dline PROPERTIES DEBUG_POSTFIX "")

add_library(ct_adapter_motion STATIC
    devices/motion/MotionAndAuxAdapters.cpp
    devices/motion/MotionAndAuxAdapters.h)
target_include_directories(ct_adapter_motion PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/motion)
ct_enable_utf8(ct_adapter_motion)
set_target_properties(ct_adapter_motion PROPERTIES DEBUG_POSTFIX "")

add_library(ct_adapter_safety STATIC
    devices/safety_io/SafetyMonitor.cpp
    devices/safety_io/SafetyMonitor.h)
target_include_directories(ct_adapter_safety PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/safety_io)
ct_enable_utf8(ct_adapter_safety)
set_target_properties(ct_adapter_safety PROPERTIES DEBUG_POSTFIX "")

add_library(ct_acquisition_core STATIC
    src/acquisition/DomainTypes.h
    src/acquisition/DeviceInterfaces.h
    src/acquisition/VarexD4343Adapter.cpp
    src/acquisition/VarexD4343Adapter.h
    src/acquisition/AlarmAuditService.cpp
    src/acquisition/AlarmAuditService.h
    src/acquisition/CalibrationCatalog.cpp
    src/acquisition/CalibrationCatalog.h
    src/acquisition/RunStore.cpp
    src/acquisition/RunStore.h
    src/acquisition/DeviceManager.cpp
    src/acquisition/DeviceManager.h
    src/acquisition/AcquisitionService.cpp
    src/acquisition/AcquisitionService.h
    src/acquisition/AcquisitionRuntime.cpp
    src/acquisition/AcquisitionRuntime.h)
target_include_directories(ct_acquisition_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition)
target_link_libraries(ct_acquisition_core PUBLIC
    Qt6::Core
    Varex4343HE::Core
    ct_adapter_s300
    ct_adapter_s600
    ct_adapter_dline
    ct_adapter_motion
    ct_adapter_safety)
ct_enable_utf8(ct_acquisition_core)
set_target_properties(ct_acquisition_core PROPERTIES DEBUG_POSTFIX "")

# ---------------------------------------------------------------------------
# Application targets
# ---------------------------------------------------------------------------

add_library(ct_logging INTERFACE)
target_include_directories(ct_logging INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_logging INTERFACE WorkbenchCore)

# ---------------------------------------------------------------------------
# OpenCV + GitHub OSS Image Processing & Industrial Metrology Core
# ---------------------------------------------------------------------------
add_library(ct_image_processing STATIC
    src/processing/CvQtBridge.h
    src/processing/ImageFilterFramework.h
    src/processing/DenoisingAlgorithms.cpp
    src/processing/MetrologyFramework.h
    src/processing/MetrologyFramework.cpp
    third_party/edges_subpix/EdgesSubPix.h
    third_party/edges_subpix/EdgesSubPix.cpp)
target_include_directories(ct_image_processing PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/edges_subpix
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(ct_image_processing
    PUBLIC Qt6::Gui opencv_core opencv_imgproc opencv_photo opencv_ximgproc opencv_xphoto
    PRIVATE wavelib::wavelib)
ct_enable_utf8(ct_image_processing)
set_target_properties(ct_image_processing PROPERTIES DEBUG_POSTFIX "")

# Copy OpenCV & ZLIB runtime DLLs next to executables in the build tree once
set(CT_RUNTIME_DLL_STAMP "${CMAKE_BINARY_DIR}/runtime-dlls.stamp")
get_filename_component(_ct_zlib_lib_dir "${ZLIB_LIBRARY_RELEASE}" DIRECTORY)
if(NOT _ct_zlib_lib_dir)
    get_filename_component(_ct_zlib_lib_dir "${ZLIB_LIBRARIES}" DIRECTORY)
endif()
get_filename_component(_ct_vcpkg_root "${_ct_zlib_lib_dir}" DIRECTORY)
set(_ct_zlib_dll_rel "${_ct_vcpkg_root}/bin/z.dll")
set(_ct_zlib_dll_dbg "${_ct_vcpkg_root}/debug/bin/zd.dll")
set(_ct_zlib_copy_cmds "")
if(EXISTS "${_ct_zlib_dll_rel}")
    list(APPEND _ct_zlib_copy_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_ct_zlib_dll_rel}" "${CMAKE_BINARY_DIR}")
endif()
if(EXISTS "${_ct_zlib_dll_dbg}")
    list(APPEND _ct_zlib_copy_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_ct_zlib_dll_dbg}" "${CMAKE_BINARY_DIR}")
endif()
add_custom_command(OUTPUT "${CT_RUNTIME_DLL_STAMP}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            "$<TARGET_FILE_DIR:opencv_core>"
            "${CMAKE_BINARY_DIR}"
    ${_ct_zlib_copy_cmds}
    COMMAND ${CMAKE_COMMAND} -E touch "${CT_RUNTIME_DLL_STAMP}"
    COMMENT "Copying OpenCV and ZLIB runtime DLLs to build directory")
add_custom_target(ct_opencv_dlls DEPENDS "${CT_RUNTIME_DLL_STAMP}")

add_library(ct_image_core STATIC
    src/AppSettings.cpp
    src/AppSettings.h
    src/NotificationManager.cpp
    src/NotificationManager.h
    src/io/CtImageCodec.cpp
    src/io/CtImageCodec.h
    src/ImageHistoryStack.h
    src/TestImages.cpp
    src/TestImages.h
    # Unified UI Theme & Icons (loads design/design-tokens.json + resources/themes/*.qss)
    src/ui/theme/ThemeManager.cpp
    src/ui/theme/ThemeManager.h
    src/ui/theme/IconManager.cpp
    src/ui/theme/IconManager.h
    # Reusable UI Components, Dialogs & Windows
    src/ui/components/UiPrimitives.cpp
    src/ui/components/UiPrimitives.h
    src/ui/components/ImageCanvas.cpp
    src/ui/components/ImageCanvas.h
    src/ui/dialogs/ImageSaveDialog.cpp
    src/ui/dialogs/ImageSaveDialog.h
    src/ui/dialogs/RawImportDialog.cpp
    src/ui/dialogs/RawImportDialog.h
    src/ui/windows/ImageWindow.cpp
    src/ui/windows/ImageWindow.h
    resources/resources.qrc)
set_target_properties(ct_image_core PROPERTIES AUTORCC ON)
qt_add_resources(ct_image_core "ct_design_tokens"
    PREFIX "/ct/design"
    BASE design
    FILES design/design-tokens.json)
target_include_directories(ct_image_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_image_core
    PUBLIC Qt6::Widgets ${CT_ADS_TARGET} WorkbenchWidgets ct_image_processing
    PRIVATE ct_logging Qt6::Gui Qt6::Svg ZLIB::ZLIB)
if(WIN32)
    target_link_libraries(ct_image_core PRIVATE dwmapi)
endif()
ct_enable_utf8(ct_image_core)

add_library(ct_application_modules STATIC
    src/CtModules.cpp
    src/CtModules.h
    src/ui/components/FileExplorerPanel.cpp
    src/ui/components/FileExplorerPanel.h
    src/ui/components/LogPanel.cpp
    src/ui/components/LogPanel.h
    src/ui/components/StatusPanels.cpp
    src/ui/components/StatusPanels.h
    src/ui/layouts/WorkspaceLayout.cpp
    src/ui/layouts/WorkspaceLayout.h
    src/ui/dialogs/ImageToolDialogs.cpp
    src/ui/dialogs/ImageToolDialogs.h
    src/ui/dialogs/SettingsDialog.cpp
    src/ui/dialogs/SettingsDialog.h
    src/ui/windows/SplashScreen.cpp
    src/ui/windows/SplashScreen.h)
target_include_directories(ct_application_modules PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_application_modules PUBLIC
    ct_image_core ct_acquisition_core WorkbenchWidgets PRIVATE ct_logging
    Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(ct_application_modules)
set_target_properties(ct_application_modules PROPERTIES DEBUG_POSTFIX "")

qt_add_executable(CTStudio WIN32 src/main.cpp)
target_link_libraries(CTStudio PRIVATE
    ct_application_modules ct_logging WorkbenchWidgets
    Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(CTStudio)
target_sources(CTStudio PRIVATE resources/CTStudio.manifest)
set_target_properties(ct_image_core CTStudio PROPERTIES
    DEBUG_POSTFIX "")

# Ship the complete, pinned Fluent SVG catalogue as local files. The stamp
# tracks the pinned package manifest so ordinary relinks do not scan/copy
# 21,847 files again.
set(CT_FLUENT_STAMP "${CMAKE_BINARY_DIR}/fluent-icons.stamp")
add_custom_command(OUTPUT "${CT_FLUENT_STAMP}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/fluent"
            "${CMAKE_BINARY_DIR}/resources/icons/fluent"
    COMMAND ${CMAKE_COMMAND} -E touch "${CT_FLUENT_STAMP}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/fluent/UPSTREAM.json"
    COMMENT "Copying Fluent UI SVG catalogue")
add_custom_target(ct_fluent_icons DEPENDS "${CT_FLUENT_STAMP}")
add_dependencies(CTStudio ct_fluent_icons ct_opencv_dlls)

# Make the build-tree executable runnable from Explorer / a clean shell:
# deploy the Qt runtime next to CTStudio.exe. The ADS shared DLL is already
# placed in the same directory above.
get_target_property(_ct_qmake Qt6::qmake IMPORTED_LOCATION)
if(_ct_qmake)
    get_filename_component(_ct_qt_bin "${_ct_qmake}" DIRECTORY)
    find_program(CT_WINDEPLOYQT windeployqt HINTS "${_ct_qt_bin}")
    if(CT_WINDEPLOYQT)
        add_custom_command(TARGET CTStudio POST_BUILD
            COMMAND "${CT_WINDEPLOYQT}" --no-translations
                    --no-compiler-runtime --no-system-d3d-compiler
                    "$<TARGET_FILE:CTStudio>"
            COMMENT "Deploying Qt runtime next to CTStudio.exe")
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googletest
        URL https://codeload.github.com/google/googletest/zip/6910c9d9165801d8827d628cb72eb7ea9dd538c5
        URL_HASH SHA256=adfdfad18a802c8d00ef32e0587cac3ae8786910688024e0264d619e2c266718
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(googletest)

    add_executable(WorkbenchKitTest tests/WorkbenchKitTest.cpp)
    target_link_libraries(WorkbenchKitTest PRIVATE
        WorkbenchWidgets ${CT_ADS_TARGET} GTest::gtest Qt6::Widgets)
    ct_enable_utf8(WorkbenchKitTest)
    add_test(NAME WorkbenchKit COMMAND WorkbenchKitTest)
    set_tests_properties(WorkbenchKit PROPERTIES TIMEOUT 90)

    add_executable(CtMigrationTest tests/CtMigrationTest.cpp)
    target_link_libraries(CtMigrationTest PRIVATE
        ct_application_modules ct_logging GTest::gtest Qt6::Widgets)
    add_dependencies(CtMigrationTest ct_fluent_icons ct_opencv_dlls)
    ct_enable_utf8(CtMigrationTest)
    set_target_properties(CtMigrationTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtMigration COMMAND CtMigrationTest)
    set_tests_properties(CtMigration PROPERTIES TIMEOUT 120)

    add_executable(CtAcquisitionTest tests/CtAcquisitionTest.cpp)
    target_link_libraries(CtAcquisitionTest PRIVATE
        ct_application_modules ct_acquisition_core ct_logging
        GTest::gtest Qt6::Widgets)
    add_dependencies(CtAcquisitionTest ct_fluent_icons ct_opencv_dlls)
    ct_enable_utf8(CtAcquisitionTest)
    set_target_properties(CtAcquisitionTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtAcquisition COMMAND CtAcquisitionTest)
    set_tests_properties(CtAcquisition PROPERTIES TIMEOUT 180)

    add_executable(CtImageProcessingTest tests/CtImageProcessingTest.cpp)
    target_link_libraries(CtImageProcessingTest PRIVATE
        ct_application_modules ct_image_processing ct_logging
        GTest::gtest Qt6::Widgets)
    add_dependencies(CtImageProcessingTest ct_fluent_icons ct_opencv_dlls)
    ct_enable_utf8(CtImageProcessingTest)
    set_target_properties(CtImageProcessingTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtImageProcessing COMMAND CtImageProcessingTest)
    set_tests_properties(CtImageProcessing PROPERTIES TIMEOUT 240)

    add_executable(CtVisualTest tests/visual/VisualRegressionTest.cpp)
    target_link_libraries(CtVisualTest PRIVATE
        ct_application_modules ct_acquisition_core ct_image_processing ct_logging
        GTest::gtest Qt6::Widgets)
    add_dependencies(CtVisualTest ct_fluent_icons ct_opencv_dlls)
    ct_enable_utf8(CtVisualTest)
    set_target_properties(CtVisualTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtVisual COMMAND CtVisualTest)
    set_tests_properties(CtVisual PROPERTIES TIMEOUT 180)
endif()

# ---------------------------------------------------------------------------
# Install / deployment
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
install(TARGETS WorkbenchCore WorkbenchWidgets EXPORT WorkbenchKitTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Workbench
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Workbench
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Workbench)
install(DIRECTORY include/workbench DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    COMPONENT Workbench)
install(EXPORT WorkbenchKitTargets NAMESPACE WorkbenchKit::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WorkbenchKit COMPONENT Workbench)
configure_package_config_file(
    cmake/WorkbenchKitConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/WorkbenchKitConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WorkbenchKit)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/WorkbenchKitConfigVersion.cmake
    VERSION 1.0.0 COMPATIBILITY SameMajorVersion)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/WorkbenchKitConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/WorkbenchKitConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WorkbenchKit COMPONENT Workbench)
install(DIRECTORY templates/workbench-app/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/WorkbenchKit/template
    COMPONENT Workbench)
if(TARGET qtadvanceddocking-qt6)
    install(FILES $<TARGET_FILE:qtadvanceddocking-qt6>
        DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Workbench)
endif()
install(TARGETS CTStudio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY "$<TARGET_FILE_DIR:opencv_core>/"
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    FILES_MATCHING PATTERN "*.dll")
if(EXISTS "${_ct_zlib_dll_rel}")
    install(FILES "${_ct_zlib_dll_rel}" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(DIRECTORY resources/icons/fluent/
    DESTINATION ${CMAKE_INSTALL_BINDIR}/resources/icons/fluent)
install(FILES README.md DESTINATION .)
if(EXISTS "${qwindowkit_SOURCE_DIR}/LICENSE")
    install(FILES "${qwindowkit_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/QWindowKit)
endif()

qt_generate_deploy_app_script(
    TARGET CTStudio
    OUTPUT_SCRIPT CT_DEPLOY_SCRIPT
    NO_TRANSLATIONS
    NO_UNSUPPORTED_PLATFORM_ERROR)
install(SCRIPT ${CT_DEPLOY_SCRIPT})
