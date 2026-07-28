#include <Windows.h>

#include <cstdlib>
#include <iostream>

#if defined(_M_IX86)
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_nested=_dbgeng_cli_breakpoint_nested")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_leaf=_dbgeng_cli_breakpoint_leaf")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_caller=_dbgeng_cli_breakpoint_caller")
#else
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_nested")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_leaf")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_caller")
#endif

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_nested(int value) {
    volatile int result = value + 1;
    return result;
}

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_leaf(int value) {
    volatile int result = dbgeng_cli_breakpoint_nested(value);
    return result + 1;
}

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_caller(int value) {
    volatile int result = dbgeng_cli_breakpoint_leaf(value);
    return result + 1;
}

int main(int argc, char** argv) {
    const DWORD delay = argc >= 2 ? static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10)) : 0;
    const int exit_code = argc >= 3 ? static_cast<int>(std::strtol(argv[2], nullptr, 10)) : 0;
    if (argc >= 4) {
        std::cout << "TARGET_STDOUT_SENTINEL\n" << std::flush;
    }
    volatile int debug_result = dbgeng_cli_breakpoint_caller(exit_code);
    UNREFERENCED_PARAMETER(debug_result);
    Sleep(delay);
    return exit_code;
}
