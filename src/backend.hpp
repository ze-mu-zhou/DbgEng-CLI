#pragma once

#include <string>

namespace dbgeng_cli {

struct BackendProbe {
    bool available = false;
    std::string dll_path;
    std::string file_version;
    std::string architecture;
    std::string error;
};

BackendProbe probe_backend();

}  // namespace dbgeng_cli
