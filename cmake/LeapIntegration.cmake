# ---------------------------------------------------------------------------
# LLNL/LEAP (MIT, LLNL-CODE-848657) pure C++/CUDA core integration
# Supports:
#   - Pinned Git SHA via FetchContent (override offline via FETCHCONTENT_SOURCE_DIR_LEAP)
#   - Automatic CUDA detection: LEAP_GPU=NVIDIA when CUDA+cuBLAS available, else LEAP_GPU=None (CPU/OpenMP)
#   - Static library target `ct_leap_core` (zero Python/PyTorch, zero DLL export issues on MSVC)
# ---------------------------------------------------------------------------

set(LEAP_GPU "" CACHE STRING "LLNL/LEAP accelerator backend (empty/Auto, NVIDIA, or None)")
string(TOUPPER "${LEAP_GPU}" _ct_leap_gpu_req)

set(_ct_leap_use_cuda FALSE)
if(_ct_leap_gpu_req STREQUAL "NONE" OR _ct_leap_gpu_req STREQUAL "OFF" OR _ct_leap_gpu_req STREQUAL "CPU")
    set(_ct_leap_use_cuda FALSE)
elseif(_ct_leap_gpu_req STREQUAL "NVIDIA" OR _ct_leap_gpu_req STREQUAL "CUDA")
    if(NOT CMAKE_CUDA_COMPILER)
        include(CheckLanguage)
        check_language(CUDA)
        if(CMAKE_CUDA_COMPILER)
            enable_language(CUDA)
        endif()
    endif()
    find_package(CUDAToolkit REQUIRED)
    if(NOT TARGET CUDA::cublas)
        message(FATAL_ERROR "LEAP_GPU=NVIDIA requires CUDA::cublas (install cublas + cublas_dev)")
    endif()
    set(_ct_leap_use_cuda TRUE)
    set(_ct_cuda_bin_dir "${CUDAToolkit_BIN_DIR}")
else()
    # Auto-detect: use NVIDIA GPU backend when CUDA + cuBLAS are available
    if(_ct_helical_cuda_enabled AND TARGET CUDA::cublas)
        set(_ct_leap_use_cuda TRUE)
    elseif(CTSTUDIO_ENABLE_HELICAL_CUDA)
        include(CheckLanguage)
        check_language(CUDA)
        if(CMAKE_CUDA_COMPILER)
            enable_language(CUDA)
            find_package(CUDAToolkit QUIET)
            if(CUDAToolkit_FOUND AND TARGET CUDA::cublas)
                set(_ct_leap_use_cuda TRUE)
                set(_ct_cuda_bin_dir "${CUDAToolkit_BIN_DIR}")
            endif()
        endif()
    endif()
endif()

if(_ct_leap_use_cuda)
    set(CT_LEAP_BACKEND_MODE "NVIDIA")
else()
    set(CT_LEAP_BACKEND_MODE "None")
endif()

cmake_policy(PUSH)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
FetchContent_Declare(leap
    GIT_REPOSITORY https://github.com/LLNL/LEAP.git
    GIT_TAG 63c954454415f4e4d5f0a7b2fb8c63700c52f842
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE)
FetchContent_GetProperties(leap)
if(NOT leap_POPULATED)
    FetchContent_Populate(leap)
endif()
cmake_policy(POP)

set(_leap_src "${leap_SOURCE_DIR}/src")
set(_ct_leap_cpp
    "${_leap_src}/tomographic_models.cpp"
    "${_leap_src}/list_of_tomographic_models.cpp"
    "${_leap_src}/parameters.cpp"
    "${_leap_src}/projectors/projectors.cpp"
    "${_leap_src}/fbp/filtered_backprojection.cpp"
    "${_leap_src}/projectors/projectors_SF_cpu.cpp"
    "${_leap_src}/projectors/projectors_Joseph_cpu.cpp"
    "${_leap_src}/projectors/projectors_symmetric_cpu.cpp"
    "${_leap_src}/projectors/projectors_Siddon_cpu.cpp"
    "${_leap_src}/projectors/sensitivity_cpu.cpp"
    "${_leap_src}/fbp/ramp_filter_cpu.cpp"
    "${_leap_src}/fbp/ray_weighting_cpu.cpp"
    "${_leap_src}/geometry/find_center_cpu.cpp"
    "${_leap_src}/geometry/geometric_calibration_cpu.cpp"
    "${_leap_src}/sinogram_replacement.cpp"
    "${_leap_src}/resample_cpu.cpp"
    "${_leap_src}/cpu_utils.cpp"
    "${_leap_src}/ray_tracing/phantom.cpp"
    "${_leap_src}/ray_tracing/analytic_ray_tracing.cpp"
    "${_leap_src}/geometry/rebin.cpp"
    "${_leap_src}/ring_removal.cpp"
    "${_leap_src}/inpainting.cpp"
    "${_leap_src}/segmentation.cpp"
    "${_leap_src}/statistics.cpp"
    "${_leap_src}/maximally_flat_filter.cpp"
    "${_leap_src}/finite_difference_filters.cpp"
    "${_leap_src}/file_io.cpp"
    "${_leap_src}/physics/xrayphysics.cpp"
    "${_leap_src}/physics/xrayphysics_c_interface.cpp"
    "${_leap_src}/physics/xsec.cpp"
    "${_leap_src}/physics/xscatter.cpp"
    "${_leap_src}/physics/xsec_raw.cpp"
    "${_leap_src}/physics/xscatter_raw.cpp"
    "${_leap_src}/physics/xsource.cpp"
    "${_leap_src}/physics/dual_energy_decomposition.cpp")

