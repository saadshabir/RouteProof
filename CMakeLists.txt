cmake_minimum_required(VERSION 3.25.2)

project(RouteProof VERSION 0.1.0 LANGUAGES CXX)

# Set the default before dependencies load CTest. Presets can supply the
# initial value while an existing cache choice takes precedence.
option(BUILD_TESTING "Build the RouteProof acceptance tests" "${ROUTEPROOF_DEFAULT_BUILD_TESTING}")

include(cmake/Dependencies.cmake)

set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_INSTALL OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
set(PICOSHA2_TEST OFF CACHE BOOL "" FORCE)
set(PICOSHA2_EXAMPLE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(yaml-cpp nlohmann_json PicoSHA2)
target_precompile_headers(yaml-cpp PRIVATE <yaml-cpp/yaml.h>)

if(CMAKE_GENERATOR MATCHES "^Ninja")
    execute_process(
        COMMAND "${CMAKE_MAKE_PROGRAM}" --version
        OUTPUT_VARIABLE ROUTEPROOF_NINJA_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE ROUTEPROOF_NINJA_VERSION_RESULT
    )
    if(NOT ROUTEPROOF_NINJA_VERSION_RESULT EQUAL 0
       OR ROUTEPROOF_NINJA_VERSION VERSION_LESS 1.11.1)
        message(FATAL_ERROR "RouteProof requires Ninja 1.11.1 or newer when using a Ninja generator")
    endif()
endif()

set(ROUTEPROOF_EXPECTED_COMPILER_ID "" CACHE STRING
    "Require a compiler ID (GNU or Clang) for the selected build preset")

if(ROUTEPROOF_EXPECTED_COMPILER_ID
   AND NOT "${CMAKE_CXX_COMPILER_ID}" STREQUAL "${ROUTEPROOF_EXPECTED_COMPILER_ID}")
    message(FATAL_ERROR
        "Preset requires ${ROUTEPROOF_EXPECTED_COMPILER_ID}, but CMake selected ${CMAKE_CXX_COMPILER_ID}")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12.5.0)
        message(FATAL_ERROR "RouteProof requires GCC 12.5.0 or newer")
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18.1.8)
        message(FATAL_ERROR "RouteProof requires Clang 18.1.8 or newer")
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 21.0.0)
        message(FATAL_ERROR "RouteProof requires Apple Clang 21.0.0 or newer")
    endif()
else()
    message(FATAL_ERROR
        "Supported compilers are GCC 12.5.0+, Clang 18.1.8+, and Apple Clang 21.0.0+")
endif()

function(routeproof_cpp_target target)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endfunction()

add_library(routeproof_core STATIC
    src/input/document.cpp
    src/input/scenario_loader.cpp
    src/model/topology.cpp
    src/spf/shortest_paths.cpp
    src/forwarding/table.cpp
    src/output/baseline.cpp
    src/engine/replay.cpp
    src/analysis/reachability.cpp
    src/output/simulation.cpp
    src/output/simulation_history.cpp
    src/output/result_document.cpp
    src/output/result_validation.cpp
    src/output/comparison.cpp
    src/output/human.cpp
    src/bench/measurement.cpp
)

target_compile_features(routeproof_core PUBLIC cxx_std_20)
routeproof_cpp_target(routeproof_core)
target_include_directories(routeproof_core PUBLIC include PRIVATE src)
target_link_libraries(routeproof_core PRIVATE
    yaml-cpp::yaml-cpp
    nlohmann_json::nlohmann_json
    picosha2
)
target_precompile_headers(routeproof_core PRIVATE <nlohmann/json.hpp>)
target_compile_definitions(routeproof_core
    PUBLIC ROUTEPROOF_VERSION="${PROJECT_VERSION}"
    PRIVATE ROUTEPROOF_BUILD_TYPE="$<CONFIG>"
)

