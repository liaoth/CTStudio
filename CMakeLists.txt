cmake_minimum_required(VERSION 3.25)
project(CTStudio VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# QWindowKit uses Qt private headers; this must be set before find_package.
set(QT_FIND_PRIVATE_MODULES ON)
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Svg Sql OpenGL OpenGLWidgets LinguistTools)
qt_standard_project_setup()

# OpenCV 4.12 (core, imgproc, photo, ximgproc, xphoto, features2d, calib3d, video, stitching),
# ITK 5.4 (Apache-2.0), rafat/wavelib, and ZLIB (.nii.gz)
find_package(OpenCV REQUIRED COMPONENTS
    core imgproc photo ximgproc xphoto features2d calib3d video stitching)
find_package(wavelib CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
option(CTSTUDIO_ENABLE_ITK "Enable ITK 5.4 deconvolution and registration backend" ON)
set(CT_HAVE_ITK_BACKEND FALSE)
if(CTSTUDIO_ENABLE_ITK)
    find_package(ITK CONFIG QUIET COMPONENTS
        ITKCommon ITKImageGrid ITKTransform ITKOptimizersv4
        ITKRegistrationMethodsv4 ITKMetricsv4 ITKDeconvolution ITKFFT ITKSmoothing ITKIONIFTI ITKIOMeta ITKIOGDCM ITKIOTIFF)
    if(ITK_FOUND)
        set(CT_HAVE_ITK_BACKEND TRUE)
        message(STATUS "CTStudio: ITK ${ITK_VERSION} enabled for deconvolution & 2D registration")
    else()
        message(STATUS "CTStudio: ITK not found in CMAKE_PREFIX_PATH; ITK backend disabled (Unavailable)")
    endif()
endif()

include(FetchContent)
include(CMakePackageConfigHelpers)

# Exclude fetched third-party dependencies from top-level install rules so their
# private static libraries / CMake exports do not pollute CTStudio's install tree.
set(_ct_fc_exclude "")
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
    set(_ct_fc_exclude EXCLUDE_FROM_ALL)
endif()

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
# Keep export metadata enabled for SARibbon's internal CMake validation while
# EXCLUDE_FROM_ALL suppresses third-party install rules from our install tree.
set(QWINDOWKIT_INSTALL ON CACHE BOOL "" FORCE)
set(QWINDOWKIT_ENABLE_WINDOWS_SYSTEM_BORDERS ON CACHE BOOL "" FORCE)
FetchContent_Declare(qwindowkit
    GIT_REPOSITORY https://github.com/stdware/qwindowkit.git
    GIT_TAG 99f08b16f74b957fd1c66919db48e949475e344f
    GIT_PROGRESS TRUE
    ${_ct_fc_exclude})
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
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    ${_ct_fc_exclude})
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
    GIT_PROGRESS TRUE
    ${_ct_fc_exclude})
FetchContent_MakeAvailable(saribbon)

# ---------------------------------------------------------------------------
# spdlog 1.17.0 (MIT)
# ---------------------------------------------------------------------------
set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
if(WIN32)
    # Set before creating spdlog so its library and consumers agree on filename_t.
    set(SPDLOG_WCHAR_FILENAMES ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(spdlog
    URL https://codeload.github.com/gabime/spdlog/tar.gz/refs/tags/v1.17.0
    URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    ${_ct_fc_exclude})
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
        target_compile_options(${target} PRIVATE
            /utf-8 /W4 /permissive- /external:anglebrackets /external:W0)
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
    workbench/widgets/WorkbenchShellImpl.h
    workbench/widgets/WorkbenchShell.cpp
    workbench/widgets/WorkbenchShellDocuments.cpp
    workbench/widgets/TaskProgressController.cpp
    workbench/widgets/DockKeyboardNavigator.cpp
    workbench/widgets/LayoutPersistenceCoordinator.cpp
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
set_target_properties(WorkbenchWidgets PROPERTIES AUTORCC ON)
qt_add_resources(WorkbenchWidgets "workbench_theme_rcc"
    PREFIX "/workbench/themes"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/workbench/resources"
    FILES
        workbench/resources/default_ribbon.qss
        workbench/resources/default_sysbuttons.qss)
qt_add_lrelease(
    TS_FILES
        translations/workbenchkit_zh_CN.ts
        translations/workbenchkit_en_US.ts
    LRELEASE_TARGET workbench_lrelease
    QM_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/i18n/workbench"
    QM_FILES_OUTPUT_VARIABLE WORKBENCH_QM_FILES)
qt_add_resources(WorkbenchWidgets "workbench_i18n_rcc"
    PREFIX "/workbench/i18n"
    BASE "${CMAKE_CURRENT_BINARY_DIR}/i18n/workbench"
    FILES ${WORKBENCH_QM_FILES})
add_dependencies(WorkbenchWidgets workbench_lrelease)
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
    devices/motion/OpcUaMotionController.cpp
    devices/motion/OpcUaMotionController.h
    devices/motion/MotionAndAuxAdapters.cpp
    devices/motion/AuxiliaryAdapters.cpp
    devices/motion/MotionAndAuxAdapters.h)
target_include_directories(ct_adapter_motion PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/acquisition
    ${CMAKE_CURRENT_SOURCE_DIR}/devices/motion)
find_package(open62541 CONFIG REQUIRED)
target_link_libraries(ct_adapter_motion PUBLIC open62541::open62541 PRIVATE
    $<$<BOOL:${WIN32}>:Advapi32>)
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

add_library(ct_logging INTERFACE)
target_include_directories(ct_logging INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_logging INTERFACE WorkbenchCore)

