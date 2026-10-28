cmake_minimum_required(VERSION 3.20)
project(hipvs_bridge_host_tests LANGUAGES C CXX)

# Compile the production C bridge against a test double for the external APIs.
# No ROCm, GPU, seekdb binary or third-party test framework is needed here.
set(BRIDGE_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/hipvs_bridge/seekdb_cuvs_bridge.c"
  CACHE FILEPATH "Production bridge source; may point to an unmodified baseline for call counts")
option(BRIDGE_TEST_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
function(add_bridge_host_test target)
  add_executable(${target} ${BRIDGE_TEST_SOURCE} mock_cuvs.cpp test_bridge.cpp)
  target_include_directories(${target} PRIVATE mock_include ../../tools/hipvs_bridge)
  target_compile_features(${target} PRIVATE c_std_11 cxx_std_17)
  target_compile_definitions(${target} PRIVATE __HIP_PLATFORM_AMD__)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
  if(BRIDGE_TEST_SANITIZERS)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
  add_test(NAME ${target} COMMAND ${target})
endfunction()
enable_testing()
add_bridge_host_test(hipvs_bridge_host_tests)
add_bridge_host_test(hipvs_bridge_small_cache_tests)
target_compile_definitions(hipvs_bridge_small_cache_tests PRIVATE SEEKDB_CUVS_MAX_CACHED_SCRATCH_BYTES=1024)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  # Deliberately unsanitized: the Python interpreter does not load ASan first.
  # The identical C bridge is sanitized in the two native executables above.
  add_library(hipvs_bridge_mock SHARED ${BRIDGE_TEST_SOURCE} mock_cuvs.cpp)
  target_include_directories(hipvs_bridge_mock PRIVATE mock_include ../../tools/hipvs_bridge)
  target_compile_features(hipvs_bridge_mock PRIVATE c_std_11 cxx_std_17)
  target_compile_definitions(hipvs_bridge_mock PRIVATE __HIP_PLATFORM_AMD__)
  target_compile_options(hipvs_bridge_mock PRIVATE -Wall -Wextra -Werror)
  add_test(NAME bridge_probe_contract COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_probe.py
    --bridge $<TARGET_FILE:hipvs_bridge_mock>
    --probe ${CMAKE_CURRENT_SOURCE_DIR}/../../docs/gpu-vector-index-hipvs-cuvs/validation/probe_bridge.py)
endif()
