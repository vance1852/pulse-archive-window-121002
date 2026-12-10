cmake_minimum_required(VERSION 3.16)
project(FixtureIntegrity LANGUAGES CXX)
enable_testing()
add_test(NAME bench_1 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/ordinary.txt")
add_test(NAME bench_2 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/spare.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/spliced.txt")
add_executable(fixture_probe fixture_probe.cpp)
target_compile_features(fixture_probe PRIVATE cxx_std_17)
add_test(NAME tables COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/data/references.csv")
add_test(NAME curve_positive COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/response_curves/positive.csv")
add_test(NAME curve_mirror COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/response_curves/mirror.csv")

# 档案审核工具：可反复办理的 C++17 审核器（离线、单线程、无第三方依赖）
add_executable(archive_audit src/archive_audit.cpp)
target_compile_features(archive_audit PRIVATE cxx_std_17)
set_target_properties(archive_audit PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(archive_audit PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

add_test(NAME audit_selftest COMMAND archive_audit selftest)
add_test(NAME audit_verify
    COMMAND archive_audit verify --root "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME audit_full
    COMMAND archive_audit audit --root "${CMAKE_CURRENT_SOURCE_DIR}"
          --out "${CMAKE_CURRENT_BINARY_DIR}/audit-out")
add_test(NAME audit_query_ordinary
    COMMAND archive_audit query ordinary --root "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME audit_query_spliced
    COMMAND archive_audit query spliced --root "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME audit_query_pa
    COMMAND archive_audit query pa --root "${CMAKE_CURRENT_SOURCE_DIR}")
set_tests_properties(audit_query_ordinary PROPERTIES PASS_REGULAR_EXPRESSION "3920")
set_tests_properties(audit_query_spliced PROPERTIES PASS_REGULAR_EXPRESSION "3920")
set_tests_properties(audit_query_pa PROPERTIES PASS_REGULAR_EXPRESSION "480")
