cmake_minimum_required(VERSION 3.24)

project(DbgEngCLI VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "DbgEng-CLI currently supports Windows only")
endif()

if(MSVC)
    # Release archives must run without the Visual C++ Redistributable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(dbgeng_core STATIC
    src/backend.cpp
    src/protocol.cpp
    src/session.cpp
)

target_include_directories(dbgeng_core PUBLIC src)
target_compile_features(dbgeng_core PUBLIC cxx_std_20)
target_compile_definitions(dbgeng_core PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(dbgeng_core PRIVATE version ole32)

if(MSVC)
    target_compile_options(dbgeng_core PRIVATE /W4 /permissive- /EHsc)
endif()

add_executable(dbgeng-host
    src/main.cpp
    src/supervisor.cpp
)
target_link_libraries(dbgeng-host PRIVATE dbgeng_core)

if(MSVC)
    target_compile_options(dbgeng-host PRIVATE /W4 /permissive- /EHsc)
endif()

include(CTest)

if(BUILD_TESTING)
    add_executable(session_target tests/session_target.cpp)

    if(MSVC)
        target_compile_options(session_target PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_executable(protocol_tests tests/protocol_tests.cpp)
    target_link_libraries(protocol_tests PRIVATE dbgeng_core)

    if(MSVC)
        target_compile_options(protocol_tests PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_test(NAME protocol_tests COMMAND protocol_tests)

    add_executable(type_zero_step_tests tests/type_zero_step_tests.cpp)
    target_include_directories(type_zero_step_tests PRIVATE src)
    target_compile_features(type_zero_step_tests PRIVATE cxx_std_20)

    if(MSVC)
        target_compile_options(type_zero_step_tests PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_test(NAME type_zero_step_tests COMMAND type_zero_step_tests)

    add_executable(breakpoint_rollback_tests tests/breakpoint_rollback_tests.cpp)
    target_include_directories(breakpoint_rollback_tests PRIVATE src)
    target_compile_features(breakpoint_rollback_tests PRIVATE cxx_std_20)

    if(MSVC)
        target_compile_options(breakpoint_rollback_tests PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_test(NAME breakpoint_rollback_tests COMMAND breakpoint_rollback_tests)
    add_test(NAME backend_probe COMMAND dbgeng-host --probe)
    set(dbgeng_test_runtime "$ENV{SystemRoot}\\System32")
    if(CMAKE_SIZEOF_VOID_P EQUAL 4)
        set(dbgeng_test_runtime "$ENV{SystemRoot}\\SysWOW64")
    endif()
    set_tests_properties(backend_probe PROPERTIES
        ENVIRONMENT "DBGENG_CLI_RUNTIME_DIR=${dbgeng_test_runtime}"
    )

    foreach(session_scenario
            launch-exit
            interrupt-terminate
            attach-detach
            isolation
            cleanup-isolation
            probe-isolation
            host-protection
            event-fairness
            input-validation
            breakpoints
            registers
            step-basic
            step-out
            debug-feature-isolation)
        add_test(
            NAME session_${session_scenario}
            COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
                -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/session_integration.ps1
                -HostPath $<TARGET_FILE:dbgeng-host>
                -TargetPath $<TARGET_FILE:session_target>
                -RuntimeDirectory "${dbgeng_test_runtime}"
                -Scenario ${session_scenario}
        )
        set_tests_properties(session_${session_scenario} PROPERTIES TIMEOUT 30)
    endforeach()
endif()

install(TARGETS dbgeng-host RUNTIME DESTINATION bin)
