#include <Windows.h>

#include <cstdlib>
#include <iostream>

int main(int argc, char** argv) {
    const DWORD delay = argc >= 2 ? static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10)) : 0;
    const int exit_code = argc >= 3 ? static_cast<int>(std::strtol(argv[2], nullptr, 10)) : 0;
    if (argc >= 4) {
        std::cout << "TARGET_STDOUT_SENTINEL\n" << std::flush;
    }
    Sleep(delay);
    return exit_code;
}