add_executable(routeproof app/main.cpp)
routeproof_cpp_target(routeproof)
target_include_directories(routeproof PRIVATE src)
target_link_libraries(routeproof PRIVATE routeproof_core)

if(BUILD_TESTING)
    include(CTest)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

    function(routeproof_add_cpp_check name target source fixture)
        add_executable(${target} "tests/integration/${source}")
        routeproof_cpp_target(${target})
        target_link_libraries(${target} PRIVATE routeproof_core ${ARGN})
        add_test(NAME ${name} COMMAND ${target} "${CMAKE_CURRENT_SOURCE_DIR}/examples/${fixture}")
    endfunction()

    function(routeproof_add_python_check name script)
        add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/${script}" ${ARGN})
    endfunction()

    set(routeproof_cli "$<TARGET_FILE:routeproof>")
    set(routeproof_diamond "diamond-failures.yaml")
    routeproof_add_cpp_check(input.physical_topology routeproof_topology_check physical_topology.cpp input/valid/physical-state.yaml)
    routeproof_add_python_check(input.input_fixtures tools/input/validate_fixtures.py "${routeproof_cli}")
    routeproof_add_cpp_check(input.input_limits routeproof_input_limits_check input_limits.cpp input/valid/diamond.yaml)
    routeproof_add_python_check(input.input_regressions tools/input/validate_regressions.py "${routeproof_cli}")
    routeproof_add_cpp_check(routing.routing_contract routeproof_routing_check routing.cpp routing/merged-ecmp.json)
    routeproof_add_python_check(routing.independent_oracle tests/reference/check_routing.py "${routeproof_cli}")
    routeproof_add_cpp_check(replay.replay_checker routeproof_replay_check replay_analysis.cpp "${routeproof_diamond}")
    routeproof_add_python_check(replay.independent_replay tests/reference/check_replay.py "${routeproof_cli}")
    routeproof_add_python_check(reports.semantic_comparisons tests/integration/check_comparisons.py
        "${routeproof_cli}" "${CMAKE_CURRENT_SOURCE_DIR}/examples/${routeproof_diamond}")
    routeproof_add_python_check(reports.operator_workflow tests/reference/check_operator.py "${routeproof_cli}")
    routeproof_add_cpp_check(reports.result_validation routeproof_result_validation_check result_validation.cpp
        "${routeproof_diamond}" nlohmann_json::nlohmann_json)
    target_include_directories(routeproof_result_validation_check PRIVATE src)
    routeproof_add_cpp_check(resilience.single_failures routeproof_single_failures_check single_failures.cpp
        "${routeproof_diamond}" nlohmann_json::nlohmann_json)
    routeproof_add_python_check(resilience.independent_oracle tests/reference/check_single_failures.py "${routeproof_cli}")
    routeproof_add_python_check(frr.offline_harness tests/frr/check_frr.py "${routeproof_cli}")
    routeproof_add_python_check(bench.harness_contract tests/bench/check_bench.py "${routeproof_cli}")
    routeproof_add_python_check(workflows.acceptance_contract tests/workflows/check_workflows.py "${routeproof_cli}")
    routeproof_add_python_check(workflows.launcher_contract tests/workflows/check_launcher.py)
    set_tests_properties(
        input.input_regressions routing.routing_contract routing.independent_oracle
        replay.replay_checker replay.independent_replay reports.semantic_comparisons reports.result_validation
        reports.operator_workflow
        resilience.single_failures resilience.independent_oracle frr.offline_harness
        bench.harness_contract workflows.acceptance_contract workflows.launcher_contract
        PROPERTIES TIMEOUT 60)
endif()

include(cmake/Installation.cmake)

message(STATUS "RouteProof model: ospf_spf_v1")
message(STATUS "RouteProof scenario schema: 1")
message(STATUS "RouteProof result schema: 1")
message(STATUS "RouteProof dependencies: yaml-cpp 0.9.0, nlohmann/json 3.12.0, PicoSHA2 1.0.1")