add_library(ct_acquisition_core STATIC
    src/acquisition/DetectorImage.cpp
    src/acquisition/CaptureOutput.cpp
    src/acquisition/ImageSaveService.cpp
    src/acquisition/AutoExposure.cpp
    src/acquisition/AutoExposure.h
    src/acquisition/AutoExposureSession.cpp
    src/acquisition/AutoExposureSession.h
    src/acquisition/AcquisitionErrors.h
    src/acquisition/DeviceTypes.h
    src/acquisition/MotionTypes.h
    src/acquisition/SampleFrameTypes.h
    src/acquisition/ScanRecipeTypes.h
    src/acquisition/AuditTypes.h
    src/acquisition/DomainTypes.h
    src/acquisition/DeviceInterfaces.h
    src/acquisition/VarexD4343Adapter.cpp
    src/acquisition/VarexD4343Adapter.h
    src/acquisition/DetectorDirectSession.cpp
    src/acquisition/DetectorDirectSession.h
    src/acquisition/AlarmAuditService.cpp
    src/acquisition/AlarmAuditService.h
    src/acquisition/CalibrationCatalog.cpp
    src/acquisition/CalibrationCatalog.h
    src/acquisition/AcquisitionDatabase.cpp
    src/acquisition/StationRecipeStore.cpp
    src/acquisition/ContinuousReplay.cpp
    src/acquisition/ContinuousTrajectory.cpp
    src/acquisition/AreaFrameStream.cpp
    src/acquisition/AreaCapture.cpp
    src/acquisition/ContinuousAcquisition.cpp
    src/acquisition/ScanRecipeJson.cpp
    src/acquisition/AreaTrajectory.cpp
    src/acquisition/StepAcquisition.cpp
    src/acquisition/FramePoseAssociator.h
    src/acquisition/AcquisitionDatabase.h
    src/acquisition/RunStore.cpp
    src/acquisition/RunWriteLease.h
    src/acquisition/RunRecoveryChecks.h
    src/acquisition/RunStore.h
    src/acquisition/DeviceManagerInternal.h
    src/acquisition/DeviceManager.cpp
    src/acquisition/DeviceManagerDevices.cpp
    src/acquisition/DeviceManagerMotion.cpp
    src/acquisition/DeviceManagerSafety.cpp
    src/acquisition/DeviceManager.h
    src/acquisition/AcquisitionServiceInternal.h
    src/acquisition/AcquisitionRecipeCatalog.cpp
    src/acquisition/AcquisitionWorkflows.cpp
    src/acquisition/AcquisitionService.cpp
    src/acquisition/AcquisitionService.h
    src/acquisition/AcquisitionRuntime.cpp
    src/acquisition/AcquisitionRuntime.h
    src/security/OfflineAuthRecovery.h
    src/security/UserAuthService.cpp
    src/security/UserAuthService.h
    src/diagnostics/CrashHandler.cpp
    src/diagnostics/CrashHandler.h
    src/diagnostics/DiagnosticRegistry.cpp
    src/diagnostics/DiagnosticRegistry.h)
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
    ct_adapter_safety
    PRIVATE ct_image_io
    ct_logging
    Qt6::Sql
    ZLIB::ZLIB
    $<$<BOOL:${WIN32}>:DbgHelp>)
ct_enable_utf8(ct_acquisition_core)
set_target_properties(ct_acquisition_core PROPERTIES DEBUG_POSTFIX "")

# ---------------------------------------------------------------------------
# Widget-Free CT Image I/O Layer (Qt6::Gui + ZLIB only; no Qt6::Widgets!)
# ---------------------------------------------------------------------------
add_library(ct_image_io STATIC
    src/io/ImageDataDescriptor.h
    src/io/ImageCodecRegistry.h
    src/io/ImageCodecRegistry.cpp
    src/io/CtImageCodecInternal.h
    src/io/CtImageCodec.h
    src/io/CtImageCodec.cpp
    src/io/DicomCodec.cpp
    src/io/NiftiCodec.cpp
    src/io/MetaImageCodec.cpp
    src/io/TiffCodec.cpp
    src/io/RawBinaryCodec.cpp)
target_include_directories(ct_image_io PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_image_io PUBLIC Qt6::Gui PRIVATE ZLIB::ZLIB ct_logging)
if(CT_HAVE_ITK_BACKEND)
    target_compile_definitions(ct_image_io PRIVATE CT_EXTENDED_IO)
    target_link_libraries(ct_image_io PRIVATE ${ITK_LIBRARIES} ${ITKTIFF_LIBRARIES} ${ITKGDCM_LIBRARIES})
    target_include_directories(ct_image_io SYSTEM PRIVATE ${ITK_INCLUDE_DIRS} ${TIFF_INCLUDE_DIR})
endif()
ct_enable_utf8(ct_image_io)
set_target_properties(ct_image_io PROPERTIES DEBUG_POSTFIX "")

# ---------------------------------------------------------------------------
# OpenCV + ITK + GitHub OSS Image Processing & Industrial Metrology Core
# (Widget-Free: strictly Qt6::Gui only, NO Qt6::Widgets!)
# ---------------------------------------------------------------------------
add_library(ct_image_processing STATIC
    src/processing/BatchExecutionInternal.h
    src/processing/BatchStorageScheduler.cpp
    src/processing/BatchFramePipeline.cpp
    src/processing/BatchCudaBridge.cpp
    src/processing/BatchProcessing.cpp
    src/processing/CvQtBridge.h
    src/processing/FilterAlgorithmHelpers.h
    src/processing/ImageFilterFramework.h
    src/processing/ProcessingPresetStore.h
    src/processing/ProcessingPresetStore.cpp
    src/processing/DenoisingAlgorithms.cpp
    src/processing/EnhancementAlgorithms.cpp
    src/processing/CalibrationAlgorithms.h
    src/processing/CalibrationAlgorithms.cpp
    src/processing/FrequencyAndMultiImage.h
    src/processing/FrequencyAndMultiImage.cpp
    src/processing/ItkAlgorithms.h
    src/processing/ItkAlgorithms.cpp
    src/processing/MetrologyFramework.h
    src/processing/MetrologyFramework.cpp
    third_party/edges_subpix/EdgesSubPix.h
    third_party/edges_subpix/EdgesSubPix.cpp)
target_include_directories(ct_image_processing PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/edges_subpix)
target_include_directories(ct_image_processing SYSTEM PUBLIC
    ${OpenCV_INCLUDE_DIRS})
if(MSVC)
    set_source_files_properties(third_party/edges_subpix/EdgesSubPix.cpp
        PROPERTIES COMPILE_OPTIONS "/W3")
