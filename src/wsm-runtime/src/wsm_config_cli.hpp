#pragma once
// `wsm config ...` on Windows: files, environment and wsmd for the pure command in wsm/wsmfile/cli.hpp.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "wsm/paths.hpp"
#include "wsm/wsmfile/cli.hpp"

namespace wsm::config_cli {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;

inline int config_command(int argc, char** argv, const DaemonCall& call) {
    namespace wc = wsm::wsmfile::cli;
    wc::Io io;
    io.call = call;
    io.read_file = [](const std::string& p, std::string& text, std::string& err) {
        std::ifstream f(std::filesystem::path(p), std::ios::binary);
        if (!f) { err = "cannot open"; return false; }
        std::ostringstream ss; ss << f.rdbuf(); text = ss.str();
        return true;
    };
    io.write_file = [](const std::string& p, const std::string& text) {
        std::error_code ec;
        const std::filesystem::path path(p);
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        return f && (f << text) && f.flush();
    };
    io.exists = [](const std::string& p) { std::error_code ec; return std::filesystem::exists(std::filesystem::path(p), ec); };
    io.getenv_fn = [](const std::string& name) {
        const DWORD n = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
        if (!n) return std::string();
        std::string v(n, '\0');
        v.resize(GetEnvironmentVariableA(name.c_str(), v.data(), n));
        return v;
    };
    io.default_path = wsm::core::resolve_wsm_root() + "\\runtime\\config\\wsm.toml";
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
    return wc::run(args, io, std::cout, std::cerr);
}

}  // namespace wsm::config_cli
