# Copies only runtime *.dll files for OpenCV, ITK, ZLIB, and (optionally) Qt6::Test
# into CT_OUT_DIR, matching the active build configuration and avoiding PDB/junk files.

function(ct_copy_dlls_from_dir src_dir dst_dir)
    if(NOT src_dir OR NOT EXISTS "${src_dir}")
        return()
    endif()
    file(GLOB _dlls LIST_DIRECTORIES FALSE "${src_dir}/*.dll")
    foreach(_dll IN LISTS _dlls)
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_dll}" "${dst_dir}"
            RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "Failed to copy runtime DLL ${_dll} -> ${dst_dir}")
        endif()
    endforeach()
endfunction()

function(ct_copy_single_dll src_file dst_dir)
    if(NOT src_file OR NOT EXISTS "${src_file}")
        return()
    endif()
    get_filename_component(_ext "${src_file}" LAST_EXT)
    string(TOLOWER "${_ext}" _ext_lower)
    if(NOT _ext_lower STREQUAL ".dll")
        return()
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${src_file}" "${dst_dir}"
        RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "Failed to copy runtime DLL ${src_file} -> ${dst_dir}")
    endif()
endfunction()

if(DEFINED CT_OPENCV_BIN_DIR)
    ct_copy_dlls_from_dir("${CT_OPENCV_BIN_DIR}" "${CT_OUT_DIR}")
endif()

if(DEFINED CT_ITK_BIN_DIR AND NOT "${CT_ITK_BIN_DIR}" STREQUAL "")
    ct_copy_dlls_from_dir("${CT_ITK_BIN_DIR}" "${CT_OUT_DIR}")
endif()

if(DEFINED CT_ZLIB_DLL AND NOT "${CT_ZLIB_DLL}" STREQUAL "")
    get_filename_component(_zlib_name "${CT_ZLIB_DLL}" NAME)
    # If ITK's config-matched bin directory already supplied the same ZLIB DLL,
    # keep it to avoid clobbering ITK's runtime ZLIB with a secondary prefix copy.
    if(NOT (DEFINED CT_ITK_BIN_DIR AND EXISTS "${CT_ITK_BIN_DIR}/${_zlib_name}"))
        ct_copy_single_dll("${CT_ZLIB_DLL}" "${CT_OUT_DIR}")
    endif()
endif()

if(DEFINED CT_QT_TEST_DLL AND NOT "${CT_QT_TEST_DLL}" STREQUAL "")
    ct_copy_single_dll("${CT_QT_TEST_DLL}" "${CT_OUT_DIR}")
endif()

if(DEFINED CT_QT_SQL_DLL AND NOT "${CT_QT_SQL_DLL}" STREQUAL "")
    ct_copy_single_dll("${CT_QT_SQL_DLL}" "${CT_OUT_DIR}")
endif()

if(DEFINED CT_QT_SQLITE_PLUGIN AND NOT "${CT_QT_SQLITE_PLUGIN}" STREQUAL "" AND EXISTS "${CT_QT_SQLITE_PLUGIN}")
    file(MAKE_DIRECTORY "${CT_OUT_DIR}/sqldrivers")
    ct_copy_single_dll("${CT_QT_SQLITE_PLUGIN}" "${CT_OUT_DIR}/sqldrivers")
endif()

if(DEFINED CT_CUDA_BIN_DIR AND NOT "${CT_CUDA_BIN_DIR}" STREQUAL "" AND EXISTS "${CT_CUDA_BIN_DIR}")
    file(GLOB _cuda_rt_dlls LIST_DIRECTORIES FALSE
        "${CT_CUDA_BIN_DIR}/cudart64_*.dll"
        "${CT_CUDA_BIN_DIR}/cufft64_*.dll"
        "${CT_CUDA_BIN_DIR}/cublas64_*.dll"
        "${CT_CUDA_BIN_DIR}/cublasLt64_*.dll")
    foreach(_dll IN LISTS _cuda_rt_dlls)
        ct_copy_single_dll("${_dll}" "${CT_OUT_DIR}")
    endforeach()
endif()

if(DEFINED CT_OPEN62541_DLL AND NOT "${CT_OPEN62541_DLL}" STREQUAL "")
    ct_copy_single_dll("${CT_OPEN62541_DLL}" "${CT_OUT_DIR}")
endif()

if(DEFINED CT_VCPKG_BIN_DIR AND NOT "${CT_VCPKG_BIN_DIR}" STREQUAL "" AND EXISTS "${CT_VCPKG_BIN_DIR}")
    file(GLOB _vcpkg_tls_dlls LIST_DIRECTORIES FALSE
        "${CT_VCPKG_BIN_DIR}/libcrypto*.dll"
        "${CT_VCPKG_BIN_DIR}/libssl*.dll")
    foreach(_dll IN LISTS _vcpkg_tls_dlls)
        ct_copy_single_dll("${_dll}" "${CT_OUT_DIR}")
    endforeach()
endif()
