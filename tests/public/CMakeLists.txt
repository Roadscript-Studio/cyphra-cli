# Tests that build from this repository alone: no Roadscript Engine and no OpenCV. See tests/README.md.
cmake_minimum_required(VERSION 3.25)
project(rse_public_tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
enable_testing()

add_executable(cli_resource_policy_test
    "${ROOT}/tests/regression/cli_resource_test.cpp" "${ROOT}/apps/cli/cli_resource_policy.cpp")
target_compile_definitions(cli_resource_policy_test PRIVATE RSE_POLICY_ONLY)

add_executable(cli_inspect_test
    "${CMAKE_CURRENT_SOURCE_DIR}/cli_inspect_test.cpp" "${ROOT}/apps/cli/cli_image_inspect.cpp")

foreach(test cli_resource_policy_test cli_inspect_test)
    target_include_directories(${test} PRIVATE "${ROOT}")
    add_test(NAME ${test} COMMAND ${test})
endforeach()
