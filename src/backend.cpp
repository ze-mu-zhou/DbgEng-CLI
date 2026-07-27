#include "backend.hpp"

#include <Windows.h>
#include <DbgEng.h>

#include <array>
#include <filesystem>
#include <sstream>
#include <string_view>
#include <vector>

namespace dbgeng_cli {
namespace {

using DebugCreateFunction = HRESULT(WINAPI*)(REFIID interface_id, void** interface_pointer);

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string output(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), output.data(), size,
                        nullptr, nullptr);
    return output;
}

std::wstring environment_value(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    value.resize(written);
    return value;
}

std::filesystem::path executable_directory() {
    std::wstring path(32768, L'\0');
    const DWORD written = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (written == 0 || written >= path.size()) {
        return {};
    }
    path.resize(written);
    return std::filesystem::path(path).parent_path();
}

std::vector<std::filesystem::path> candidate_paths() {
    std::vector<std::filesystem::path> paths;

    const std::wstring explicit_directory = environment_value(L"DBGENG_CLI_RUNTIME_DIR");
    if (!explicit_directory.empty()) {
        paths.emplace_back(std::filesystem::path(explicit_directory) / L"dbgeng.dll");
    }

#if defined(_M_ARM64)
    constexpr wchar_t architecture_directory[] = L"arm64";
#elif defined(_WIN64)
    constexpr wchar_t architecture_directory[] = L"x64";
#else
    constexpr wchar_t architecture_directory[] = L"x86";
#endif

    const auto executable_dir = executable_directory();
    if (!executable_dir.empty()) {
        paths.emplace_back(executable_dir / L"runtime" / architecture_directory / L"dbgeng.dll");
    }
    return paths;
}

std::string windows_error(DWORD code) {
    wchar_t* message = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr, code, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
    if (length == 0 || message == nullptr) {
        return "Windows error " + std::to_string(code);
    }
    std::wstring text(message, length);
    LocalFree(message);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) {
        text.pop_back();
    }
    return utf8_from_wide(text);
}

std::string file_version(const std::filesystem::path& path) {
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0) {
        return {};
    }
    std::vector<std::byte> buffer(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buffer.data())) {
        return {};
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) || info == nullptr ||
        info_size < sizeof(VS_FIXEDFILEINFO)) {
        return {};
    }
    std::ostringstream stream;
    stream << HIWORD(info->dwFileVersionMS) << '.' << LOWORD(info->dwFileVersionMS) << '.'
           << HIWORD(info->dwFileVersionLS) << '.' << LOWORD(info->dwFileVersionLS);
    return stream.str();
}

HMODULE load_candidate(const std::filesystem::path& path) {
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

}  // namespace

BackendProbe probe_backend() {
    BackendProbe result;
#if defined(_M_ARM64)
    result.architecture = "arm64";
#elif defined(_WIN64)
    result.architecture = "x64";
#else
    result.architecture = "x86";
#endif

    std::vector<std::string> failures;
    for (const auto& path : candidate_paths()) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) {
            continue;
        }

        HMODULE module = load_candidate(path);
        if (module == nullptr) {
            failures.push_back(utf8_from_wide(path.wstring()) + ": " + windows_error(GetLastError()));
            continue;
        }

        const auto debug_create =
            reinterpret_cast<DebugCreateFunction>(GetProcAddress(module, "DebugCreate"));
        if (debug_create == nullptr) {
            failures.push_back(utf8_from_wide(path.wstring()) + ": DebugCreate export not found");
            FreeLibrary(module);
            continue;
        }

        IDebugClient* client = nullptr;
        const HRESULT create_result =
            debug_create(__uuidof(IDebugClient), reinterpret_cast<void**>(&client));
        if (FAILED(create_result) || client == nullptr) {
            std::ostringstream message;
            message << utf8_from_wide(path.wstring()) << ": DebugCreate failed with HRESULT 0x" << std::hex
                    << static_cast<unsigned long>(create_result);
            failures.push_back(message.str());
            FreeLibrary(module);
            continue;
        }

        IDebugControl* control = nullptr;
        const HRESULT query_result = client->QueryInterface(__uuidof(IDebugControl), reinterpret_cast<void**>(&control));
        if (control != nullptr) {
            control->Release();
        }
        client->Release();

        if (FAILED(query_result)) {
            std::ostringstream message;
            message << utf8_from_wide(path.wstring()) << ": IDebugControl unavailable, HRESULT 0x" << std::hex
                    << static_cast<unsigned long>(query_result);
            failures.push_back(message.str());
            FreeLibrary(module);
            continue;
        }

        result.available = true;
        result.dll_path = utf8_from_wide(path.wstring());
        result.file_version = file_version(path);
        FreeLibrary(module);
        return result;
    }

    if (failures.empty()) {
        result.error = "bundled dbgeng.dll was not found; restore the runtime directory or set DBGENG_CLI_RUNTIME_DIR for development";
    } else {
        result.error = failures.front();
    }
    return result;
}

}  // namespace dbgeng_cli
