#include "supervisor.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <array>
#include <cstddef>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dbgeng_cli {
namespace {

class UniqueHandle final {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE value) : value_(value) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : value_(other.release()) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HANDLE get() const { return value_; }

    HANDLE release() {
        const HANDLE value = value_;
        value_ = nullptr;
        return value;
    }

    void reset(HANDLE value = nullptr) {
        if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE) {
            CloseHandle(value_);
        }
        value_ = value;
    }

private:
    HANDLE value_ = nullptr;
};

bool valid_handle(HANDLE handle) {
    return handle != nullptr && handle != INVALID_HANDLE_VALUE;
}

bool create_pipe(UniqueHandle& read_handle, UniqueHandle& write_handle) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE read_value = nullptr;
    HANDLE write_value = nullptr;
    if (!CreatePipe(&read_value, &write_value, &attributes, 0)) {
        return false;
    }
    read_handle.reset(read_value);
    write_handle.reset(write_value);
    return true;
}

bool make_non_inheritable(HANDLE handle) {
    return SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0) != FALSE;
}

std::wstring executable_path() {
    std::wstring path(32768, L'\0');
    const DWORD written = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (written == 0 || written >= path.size()) {
        return {};
    }
    path.resize(written);
    return path;
}

bool write_all(HANDLE destination, const char* data, DWORD size) {
    if (!valid_handle(destination)) {
        return true;
    }
    DWORD offset = 0;
    while (offset < size) {
        DWORD written = 0;
        if (!WriteFile(destination, data + offset, size - offset, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

void forward_input(HANDLE source, UniqueHandle destination) {
    if (!valid_handle(source)) {
        return;
    }
    std::array<char, 16384> buffer{};
    std::array<char, 3> prefix{};
    std::size_t prefix_size = 0;
    bool prefix_forwarded = false;
    while (true) {
        DWORD bytes_read = 0;
        if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read, nullptr) ||
            bytes_read == 0) {
            if (!prefix_forwarded && prefix_size != 0) {
                write_all(destination.get(), prefix.data(), static_cast<DWORD>(prefix_size));
            }
            return;
        }

        DWORD offset = 0;
        if (!prefix_forwarded) {
            while (prefix_size < prefix.size() && offset < bytes_read) {
                prefix[prefix_size++] = buffer[offset++];
            }
            if (prefix_size < prefix.size()) {
                continue;
            }
            prefix_forwarded = true;
            const bool utf8_bom = static_cast<unsigned char>(prefix[0]) == 0xEF &&
                                  static_cast<unsigned char>(prefix[1]) == 0xBB &&
                                  static_cast<unsigned char>(prefix[2]) == 0xBF;
            if (!utf8_bom && !write_all(destination.get(), prefix.data(), static_cast<DWORD>(prefix.size()))) {
                return;
            }
        }
        if (offset < bytes_read && !write_all(destination.get(), buffer.data() + offset, bytes_read - offset)) {
            return;
        }
    }
}

void relay_output(UniqueHandle source, HANDLE destination) {
    std::array<char, 16384> buffer{};
    while (true) {
        DWORD bytes_read = 0;
        if (!ReadFile(source.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read, nullptr) ||
            bytes_read == 0) {
            return;
        }
        if (!write_all(destination, buffer.data(), bytes_read)) {
            destination = nullptr;
        }
    }
}

int supervisor_error(const char* operation) {
    const DWORD error = GetLastError();
    std::cerr << "dbgeng-host supervisor failed: " << operation << " (Windows error " << error << ")\n";
    return 3;
}

}  // namespace

int run_supervisor() {
    UniqueHandle child_input_read;
    UniqueHandle child_input_write;
    UniqueHandle child_output_read;
    UniqueHandle child_output_write;
    UniqueHandle child_error_read;
    UniqueHandle child_error_write;
    if (!create_pipe(child_input_read, child_input_write) ||
        !create_pipe(child_output_read, child_output_write) ||
        !create_pipe(child_error_read, child_error_write)) {
        return supervisor_error("CreatePipe");
    }
    if (!make_non_inheritable(child_input_write.get()) ||
        !make_non_inheritable(child_output_read.get()) ||
        !make_non_inheritable(child_error_read.get())) {
        return supervisor_error("SetHandleInformation");
    }

    SIZE_T attribute_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
    if (attribute_bytes == 0) {
        return supervisor_error("InitializeProcThreadAttributeList");
    }
    std::vector<std::byte> attribute_storage(attribute_bytes);
    auto* attribute_list = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_bytes)) {
        return supervisor_error("InitializeProcThreadAttributeList");
    }

    const std::array<HANDLE, 3> inherited_handles{
        child_input_read.get(), child_output_write.get(), child_error_write.get()};
    if (!UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   const_cast<HANDLE*>(inherited_handles.data()), sizeof(inherited_handles),
                                   nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attribute_list);
        return supervisor_error("UpdateProcThreadAttribute");
    }

    const std::wstring path = executable_path();
    if (path.empty()) {
        DeleteProcThreadAttributeList(attribute_list);
        return supervisor_error("GetModuleFileNameW");
    }
    std::wstring command_line = L'"' + path + L"\" --internal-session-worker " +
                                std::to_wstring(GetCurrentProcessId());

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = child_input_read.get();
    startup.StartupInfo.hStdOutput = child_output_write.get();
    startup.StartupInfo.hStdError = child_error_write.get();
    startup.lpAttributeList = attribute_list;

    PROCESS_INFORMATION process_information{};
    const BOOL created = CreateProcessW(
        path.c_str(), command_line.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
        &startup.StartupInfo, &process_information);
    const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(attribute_list);
    if (!created) {
        SetLastError(create_error);
        return supervisor_error("CreateProcessW");
    }

    UniqueHandle child_process(process_information.hProcess);
    UniqueHandle child_thread(process_information.hThread);
    child_input_read.reset();
    child_output_write.reset();
    child_error_write.reset();

    std::thread input_thread;
    std::thread output_thread;
    std::thread error_thread;
    try {
        input_thread = std::thread(forward_input, GetStdHandle(STD_INPUT_HANDLE), std::move(child_input_write));
        output_thread = std::thread(relay_output, std::move(child_output_read), GetStdHandle(STD_OUTPUT_HANDLE));
        error_thread = std::thread(relay_output, std::move(child_error_read), GetStdHandle(STD_ERROR_HANDLE));
    } catch (...) {
        TerminateProcess(child_process.get(), 3);
        WaitForSingleObject(child_process.get(), INFINITE);
        if (input_thread.joinable()) {
            CancelSynchronousIo(input_thread.native_handle());
            input_thread.join();
        }
        if (output_thread.joinable()) {
            output_thread.join();
        }
        if (error_thread.joinable()) {
            error_thread.join();
        }
        std::cerr << "dbgeng-host supervisor failed: unable to start relay threads\n";
        return 3;
    }

    WaitForSingleObject(child_process.get(), INFINITE);
    CancelSynchronousIo(input_thread.native_handle());
    input_thread.join();
    output_thread.join();
    error_thread.join();

    DWORD exit_code = 3;
    if (!GetExitCodeProcess(child_process.get(), &exit_code)) {
        return supervisor_error("GetExitCodeProcess");
    }
    return static_cast<int>(exit_code);
}

}  // namespace dbgeng_cli
