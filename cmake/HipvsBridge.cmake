# Build the candidate bridge from the same checked-out source as seekdb.
# CPU-only builds never include this file or require HIP dependencies.
include_guard(GLOBAL)
option(SEEKDB_BUILD_CUVS_BRIDGE_FROM_SOURCE
  "Build the hipVS bridge from this source tree instead of a prebuilt library" ON)

function(seekdb_link_cuvs_bridge target)
  if(NOT OB_BUILD_CUVS)
    return()
  endif()
  if(NOT SEEKDB_BUILD_CUVS_BRIDGE_FROM_SOURCE)
    if(NOT EXISTS "${CUVS_BRIDGE_LIB}")
      message(FATAL_ERROR "OB_BUILD_CUVS needs a source-built bridge or an existing CUVS_BRIDGE_LIB")
    endif()
    target_link_libraries(${target} PUBLIC "${CUVS_BRIDGE_LIB}")
    return()
  endif()

  if(NOT TARGET seekdb_cuvs_candidate_bridge)
    set(HIPVS_ROOT "$ENV{HIPVS_ROOT}" CACHE PATH "Contest hipVS SDK root")
    set(ROCM_ROOT "$ENV{ROCM_ROOT}" CACHE PATH "Contest ROCm SDK root")
    if(NOT HIPVS_ROOT)
      set(HIPVS_ROOT "/opt/hipvs")
    endif()
    if(NOT ROCM_ROOT)
      set(ROCM_ROOT "/opt/rocm")
    endif()
    set(_hipcc "$ENV{HIPCC}")
    if(NOT _hipcc)
      set(_hipcc "${ROCM_ROOT}/bin/hipcc")
    endif()
    if(NOT EXISTS "${_hipcc}" OR
       NOT EXISTS "${HIPVS_ROOT}/include/cuvs/neighbors/cagra.h" OR
       NOT EXISTS "${HIPVS_ROOT}/lib/libcuvs_c.so")
      message(FATAL_ERROR
        "Candidate bridge requires the contest hipcc and hipVS SDK. Set HIPVS_ROOT/ROCM_ROOT/HIPCC; do not silently link a baseline binary.")
    endif()
    find_program(SEEKDB_CUVS_BASH NAMES bash REQUIRED)
    set(_bridge_dir "${PROJECT_BINARY_DIR}/hipvs_bridge")
    set(_bridge "${_bridge_dir}/libseekdb_cuvs_bridge_candidate.so")
    set(_source "${PROJECT_SOURCE_DIR}/tools/hipvs_bridge")
    add_custom_command(
      OUTPUT "${_bridge}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bridge_dir}"
      COMMAND "${CMAKE_COMMAND}" -E env
        "HIPVS_ROOT=${HIPVS_ROOT}" "ROCM_ROOT=${ROCM_ROOT}" "HIPCC=${_hipcc}"
        "${SEEKDB_CUVS_BASH}" "${_source}/build.sh" "${_bridge}"
      DEPENDS "${_source}/seekdb_cuvs_bridge.c"
              "${_source}/seekdb_cuvs_bridge.h" "${_source}/build.sh"
      COMMENT "Building source-matched AMD CAGRA candidate bridge"
      VERBATIM)
    add_custom_target(seekdb_cuvs_candidate_bridge_build DEPENDS "${_bridge}")
    add_library(seekdb_cuvs_candidate_bridge SHARED IMPORTED GLOBAL)
    set_target_properties(seekdb_cuvs_candidate_bridge PROPERTIES
      IMPORTED_LOCATION "${_bridge}")
    add_dependencies(seekdb_cuvs_candidate_bridge seekdb_cuvs_candidate_bridge_build)
  endif()
  target_link_libraries(${target} PUBLIC seekdb_cuvs_candidate_bridge)
endfunction()
