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
)

target_include_directories(dbgeng_core PUBLIC src)
target_compile_features(dbgeng_core PUBLIC cxx_std_20)
target_compile_definitions(dbgeng_core PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(dbgeng_core PRIVATE version)

if(MSVC)
    target_compile_options(dbgeng_core PRIVATE /W4 /permissive- /EHsc)
endif()

add_executable(dbgeng-host src/main.cpp)
target_link_libraries(dbgeng-host PRIVATE dbgeng_core)

if(MSVC)
    target_compile_options(dbgeng-host PRIVATE /W4 /permissive- /EHsc)
endif()

include(CTest)

if(BUILD_TESTING)
    add_executable(protocol_tests tests/protocol_tests.cpp)
    target_link_libraries(protocol_tests PRIVATE dbgeng_core)

    if(MSVC)
        target_compile_options(protocol_tests PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_test(NAME protocol_tests COMMAND protocol_tests)
    add_test(NAME backend_probe COMMAND dbgeng-host --probe)
    set_tests_properties(backend_probe PROPERTIES
        ENVIRONMENT "DBGENG_CLI_RUNTIME_DIR=$ENV{SystemRoot}\\System32"
    )
endif()

install(TARGETS dbgeng-host RUNTIME DESTINATION bin)