endif()
option(CTSTUDIO_BATCH_CUDA "Build precision-checked CUDA batch conversion" OFF)
set(_ct_cuda_bin_dir "")
if(CTSTUDIO_BATCH_CUDA)
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    set(CTSTUDIO_CUDA_ARCHITECTURES "75;86;89-real;89-virtual"
        CACHE STRING "CUDA architectures for ct_batch_cuda (semicolon-separated)")
    add_library(ct_batch_cuda STATIC src/processing/BatchCuda.cu src/processing/BatchCuda.h)
    target_include_directories(ct_batch_cuda PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    set_target_properties(ct_batch_cuda PROPERTIES
        CUDA_STANDARD 17
        CUDA_ARCHITECTURES "${CTSTUDIO_CUDA_ARCHITECTURES}"
        AUTOMOC OFF)
    target_compile_options(ct_batch_cuda PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>)
    target_link_libraries(ct_batch_cuda PUBLIC CUDA::cudart CUDA::cufft)
    target_link_libraries(ct_image_processing PRIVATE ct_batch_cuda)
    target_compile_definitions(ct_image_processing PRIVATE CT_CUDA_BATCH=1)
    set(_ct_cuda_bin_dir "${CUDAToolkit_BIN_DIR}")
endif()
target_compile_definitions(ct_image_processing PRIVATE CT_HAVE_OPENCV_STITCHING=1)
target_link_libraries(ct_image_processing
    PUBLIC Qt6::Gui ct_image_io
           opencv_core opencv_imgproc opencv_photo opencv_ximgproc opencv_xphoto
           opencv_features2d opencv_calib3d opencv_video opencv_stitching
    PRIVATE wavelib::wavelib ct_logging)
if(CT_HAVE_ITK_BACKEND)
    target_compile_definitions(ct_image_processing PRIVATE CT_HAVE_ITK=1)
    target_link_libraries(ct_image_processing PRIVATE ${ITK_LIBRARIES})
    target_include_directories(ct_image_processing SYSTEM PRIVATE ${ITK_INCLUDE_DIRS})
    if(MSVC)
        set_source_files_properties(src/processing/ItkAlgorithms.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
    endif()
endif()
ct_enable_utf8(ct_image_processing)
set_target_properties(ct_image_processing PROPERTIES DEBUG_POSTFIX "")

option(CTSTUDIO_ENABLE_HELICAL_CUDA "Enable native CUDA acceleration for helical Katsevich reconstruction" ON)
set(_ct_helical_cuda_enabled FALSE)
if(CTSTUDIO_ENABLE_HELICAL_CUDA)
    include(CheckLanguage)
    check_language(CUDA)
    if(CMAKE_CUDA_COMPILER)
        enable_language(CUDA)
        find_package(CUDAToolkit QUIET)
        if(CUDAToolkit_FOUND)
            set(_ct_helical_cuda_enabled TRUE)
            set(_ct_cuda_bin_dir "${CUDAToolkit_BIN_DIR}")
            message(STATUS "CTStudio: Native CUDA helical Katsevich engine enabled (${CUDAToolkit_VERSION})")
        endif()
    endif()
endif()

add_library(ct_helical_recon STATIC
    src/processing/helical/HelicalTypes.h
    src/processing/helical/HelicalCudaBridge.h
    src/processing/helical/HelicalScheduler.h
    src/processing/helical/HelicalScheduler.cpp
    src/processing/helical/HelicalDatasetIO.h
    src/processing/helical/HelicalDatasetIO.cpp
    src/processing/helical/HelicalRawIO.h
    src/processing/helical/HelicalRawIO.cpp
    src/processing/helical/HelicalScoutAndExport.cpp
    src/processing/helical/HelicalProjectionCache.h
    src/processing/helical/HelicalProjectionCache.cpp
    src/processing/helical/HelicalKatsevichCpu.h
    src/processing/helical/HelicalKatsevichCpu.cpp
    src/processing/helical/HelicalCorCalibrator.cpp
    src/processing/helical/HelicalEngine.h
    src/processing/helical/HelicalEngine.cpp)
target_include_directories(ct_helical_recon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_helical_recon
    PUBLIC Qt6::Core Qt6::Gui ct_image_io ct_acquisition_core
    PRIVATE opencv_core ct_logging)
if(_ct_helical_cuda_enabled)
    set(CTSTUDIO_CUDA_ARCHITECTURES "75;86;89-real;89-virtual"
        CACHE STRING "CUDA architectures for CTStudio CUDA libraries (semicolon-separated)")
    add_library(ct_helical_cuda STATIC
        src/processing/helical/HelicalCuda.h
        src/processing/helical/HelicalCuda.cu)
    target_include_directories(ct_helical_cuda PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    set_target_properties(ct_helical_cuda PROPERTIES
        CUDA_STANDARD 17
        CUDA_ARCHITECTURES "${CTSTUDIO_CUDA_ARCHITECTURES}"
        AUTOMOC OFF
        DEBUG_POSTFIX "")
    target_compile_options(ct_helical_cuda PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>)
    target_link_libraries(ct_helical_cuda PUBLIC CUDA::cudart CUDA::cufft)
    target_link_libraries(ct_helical_recon PRIVATE ct_helical_cuda)
    target_compile_definitions(ct_helical_recon PUBLIC CT_HELICAL_CUDA=1)
endif()
ct_enable_utf8(ct_helical_recon)
set_target_properties(ct_helical_recon PROPERTIES DEBUG_POSTFIX "")

# LLNL/LEAP (MIT) pure C++/CUDA core + unified CT reconstruction layer (ct_recon)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/LeapIntegration.cmake)

add_library(ct_recon STATIC
    src/processing/recon/ReconTypes.h
    src/processing/recon/ReconSessionTypes.h
    src/processing/recon/ReconSessionHelpers.cpp
    src/processing/recon/ReconSessionCheckpoint.h
    src/processing/recon/ReconSessionCheckpoint.cpp
    src/processing/recon/ReconIncrementalPause.cpp
    src/processing/recon/ReconProjectionSource.h
    src/processing/recon/ReconProjectionSource.cpp
    src/processing/recon/ReconOfflineProjectionSource.cpp
    src/processing/recon/ReconArtifactStages.h
    src/processing/recon/ReconArtifactStages.cpp
    src/processing/recon/ReconScheduler.h
    src/processing/recon/ReconScheduler.cpp
    src/processing/recon/ReconComputeLease.h
    src/processing/recon/ReconComputeLease.cpp
    src/processing/recon/ReconDatasetIO.h
    src/processing/recon/ReconDatasetIO.cpp
    src/processing/recon/ReconPhase2Helpers.h
    src/processing/recon/ReconPhase2Helpers.cpp
    src/processing/recon/ReconResumeIO.cpp
    src/processing/recon/LeapReconBackend.h
    src/processing/recon/LeapReconInternal.h
    src/processing/recon/LeapCpuConeBeam.h
    src/processing/recon/LeapCpuConeBeam.cpp
    src/processing/recon/LeapLaminographySolver.h
    src/processing/recon/LeapLaminographySolver.cpp
    src/processing/recon/LeapReconBackend.cpp
    src/processing/recon/LeapPhase2Solvers.h
    src/processing/recon/LeapPhase2Solvers.cpp
    src/processing/recon/LeapIncrementalSession.h
    src/processing/recon/LeapIncrementalSession.cpp
    src/processing/recon/LeapIncrementalBatchKernel.cpp
    src/processing/recon/LeapIncrementalStage2.cpp
    src/processing/recon/HelicalIncrementalSession.h
    src/processing/recon/HelicalIncrementalSession.cpp
    src/processing/recon/HelicalIncrementalStage2.cpp
    src/processing/recon/LeapReconBatch.cpp
    src/processing/recon/LeapCorCalibrator.cpp
    src/processing/recon/ReconBatchQueue.h
    src/processing/recon/ReconBatchQueue.cpp
    src/processing/recon/ReconBatchQueueDiscovery.cpp
    src/processing/recon/ReconRouter.h
    src/processing/recon/ReconRouter.cpp)
target_include_directories(ct_recon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_recon
    PUBLIC Qt6::Core Qt6::Gui ct_image_io ct_helical_recon
    PRIVATE ct_leap_core ct_logging)
if(_ct_leap_use_cuda)
    target_compile_definitions(ct_recon PUBLIC CT_LEAP_CUDA=1)
endif()
target_compile_definitions(ct_recon PUBLIC CT_LEAP_AVAILABLE=1)
ct_enable_utf8(ct_recon)
set_target_properties(ct_recon PROPERTIES DEBUG_POSTFIX "")

# ---------------------------------------------------------------------------
# Widget-Free CPU Image Processing Pipeline (ct_image_pipeline)
# Strictly Qt6::Core / Qt6::Gui / OpenCV / ct_image_io / ct_image_processing only!
# NO Qt6::Widgets, NO ADS, NO hardware SDK dependencies!
# ---------------------------------------------------------------------------
add_library(ct_image_pipeline STATIC
    src/imaging/ImageHistoryStack.h
    src/imaging/ImageBuffer.h
    src/imaging/ImageBuffer.cpp
    src/imaging/ImageDocument.h
    src/imaging/ImageDocument.cpp
    src/imaging/ImageProcessingRuntime.h
    src/imaging/ImageProcessingRuntime.cpp
    src/imaging/DisplayPreparationService.h
    src/imaging/DisplayPreparationService.cpp
    src/imaging/LivePreviewPipeline.h
    src/imaging/LivePreviewPipeline.cpp)
target_include_directories(ct_image_pipeline PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_image_pipeline
    PUBLIC Qt6::Core Qt6::Gui ct_image_io ct_image_processing
    PRIVATE ct_logging)
ct_enable_utf8(ct_image_pipeline)
set_target_properties(ct_image_pipeline PROPERTIES DEBUG_POSTFIX "")

# Copy ONLY *.dll runtime binaries for OpenCV, config-matched ZLIB, ITK, and
# (when testing) Qt6::Test next to build-tree executables (no PDBs or junk).
set(CT_RUNTIME_DLL_STAMP "${CMAKE_BINARY_DIR}/runtime-dlls.stamp")
set(_ct_is_debug FALSE)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_ct_is_debug TRUE)
endif()

set(_ct_zlib_lib_dir "")
if(_ct_is_debug AND ZLIB_LIBRARY_DEBUG AND EXISTS "${ZLIB_LIBRARY_DEBUG}")
    get_filename_component(_ct_zlib_lib_dir "${ZLIB_LIBRARY_DEBUG}" DIRECTORY)
elseif(ZLIB_LIBRARY_RELEASE AND EXISTS "${ZLIB_LIBRARY_RELEASE}")
    get_filename_component(_ct_zlib_lib_dir "${ZLIB_LIBRARY_RELEASE}" DIRECTORY)
elseif(ZLIB_LIBRARIES)
    list(GET ZLIB_LIBRARIES 0 _ct_zlib_first)
    get_filename_component(_ct_zlib_lib_dir "${_ct_zlib_first}" DIRECTORY)
endif()

set(_ct_vcpkg_root "")
if(_ct_zlib_lib_dir)
    get_filename_component(_ct_parent1 "${_ct_zlib_lib_dir}" DIRECTORY)
    get_filename_component(_ct_parent1_name "${_ct_parent1}" NAME)
    if(_ct_parent1_name STREQUAL "debug")
        get_filename_component(_ct_vcpkg_root "${_ct_parent1}" DIRECTORY)
    else()
        set(_ct_vcpkg_root "${_ct_parent1}")
    endif()
endif()

set(_ct_zlib_dll_rel "")
foreach(_cand IN ITEMS "zlib1.dll" "z.dll")
    if(_ct_vcpkg_root AND EXISTS "${_ct_vcpkg_root}/bin/${_cand}")
        set(_ct_zlib_dll_rel "${_ct_vcpkg_root}/bin/${_cand}")
        break()
    endif()
endforeach()

set(_ct_zlib_dll_dbg "")
foreach(_cand IN ITEMS "zlibd1.dll" "zd.dll" "zlib1.dll" "z.dll")
    if(_ct_vcpkg_root AND EXISTS "${_ct_vcpkg_root}/debug/bin/${_cand}")
        set(_ct_zlib_dll_dbg "${_ct_vcpkg_root}/debug/bin/${_cand}")
        break()
    endif()
endforeach()

if(_ct_is_debug AND _ct_zlib_dll_dbg)
    set(_ct_zlib_dll_active "${_ct_zlib_dll_dbg}")
else()
    set(_ct_zlib_dll_active "${_ct_zlib_dll_rel}")
endif()

set(_ct_itk_prefix "")
set(_ct_itk_bin_active "")
if(CT_HAVE_ITK_BACKEND AND ITK_DIR)
    get_filename_component(_ct_itk_share "${ITK_DIR}" DIRECTORY)
    get_filename_component(_ct_itk_prefix "${_ct_itk_share}" DIRECTORY)
    if(_ct_is_debug AND EXISTS "${_ct_itk_prefix}/debug/bin")
        set(_ct_itk_bin_active "${_ct_itk_prefix}/debug/bin")
    elseif(EXISTS "${_ct_itk_prefix}/bin")
        set(_ct_itk_bin_active "${_ct_itk_prefix}/bin")
    endif()
endif()

set(_ct_qt_test_dll_arg "")
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    set(_ct_qt_test_dll_arg "-DCT_QT_TEST_DLL=$<TARGET_FILE:Qt6::Test>")
endif()

set(_ct_tls_bin "")
if(WIN32)
    find_package(OpenSSL REQUIRED)
    if(OPENSSL_ROOT_DIR AND EXISTS "${OPENSSL_ROOT_DIR}/bin" AND NOT "${OPENSSL_ROOT_DIR}" STREQUAL "${_ct_vcpkg_root}")
        set(_ct_tls_bin "${OPENSSL_ROOT_DIR}/bin")
    elseif(_ct_vcpkg_root)
        set(_ct_tls_bin "${_ct_vcpkg_root}/$<IF:$<CONFIG:Debug>,debug/bin,bin>")
    endif()
endif()

set(_ct_open62541_dll_arg "")
if(WIN32 AND TARGET open62541::open62541)
    get_target_property(_ct_open62541_type open62541::open62541 TYPE)
    if(_ct_open62541_type STREQUAL "SHARED_LIBRARY" OR _ct_open62541_type STREQUAL "UNKNOWN_LIBRARY")
        set(_ct_open62541_dll_arg "-DCT_OPEN62541_DLL=$<TARGET_FILE:open62541::open62541>")
    endif()
endif()

set(_ct_qt_sql_dll_arg "-DCT_QT_SQL_DLL=$<TARGET_FILE:Qt6::Sql>")
set(_ct_qt_sqldrivers_arg "")
if(TARGET Qt6::QSQLiteDriverPlugin)
    set(_ct_qt_sqldrivers_arg "-DCT_QT_SQLITE_PLUGIN=$<TARGET_FILE:Qt6::QSQLiteDriverPlugin>")
endif()

set(_ct_dll_manifest "${CMAKE_BINARY_DIR}/runtime-dlls.manifest")
file(WRITE "${_ct_dll_manifest}"
    "OPENCV=${OpenCV_DIR}\nZLIB=${_ct_zlib_dll_active}\nITK=${CT_HAVE_ITK_BACKEND}:${_ct_itk_bin_active}\nCUDA=${CTSTUDIO_BATCH_CUDA}:${_ct_helical_cuda_enabled}:${_ct_leap_use_cuda}:${_ct_cuda_bin_dir}\nOPEN62541=${open62541_DIR}\nVCPKG_ROOT=${_ct_vcpkg_root}\nOPENSSL_ROOT=${OPENSSL_ROOT_DIR}\nQT_SQL=${Qt6Sql_DIR}\nBUILD_TYPE=${CMAKE_BUILD_TYPE}\nTESTING=${BUILD_TESTING}\n")
add_custom_command(OUTPUT "${CT_RUNTIME_DLL_STAMP}"
    COMMAND "${CMAKE_COMMAND}"
            "-DCT_OUT_DIR=${CMAKE_BINARY_DIR}"
            "-DCT_OPENCV_BIN_DIR=$<TARGET_FILE_DIR:opencv_core>"
            "-DCT_ITK_BIN_DIR=${_ct_itk_bin_active}"
            "-DCT_CUDA_BIN_DIR=${_ct_cuda_bin_dir}"
            "-DCT_ZLIB_DLL=${_ct_zlib_dll_active}"
            "-DCT_TLS_BIN_DIR=${_ct_tls_bin}"
            ${_ct_open62541_dll_arg}
            ${_ct_qt_sql_dll_arg}
            ${_ct_qt_sqldrivers_arg}
            ${_ct_qt_test_dll_arg}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyRuntimeDlls.cmake"
    COMMAND ${CMAKE_COMMAND} -E touch "${CT_RUNTIME_DLL_STAMP}"
    DEPENDS "${CMAKE_CURRENT_LIST_FILE}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyRuntimeDlls.cmake" "${_ct_dll_manifest}"
    COMMENT "Copying config-matched OpenCV, ZLIB, ITK, open62541, OpenSSL, and Qt6::Test runtime DLLs")
add_custom_target(ct_opencv_dlls DEPENDS "${CT_RUNTIME_DLL_STAMP}")

# Lightweight application UI foundation (settings, i18n, notifications, theme, icons, primitives)
add_library(ct_app_foundation STATIC
    src/AppSettings.cpp
    src/AppSettings.h
    src/AppSettingsTypes.h
    src/i18n/TranslatorLoader.cpp
    src/i18n/TranslatorLoader.h
    src/NotificationManager.cpp
    src/NotificationManager.h
    src/ui/theme/ThemeManager.cpp
    src/ui/theme/ThemeManager.h
    src/ui/theme/IconManager.cpp
    src/ui/theme/IconManager.h
    src/ui/components/UiPrimitives.cpp
    src/ui/components/UiPrimitives.h
    resources/resources.qrc)
set_target_properties(ct_app_foundation PROPERTIES AUTORCC ON DEBUG_POSTFIX "")
qt_add_resources(ct_app_foundation "ct_design_tokens"
    PREFIX "/ct/design"
    BASE design
    FILES design/design-tokens.json)
file(GLOB CT_CURATED_FLUENT_SVGS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/curated/*.svg")
qt_add_resources(ct_app_foundation "ct_fluent_icons_rcc"
    PREFIX "/icons/fluent"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/curated"
    FILES ${CT_CURATED_FLUENT_SVGS})
qt_add_lrelease(
    TS_FILES
        translations/ctstudio_zh_CN.ts
        translations/ctstudio_en_US.ts
    LRELEASE_TARGET ctstudio_lrelease
    QM_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/i18n/ct"
    QM_FILES_OUTPUT_VARIABLE CTSTUDIO_QM_FILES)
qt_add_resources(ct_app_foundation "ct_i18n_rcc"
    PREFIX "/ct/i18n"
    BASE "${CMAKE_CURRENT_BINARY_DIR}/i18n/ct"
    FILES ${CTSTUDIO_QM_FILES})
add_dependencies(ct_app_foundation ctstudio_lrelease)
target_include_directories(ct_app_foundation PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_app_foundation
    PUBLIC Qt6::Widgets ${CT_ADS_TARGET} WorkbenchWidgets
    PRIVATE ct_logging Qt6::Gui Qt6::Svg)
if(WIN32)
    target_link_libraries(ct_app_foundation PRIVATE dwmapi)
endif()
ct_enable_utf8(ct_app_foundation)

add_library(ct_image_core STATIC
    src/TestImages.cpp
    src/TestImages.h
    # Image Canvas, Viewports, Save/Raw Dialogs & ImageWindow
    src/ui/components/ImageCanvasInternal.h
    src/ui/components/ImageCanvas.cpp
    src/ui/components/ImageCanvasOverlayPainter.cpp
    src/ui/components/ImageViewportController.cpp
    src/ui/components/ImageCanvas.h
    src/ui/viewport/IImageViewportRenderer.h
    src/ui/viewport/ViewportRenderSettings.cpp
    src/ui/viewport/SoftwareImageViewport.h
    src/ui/viewport/SoftwareImageViewport.cpp
    src/ui/viewport/OpenGLImageViewport.h
    src/ui/viewport/OpenGLImageViewport.cpp
    src/ui/dialogs/ImageSaveDialog.cpp
    src/ui/dialogs/ImageSaveDialog.h
    src/ui/dialogs/RawImportDialog.cpp
    src/ui/dialogs/RawImportDialog.h
    src/ui/dialogs/UnsavedDocumentsDialog.cpp
    src/ui/dialogs/UnsavedDocumentsDialog.h
    src/ui/windows/ImageWindow.cpp
    src/ui/windows/ImageWindowToolbarController.cpp
    src/ui/windows/ImageWindowProcessingCoordinator.cpp
    src/ui/windows/ImageWindow.h)
target_include_directories(ct_image_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_image_core
    PUBLIC ct_app_foundation Qt6::Widgets Qt6::OpenGLWidgets ${CT_ADS_TARGET} WorkbenchWidgets
           ct_image_pipeline ct_image_processing ct_image_io
    PRIVATE ct_logging Qt6::Gui Qt6::Svg Qt6::OpenGL)
ct_enable_utf8(ct_image_core)

# Widget-free pure-C-ABI dynamic plugin host (CTStudio application layer only)
option(CTSTUDIO_BUILD_EXAMPLE_PLUGINS "Build example pure C ABI plugin DLLs" ON)

add_library(ct_plugin_host STATIC
    include/ctstudio_plugin_abi/ct_plugin_common.h
    include/ctstudio_plugin_abi/ct_algorithm_plugin.h
    include/ctstudio_plugin_abi/ct_device_plugin.h
    include/ctstudio_plugin_sdk/PluginSdk.hpp
    src/plugins/PluginManager.cpp
    src/plugins/PluginManager.h)
target_include_directories(ct_plugin_host PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ct_plugin_host
    PUBLIC Qt6::Core ct_image_processing ct_acquisition_core
    PRIVATE ct_logging Qt6::Gui)
ct_enable_utf8(ct_plugin_host)
set_target_properties(ct_plugin_host PROPERTIES DEBUG_POSTFIX "")

if(CTSTUDIO_BUILD_EXAMPLE_PLUGINS)
    set(CTSTUDIO_SDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include" CACHE PATH "" FORCE)
    add_subdirectory(examples/plugins)
endif()

# Device & Acquisition UI layer (panels, safety banner, device centers, AEOS, detector image)
add_library(ct_device_ui STATIC
    src/ui/components/AsyncPanelCommand.h
    src/ui/components/PlcStatusStrip.cpp
    src/ui/components/PlcStatusStrip.h
    src/ui/components/SafetyStatusBanner.cpp
    src/ui/components/SafetyStatusBanner.h
    src/ui/components/StatusPanels.h
    src/ui/components/StatusPanelsInternal.h
    src/ui/components/SourceControlPanel.cpp
    src/ui/components/DetectorAuxPanel.cpp
    src/ui/components/MotionControlPanel.cpp
    src/ui/components/AcquisitionControlPanel.cpp
    src/ui/components/AlarmAndHistoryPanels.cpp
    src/ui/components/AreaCtFields.cpp
    src/ui/components/SaveQueuePanel.cpp
    src/ui/dialogs/DeviceCenterHelpers.h
    src/ui/dialogs/AutoExposureDialog.cpp
    src/ui/dialogs/AutoExposureDialog.h
    src/ui/dialogs/Varex4343Dialog.cpp
    src/ui/dialogs/Varex4343Dialog.h
    src/ui/dialogs/XRayWorXDialog.cpp
    src/ui/dialogs/XRayWorXDialog.h
    src/ui/dialogs/DetectorImagePage.cpp
    src/ui/windows/DeviceManagementPage.cpp
    src/ui/windows/DeviceManagementPage.h)
target_include_directories(ct_device_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_device_ui PUBLIC
    ct_app_foundation ct_image_core ct_acquisition_core WorkbenchWidgets
    PRIVATE ct_logging Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(ct_device_ui)
set_target_properties(ct_device_ui PROPERTIES DEBUG_POSTFIX "")

# Pure Image Processing, Metrology, File Explorer & Batch Studio UI dialogs (zero acquisition dependency)
add_library(ct_image_dialogs STATIC
    src/ui/dialogs/BatchPreviewWidgets.h
    src/ui/dialogs/BatchStudioInternal.h
    src/ui/dialogs/BatchStudio.h
    src/ui/dialogs/BatchStudio.cpp
    src/ui/dialogs/BatchStudioTabs.cpp
    src/ui/dialogs/HelicalReconPreviewWidgets.h
    src/ui/dialogs/HelicalReconPreviewWidgets.cpp
    src/ui/dialogs/HelicalReconStudioInternal.h
    src/ui/dialogs/HelicalReconStudio.h
    src/ui/dialogs/HelicalReconStudioParams.cpp
    src/ui/dialogs/ReconStudioCbctParams.cpp
    src/ui/dialogs/ReconStudioArtifactsTab.cpp
    src/ui/dialogs/ReconStudioBatchQueue.cpp
    src/ui/dialogs/ReconStudioBatchQueueExec.cpp
    src/ui/components/ProjectionDiagram.cpp
    src/ui/dialogs/HelicalReconStudio.cpp
    src/ui/dialogs/HelicalReconStudioActions.cpp
    src/ui/components/FileExplorerPanel.cpp
    src/ui/components/FileExplorerPanel.h
    src/ui/dialogs/ImageToolDialogs.cpp
    src/ui/dialogs/ImageToolDialogs.h
    src/ui/dialogs/DisplayAnalysisDialogs.cpp
    src/ui/dialogs/DisplayAnalysisDialogs.h
    src/ui/dialogs/AdvancedImageDialogs.h
    src/ui/dialogs/CalibrationAndFftDialogs.cpp
    src/ui/dialogs/RecipeAndMultiImageDialogs.cpp)
target_include_directories(ct_image_dialogs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_image_dialogs PUBLIC
    ct_app_foundation ct_image_core ct_helical_recon ct_recon WorkbenchWidgets
    PRIVATE ct_logging Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(ct_image_dialogs)
set_target_properties(ct_image_dialogs PROPERTIES DEBUG_POSTFIX "")

# Top-level application modules, workspace shell assembly, settings & auth dialogs
add_library(ct_application_modules STATIC
    src/modules/StationReceiver.cpp
    src/modules/StationRecipeSync.cpp
    src/ui/dialogs/StationRecipeDialog.cpp
    src/modules/WorkstationSettings.cpp
    src/modules/WorkstationModule.cpp
    src/modules/WorkstationDesktop.cpp
    src/modules/WorkstationSnapshot.cpp
    src/ui/dialogs/WorkstationSettingsPage.cpp
    src/modules/ProjectionArchive.cpp
    src/modules/StationReconstruction.cpp
    src/CtModules.h
    src/diagnostics/StandardDiagnosticProviders.cpp
    src/diagnostics/StandardDiagnosticProviders.h
    src/modules/ModuleHelpers.h
    src/modules/RibbonBuilder.cpp
    src/modules/ImageModule.cpp
    src/modules/ImageModuleCloseGuard.cpp
    src/modules/DeviceModule.cpp
    src/modules/LogAndSettingsModules.cpp
    src/modules/AppShutdownCoordinator.h
    src/modules/AppShutdownCoordinator.cpp
    src/ui/components/EmptyWorkspaceGuideWidget.h
    src/ui/components/EmptyWorkspaceGuideWidget.cpp
    src/ui/components/LogPanel.cpp
    src/ui/components/LogPanel.h
    src/ui/layouts/WorkspaceLayout.cpp
    src/ui/layouts/WorkspaceLayout.h
    src/ui/dialogs/LoginDialog.cpp
    src/ui/dialogs/LoginDialog.h
    src/ui/dialogs/SettingsDialog.cpp
    src/ui/dialogs/SettingsDirectories.cpp
    src/ui/dialogs/SettingsDialog.h
    src/ui/dialogs/SettingsDialogInternal.h
    src/ui/dialogs/SettingsGeneralPages.cpp
    src/ui/dialogs/SettingsImagingPages.cpp
    src/ui/dialogs/SettingsSystemPages.cpp
    src/ui/dialogs/UserManualDialog.cpp
    src/ui/dialogs/UserManualDialog.h
    src/ui/windows/SplashScreen.cpp
    src/ui/windows/SplashScreen.h)
target_include_directories(ct_application_modules PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ct_application_modules PUBLIC
    ct_device_ui ct_image_dialogs ct_image_core ct_acquisition_core ct_plugin_host WorkbenchWidgets
    PRIVATE ct_logging Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(ct_application_modules)
set_target_properties(ct_application_modules PROPERTIES DEBUG_POSTFIX "")

qt_add_executable(CTStudio WIN32 src/main.cpp src/WorkspaceSnapshot.cpp)
if(WIN32)
    target_sources(CTStudio PRIVATE resources/brand/ctstudio.rc)
endif()
qt_add_resources(ct_app_foundation "ct_brand" PREFIX "/ct" BASE resources/brand
    FILES resources/brand/ctstudio.ico resources/brand/options.svg
        resources/brand/crop_color.svg resources/brand/list_color.svg
        resources/brand/resize_image_color.svg
        resources/brand/full_screen_maximize_color.svg
        resources/brand/scan_dash_color.svg
        resources/brand/split_horizontal_color.svg
        resources/brand/split_vertical_color.svg
        resources/brand/ruler_color.svg
        resources/brand/triangle_color.svg
        resources/brand/circle_line_color.svg
        resources/brand/data_line_color.svg
        resources/brand/draw_shape_color.svg
        resources/brand/pentagon_color.svg)
add_executable(AeosProfileTool tools/AeosProfileTool.cpp)
target_link_libraries(AeosProfileTool PRIVATE ct_acquisition_core Qt6::Core)
add_dependencies(AeosProfileTool ct_opencv_dlls)
ct_enable_utf8(AeosProfileTool)
add_executable(MotionCommissioningTool tools/MotionCommissioningTool.cpp)
target_link_libraries(MotionCommissioningTool PRIVATE ct_acquisition_core)
add_dependencies(MotionCommissioningTool ct_opencv_dlls)
ct_enable_utf8(MotionCommissioningTool)
target_link_libraries(CTStudio PRIVATE
    ct_application_modules ct_plugin_host ct_logging WorkbenchWidgets
    Qt6::Widgets Qt6::Gui Qt6::Svg)
ct_enable_utf8(CTStudio)
target_sources(CTStudio PRIVATE resources/CTStudio.manifest)
set_target_properties(ct_image_core CTStudio PROPERTIES
    DEBUG_POSTFIX "")

# Curated Fluent SVGs are embedded directly into ct_app_foundation via Qt .rcc
# (:/icons/fluent) so neither build trees nor installers carry 21k loose files.
add_dependencies(CTStudio ct_opencv_dlls)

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
    find_package(Qt6 REQUIRED COMPONENTS Test)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googletest
        URL https://codeload.github.com/google/googletest/zip/6910c9d9165801d8827d628cb72eb7ea9dd538c5
        URL_HASH SHA256=adfdfad18a802c8d00ef32e0587cac3ae8786910688024e0264d619e2c266718
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(googletest)
    add_executable(CtAutoExposureTest tests/CtAutoExposureTest.cpp)
    target_link_libraries(CtAutoExposureTest PRIVATE ct_device_ui GTest::gtest Qt6::Test Qt6::Widgets)
    add_dependencies(CtAutoExposureTest ct_opencv_dlls AeosProfileTool)
    ct_enable_utf8(CtAutoExposureTest)
    add_test(NAME CtAutoExposure COMMAND CtAutoExposureTest)
    set_tests_properties(CtAutoExposure PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

    add_executable(WorkbenchKitTest tests/WorkbenchKitTest.cpp)
    target_link_libraries(WorkbenchKitTest PRIVATE
        WorkbenchWidgets ${CT_ADS_TARGET} GTest::gtest Qt6::Widgets)
    ct_enable_utf8(WorkbenchKitTest)
    set_target_properties(WorkbenchKitTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME WorkbenchKit COMMAND WorkbenchKitTest)
    set_tests_properties(WorkbenchKit PROPERTIES TIMEOUT 90)

    add_executable(CtMigrationTest tests/CtMigrationTest.cpp)
    target_link_libraries(CtMigrationTest PRIVATE
        ct_application_modules ct_logging GTest::gtest Qt6::Widgets Qt6::Test)
    add_dependencies(CtMigrationTest ct_opencv_dlls)
    ct_enable_utf8(CtMigrationTest)
    set_target_properties(CtMigrationTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtMigration COMMAND CtMigrationTest)
    set_tests_properties(CtMigration PROPERTIES TIMEOUT 120)

    add_executable(CtAcquisitionTest
        tests/CtAcquisitionTestHarness.h
        tests/CtAcquisitionTest.cpp
        tests/CtAcquisitionDeviceAndRbacTest.cpp
        tests/CtAcquisitionSafetyAuditTest.cpp
        tests/CtRecipeRepositoryTest.cpp
        tests/CtTrajectoryTest.cpp
        tests/CtStepStreamTest.cpp
        tests/CtStationTest.cpp)
    add_executable(CtOpcMotionTest tests/CtOpcMotionTest.cpp tests/CtOpcMotionTlsTest.cpp)
    target_link_libraries(CtOpcMotionTest PRIVATE ct_application_modules GTest::gtest Qt6::Widgets Qt6::Test)
    add_dependencies(CtOpcMotionTest ct_opencv_dlls)
    ct_enable_utf8(CtOpcMotionTest)
    add_test(NAME CtOpcMotion COMMAND CtOpcMotionTest)
    set_tests_properties(CtOpcMotion PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
    target_link_libraries(CtAcquisitionTest PRIVATE
        ct_application_modules ct_acquisition_core ct_logging
        GTest::gtest Qt6::Widgets Qt6::Sql)
    target_compile_definitions(CtAcquisitionTest PRIVATE
        CT_STUDIO_EXECUTABLE="$<TARGET_FILE:CTStudio>")
    if(CT_HAVE_ITK_BACKEND)
        target_compile_definitions(CtAcquisitionTest PRIVATE CT_EXTENDED_IO)
    endif()
    add_dependencies(CtAcquisitionTest ct_opencv_dlls CTStudio)
    ct_enable_utf8(CtAcquisitionTest)
    set_target_properties(CtAcquisitionTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtAcquisition COMMAND CtAcquisitionTest --gtest_filter=-CtStation.*)
    set_tests_properties(CtAcquisition PROPERTIES TIMEOUT 180)

    add_executable(CtImageProcessingTest
        tests/CtImageProcessingTest.cpp
        tests/CtBatchAndCodecTest.cpp)
    if(WIN32)
        target_sources(CtImageProcessingTest PRIVATE resources/CTStudio.manifest)
    endif()
    target_link_libraries(CtImageProcessingTest PRIVATE
        ct_application_modules ct_image_processing ct_logging
        GTest::gtest Qt6::Widgets)
    add_dependencies(CtImageProcessingTest ct_opencv_dlls)
    ct_enable_utf8(CtImageProcessingTest)
    set_target_properties(CtImageProcessingTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtImageProcessing COMMAND CtImageProcessingTest)
    set_tests_properties(CtImageProcessing PROPERTIES TIMEOUT 240)

    add_executable(CtImagePipelineTest tests/CtImagePipelineTest.cpp)
    target_link_libraries(CtImagePipelineTest PRIVATE
        ct_application_modules ct_image_processing ct_logging
        GTest::gtest Qt6::Widgets)
    add_dependencies(CtImagePipelineTest ct_opencv_dlls)
    ct_enable_utf8(CtImagePipelineTest)
    set_target_properties(CtImagePipelineTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtImagePipeline COMMAND CtImagePipelineTest)
    set_tests_properties(CtImagePipeline PROPERTIES TIMEOUT 180)

    add_executable(CtVisualTest tests/visual/VisualRegressionTest.cpp)
    target_link_libraries(CtVisualTest PRIVATE
        ct_application_modules ct_acquisition_core ct_image_processing ct_plugin_host ct_logging
        GTest::gtest Qt6::Widgets)
    if(CTSTUDIO_BUILD_EXAMPLE_PLUGINS)
        add_dependencies(CtVisualTest ct_plugin_algo_gain_offset ct_plugin_sim_detector)
        target_compile_definitions(CtVisualTest PRIVATE
            CT_EXAMPLE_PLUGINS_DIR="${CMAKE_BINARY_DIR}/examples/plugins")
    endif()
    add_dependencies(CtVisualTest ct_opencv_dlls)
    ct_enable_utf8(CtVisualTest)
    set_target_properties(CtVisualTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtVisual COMMAND CtVisualTest)
    # The full Debug theme/window matrix can exceed 180s (including image tools
    # and docking transitions). Keep a finite 300s budget without weakening assertions.
    set_tests_properties(CtVisual PROPERTIES TIMEOUT 300)

    add_library(ct_plugin_abi_mismatch SHARED tests/plugins/AbiMismatchPlugin.cpp)
    target_include_directories(ct_plugin_abi_mismatch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(ct_plugin_abi_mismatch PROPERTIES
        PREFIX ""
        OUTPUT_NAME "ct_plugin_abi_mismatch"
        DEBUG_POSTFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test_plugins/abi_mismatch")
    ct_enable_utf8(ct_plugin_abi_mismatch)

    add_executable(CtHelicalReconTest tests/CtHelicalReconTest.cpp)
    target_link_libraries(CtHelicalReconTest PRIVATE
        ct_helical_recon ct_logging GTest::gtest Qt6::Core Qt6::Gui)
    add_dependencies(CtHelicalReconTest ct_opencv_dlls)
    ct_enable_utf8(CtHelicalReconTest)
    set_target_properties(CtHelicalReconTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtHelicalRecon COMMAND CtHelicalReconTest)
    set_tests_properties(CtHelicalRecon PROPERTIES TIMEOUT 180)

    add_executable(CtReconTest tests/CtReconTest.cpp tests/CtReconStreamingTest.cpp tests/CtComputeLeaseTest.cpp)
    target_compile_definitions(CtReconTest PRIVATE CTSTUDIO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(CtReconTest PRIVATE
        ct_recon ct_helical_recon ct_logging GTest::gtest Qt6::Core Qt6::Gui)
    add_dependencies(CtReconTest ct_opencv_dlls)
    ct_enable_utf8(CtReconTest)
    set_target_properties(CtReconTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtRecon COMMAND CtReconTest)
    set_tests_properties(CtRecon PROPERTIES TIMEOUT 300)

    add_executable(CtPluginHostTest tests/CtPluginHostTest.cpp)
    target_link_libraries(CtPluginHostTest PRIVATE
        ct_plugin_host ct_app_foundation ct_acquisition_core ct_image_processing ct_logging
        GTest::gtest Qt6::Gui)
    target_compile_definitions(CtPluginHostTest PRIVATE
        CT_EXAMPLE_PLUGINS_DIR="${CMAKE_BINARY_DIR}/examples/plugins"
        CT_TEST_ABI_MISMATCH_DLL="$<TARGET_FILE:ct_plugin_abi_mismatch>")
    add_dependencies(CtPluginHostTest
        ct_opencv_dlls ct_plugin_algo_gain_offset ct_plugin_sim_detector ct_plugin_abi_mismatch)
    ct_enable_utf8(CtPluginHostTest)
    set_target_properties(CtPluginHostTest PROPERTIES DEBUG_POSTFIX "")
    add_test(NAME CtPluginHost COMMAND CtPluginHostTest)
    set_tests_properties(CtPluginHost PROPERTIES TIMEOUT 120)

    # Station phantoms exercise full CPU reconstruction independently of acquisition timing.
    add_test(NAME CtStation COMMAND CtAcquisitionTest --gtest_filter=CtStation.*)
    set_tests_properties(CtStation PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE
        ENVIRONMENT "CT_BRIDGE_PROCESS=$<TARGET_FILE:CTStudio>")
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
install(TARGETS CTStudio AeosProfileTool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(WIN32)
    install(FILES tools/CTStudio-Reconstruction-Offline.cmd tools/CTStudio-Acquisition-Simulation.cmd
            DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(DIRECTORY "$<TARGET_FILE_DIR:opencv_core>/"
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    FILES_MATCHING PATTERN "*.dll")
if(_ct_zlib_dll_active AND EXISTS "${_ct_zlib_dll_active}")
    install(FILES "${_ct_zlib_dll_active}" DESTINATION ${CMAKE_INSTALL_BINDIR})
elseif(_ct_zlib_dll_rel AND EXISTS "${_ct_zlib_dll_rel}")
    install(FILES "${_ct_zlib_dll_rel}" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(CT_HAVE_ITK_BACKEND AND _ct_itk_bin_active AND EXISTS "${_ct_itk_bin_active}")
    install(DIRECTORY "${_ct_itk_bin_active}/"
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        FILES_MATCHING PATTERN "*.dll")
endif()
if((CTSTUDIO_BATCH_CUDA OR _ct_helical_cuda_enabled OR _ct_leap_use_cuda) AND _ct_cuda_bin_dir AND EXISTS "${_ct_cuda_bin_dir}")
    install(DIRECTORY "${_ct_cuda_bin_dir}/"
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        FILES_MATCHING
            PATTERN "cudart64_*.dll"
            PATTERN "cufft64_*.dll"
            PATTERN "cublas64_*.dll"
            PATTERN "cublasLt64_*.dll")
endif()
install(FILES README.md DESTINATION .)
install(TARGETS MotionCommissioningTool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(WIN32)
    install(FILES $<TARGET_FILE:open62541::open62541> DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(_ct_tls_bin)
        install(DIRECTORY "${_ct_tls_bin}/" DESTINATION ${CMAKE_INSTALL_BINDIR}
            FILES_MATCHING PATTERN "libcrypto*.dll" PATTERN "libssl*.dll")
    endif()
    foreach(_ct_license IN ITEMS open62541 openssl)
        string(TOUPPER "${_ct_license}" _ct_component)
        set(CT_${_ct_component}_LICENSE_FILE "${_ct_vcpkg_root}/share/${_ct_license}/copyright"
            CACHE FILEPATH "License supplied with the ${_ct_license} package")
        install(FILES "${CT_${_ct_component}_LICENSE_FILE}" DESTINATION "share/licenses/${_ct_license}")
    endforeach()
endif()
if(EXISTS "${qwindowkit_SOURCE_DIR}/LICENSE")
    install(FILES "${qwindowkit_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/QWindowKit)
endif()
if(EXISTS "${qt_advanced_docking_SOURCE_DIR}/LICENSE")
    install(FILES "${qt_advanced_docking_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/QtAdvancedDockingSystem)
endif()
if(EXISTS "${qt_advanced_docking_SOURCE_DIR}/gnu-lgpl-v2.1.md")
    install(FILES "${qt_advanced_docking_SOURCE_DIR}/gnu-lgpl-v2.1.md"
        DESTINATION share/licenses/QtAdvancedDockingSystem)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/edges_subpix/LICENSE")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/edges_subpix/LICENSE"
        DESTINATION share/licenses/EdgesSubPix)
endif()
if(EXISTS "${saribbon_SOURCE_DIR}/LICENSE")
    install(FILES "${saribbon_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/SARibbon)
endif()
if(EXISTS "${spdlog_SOURCE_DIR}/LICENSE")
    install(FILES "${spdlog_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/spdlog)
endif()
if(EXISTS "${leap_SOURCE_DIR}/LICENSE")
    install(FILES "${leap_SOURCE_DIR}/LICENSE"
        DESTINATION share/licenses/LEAP)
endif()
if(EXISTS "${leap_SOURCE_DIR}/NOTICE")
    install(FILES "${leap_SOURCE_DIR}/NOTICE"
        DESTINATION share/licenses/LEAP)
endif()

qt_generate_deploy_app_script(
    TARGET CTStudio
    OUTPUT_SCRIPT CT_DEPLOY_SCRIPT
    NO_TRANSLATIONS
    NO_UNSUPPORTED_PLATFORM_ERROR)
install(SCRIPT ${CT_DEPLOY_SCRIPT})