set(_ct_leap_cu
    "${_leap_src}/projectors/projectors_SF.cu"
    "${_leap_src}/projectors/projectors_extendedSF.cu"
    "${_leap_src}/projectors/projectors_Joseph.cu"
    "${_leap_src}/projectors/projectors_symmetric.cu"
    "${_leap_src}/projectors/projectors_attenuated.cu"
    "${_leap_src}/projectors/projectors_Siddon.cu"
    "${_leap_src}/projectors/backprojectors_VD.cu"
    "${_leap_src}/projectors/sensitivity.cu"
    "${_leap_src}/fbp/ramp_filter.cu"
    "${_leap_src}/resample.cu"
    "${_leap_src}/denoise/noise_filters.cu"
    "${_leap_src}/denoise/total_variation.cu"
    "${_leap_src}/denoise/matching_pursuit.cu"
    "${_leap_src}/denoise/bilateral_filter.cu"
    "${_leap_src}/denoise/guided_filter.cu"
    "${_leap_src}/geometry/geometric_calibration.cu"
    "${_leap_src}/fbp/ray_weighting.cu"
    "${_leap_src}/scatter_models.cu"
    "${_leap_src}/ray_tracing/analytic_ray_tracing_gpu.cu"
    "${_leap_src}/cuda_utils.cu"
    "${_leap_src}/physics/billiards.cu")

add_library(ct_leap_core STATIC ${_ct_leap_cpp})
if(_ct_leap_use_cuda)
    target_sources(ct_leap_core PRIVATE ${_ct_leap_cu})
endif()

target_include_directories(ct_leap_core
    PUBLIC
        "${_leap_src}"
    PRIVATE
        "${_leap_src}/fbp"
        "${_leap_src}/projectors"
        "${_leap_src}/denoise"
        "${_leap_src}/geometry"
        "${_leap_src}/ray_tracing"
        "${_leap_src}/physics")

set_target_properties(ct_leap_core PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF
    DEBUG_POSTFIX "")

find_package(OpenMP QUIET COMPONENTS CXX)
if(OpenMP_CXX_FOUND)
    target_link_libraries(ct_leap_core PUBLIC OpenMP::OpenMP_CXX)
endif()

if(MSVC)
    target_compile_options(ct_leap_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W0>)
    target_compile_definitions(ct_leap_core PRIVATE WIN32 PROJECTOR_EXPORTS _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()

if(_ct_leap_use_cuda)
    set(CTSTUDIO_CUDA_ARCHITECTURES "75;86;89-real;89-virtual"
        CACHE STRING "CUDA architectures for CTStudio CUDA libraries (semicolon-separated)")
    set_target_properties(ct_leap_core PROPERTIES
        CUDA_STANDARD 17
        CUDA_ARCHITECTURES "${CTSTUDIO_CUDA_ARCHITECTURES}")
    target_compile_definitions(ct_leap_core
        PUBLIC CT_LEAP_AVAILABLE=1 CT_LEAP_CUDA=1
        PRIVATE __USE_GPU __INCLUDE_CUFFT)
    target_compile_options(ct_leap_core PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--use_fast_math>)
    target_link_libraries(ct_leap_core PUBLIC CUDA::cudart CUDA::cublas CUDA::cufft)
    message(STATUS "CTStudio: LLNL/LEAP enabled with NVIDIA CUDA backend (${CUDAToolkit_VERSION})")
else()
    target_compile_definitions(ct_leap_core
        PUBLIC CT_LEAP_AVAILABLE=1
        PRIVATE __USE_CPU)
    message(STATUS "CTStudio: LLNL/LEAP enabled with CPU/OpenMP backend (LEAP_GPU=None)")
endif()
