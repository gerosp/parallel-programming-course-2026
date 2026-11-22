cmake_minimum_required(VERSION 3.20)

# Support both the repository's presets and a standalone `cmake -S . -B ...`.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab2 LANGUAGES CXX)
    find_package(Threads REQUIRED)
    include(CTest)
endif()

option(LAB2_ENABLE_TSAN "Instrument the lab2 scheduler, runner and tests with ThreadSanitizer" OFF)
if(LAB2_ENABLE_TSAN AND
   (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
    NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
    message(FATAL_ERROR "LAB2_ENABLE_TSAN requires Linux with GCC or Clang (use WSL on Windows)")
endif()

add_library(lab2_scheduler src/scheduler.cpp)
target_compile_features(lab2_scheduler PUBLIC cxx_std_20)
target_include_directories(lab2_scheduler PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lab2_scheduler PUBLIC Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lab2_scheduler PUBLIC -Wall -Wextra -Wpedantic)
endif()
if(LAB2_ENABLE_TSAN)
    target_compile_options(lab2_scheduler PUBLIC -fsanitize=thread -g -O1 -fno-omit-frame-pointer)
    target_link_options(lab2_scheduler PUBLIC -fsanitize=thread)
endif()

add_executable(lab2 src/main.cpp)
target_link_libraries(lab2 PRIVATE lab2_scheduler)

# These measure native execution; scheduler sanitizer flags do not apply to them.
add_executable(lab2_stress extra/stress.cpp)
add_executable(lab2_ministress extra/ministress.cpp)
foreach(target IN ITEMS lab2_stress lab2_ministress)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE Threads::Threads)
endforeach()
set_target_properties(lab2_stress PROPERTIES OUTPUT_NAME stress)
set_target_properties(lab2_ministress PROPERTIES OUTPUT_NAME ministress)

if(BUILD_TESTING)
    add_executable(scheduler_sync_test extra/scheduler_sync_test.cpp)
    target_link_libraries(scheduler_sync_test PRIVATE lab2_scheduler)
    add_test(NAME lab2_sync COMMAND scheduler_sync_test)

    add_test(NAME lab2_withdraw_v0 COMMAND lab2 withdraw-v0 first log)
    set_tests_properties(lab2_withdraw_v0 PROPERTIES
        PASS_REGULAR_EXPRESSION "schedule AAAB -> ok")
    add_test(NAME lab2_withdraw_v1 COMMAND lab2 withdraw-v1 first log)
    set_tests_properties(lab2_withdraw_v1 PROPERTIES
        PASS_REGULAR_EXPRESSION "schedule AAAABB -> ok")
    add_test(NAME lab2_transfer COMMAND lab2 transfer first)
    set_tests_properties(lab2_transfer PROPERTIES
        PASS_REGULAR_EXPRESSION "schedule AAAABBBB -> ok")
    add_test(NAME lab2_transfer_deadlock COMMAND lab2 transfer replay AB log)
    set_tests_properties(lab2_transfer_deadlock PROPERTIES
        PASS_REGULAR_EXPRESSION "schedule AB -> DEADLOCK held=[{]a:A, b:B[}]")
    add_test(NAME lab2_withdraw_replay COMMAND lab2 withdraw-v1 replay AAAABB)
    set_tests_properties(lab2_withdraw_replay PROPERTIES
        PASS_REGULAR_EXPRESSION "schedule AAAABB -> ok")

    set_tests_properties(lab2_sync lab2_withdraw_v0 lab2_withdraw_v1
        lab2_transfer lab2_transfer_deadlock lab2_withdraw_replay PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
        FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer")

    # One command rebuilds the runner/tests before checking them.
    add_custom_target(lab2_check
        COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure -R "^lab2_"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        DEPENDS lab2 scheduler_sync_test
        USES_TERMINAL)
endif()
