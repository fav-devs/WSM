// wsmd's side of wsm.toml (docs/wsmfile.md): the /api/config/* requests, each on its own thread. The engine itself is
// pure (wsm/wsmfile/engine.hpp); this file gives it a loopback HTTP client to wsmd, the files and the clock.
#include "wsmfile_service.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "wsm/local_origin.hpp"
#include "wsm/wsmfile/engine.hpp"

namespace wsm::runtime::wsmfile_service {
namespace {

namespace wf = wsm::wsmfile;

std::mutex g_apply_mu;            // one apply or rollback at a time
std::atomic<int> g_threads{0};    // a page that floods the API gets 503, not a thread per request

std::string response(int code, const std::string& body) {
    const char* status = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 403 ? "Forbidden" : code == 404 ? "Not Found"
                       : code == 409 ? "Conflict" : code == 503 ? "Service Unavailable" : "Error";
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << status << "\r\nContent-Type: application/json\r\n"
      << "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\nAccess-Control-Allow-Headers: Content-Type\r\n"
      << "Content-Length: " << body.size() << "\r\nConnection: close\r\n\r\n" << body;
    return o.str();
}

void send_all(SOCKET s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        const int n = send(s, data.data() + off, static_cast<int>(std::min<size_t>(data.size() - off, 1 << 20)), 0);
        if (n <= 0) return;
        off += static_cast<size_t>(n);
    }
}

// One request to this same wsmd, served by its main loop while this thread waits.
int loopback(const std::string& method, const std::string& path, const std::string& body, std::string& out) {
    out.clear();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return 0; }
    DWORD to = 180000;   // /api/files/start and the guest check wait on the Mac
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    send_all(s, method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
    std::string resp; char buf[8192]; int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
    closesocket(s);
    const auto p = resp.find("\r\n\r\n");
    if (p == std::string::npos || resp.size() < 12) return 0;
    out = resp.substr(p + 4);
    return std::atoi(resp.c_str() + 9);
}

bool read_text(const std::string& path, std::string& text, std::string& err) {
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::ostringstream ss; ss << f.rdbuf();
    text = ss.str();
    return true;
}

// Written next to the target and moved over it, so a power cut never leaves half a file.
bool write_text(const std::string& path, const std::string& text) {
    std::error_code ec;
    const std::filesystem::path target(path);
    std::filesystem::create_directories(target.parent_path(), ec);
    std::filesystem::path tmp = target;
    tmp += ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return false; f << text; if (!f.flush()) return false; }
    return MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::string env_var(const std::string& name) {
    const DWORD n = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
    if (!n) return {};
    std::string v(n, '\0');
    v.resize(GetEnvironmentVariableA(name.c_str(), v.data(), n));
    return v;
}

void serve(SOCKET client, std::string request, std::string method, std::string path, std::string wsm_root) {
    const auto body_at = request.find("\r\n\r\n");
    const std::string body = body_at == std::string::npos ? std::string() : request.substr(body_at + 4);
    wf::Env env;
    env.http = loopback;
    env.sleep_ms = [](int ms) { Sleep(static_cast<DWORD>(ms)); };
    env.now_ms = [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    };
    env.read_file = read_text;
    env.write_file = write_text;
    env.getenv_fn = env_var;
    env.config_path = wsm_root + "\\runtime\\config\\wsm.toml";
    env.journal_path = wsm_root + "\\runtime\\config\\wsmfile-journal.json";

    int code = 404; std::string json = "{\"ok\":false,\"error\":\"not_found\"}";
    const bool changes = method == "POST" && (path == "/api/config/apply" || path == "/api/config/rollback");
    try {
        if (changes) {
            std::unique_lock<std::mutex> lock(g_apply_mu, std::try_to_lock);
            if (!lock.owns_lock()) { code = 409; json = "{\"ok\":false,\"error\":\"another wsm.toml apply is running\"}"; }
            else wf::handle_config_api(method, path, body, env, code, json);
        } else {
            wf::handle_config_api(method, path, body, env, code, json);
        }
    } catch (const std::exception& e) {
        code = 500; json = "{\"ok\":false,\"error\":" + wsm::runtime::mj::quote(std::string("internal error: ") + e.what()) + "}";
    }
    send_all(client, response(code, json));
    shutdown(client, SD_SEND);
    closesocket(client);
}

}  // namespace

bool take(SOCKET client, const std::string& request, const std::string& method, const std::string& path, const std::string& wsm_root) {
    if (path.rfind("/api/config/", 0) != 0) return false;
    if (method == "OPTIONS") { send_all(client, response(200, "")); closesocket(client); return true; }
    // Reading is harmless, but the live settings and the saved file are the user's: no foreign page gets either.
    if (!wsm::http::origin_is_local(wsm::http::origin_of(request))) {
        send_all(client, response(403, "{\"ok\":false,\"error\":\"requests from web pages are refused\"}"));
        closesocket(client);
        return true;
    }
    if (g_threads.load() >= 4) {
        send_all(client, response(503, "{\"ok\":false,\"error\":\"busy\"}"));
        closesocket(client);
        return true;
    }
    ++g_threads;
    try {
        std::thread([=] {
            serve(client, request, method, path, wsm_root);
            --g_threads;
        }).detach();
    } catch (...) {   // no thread: answer here rather than leave the caller hanging
        --g_threads;
        send_all(client, response(503, "{\"ok\":false,\"error\":\"busy\"}"));
        closesocket(client);
    }
    return true;
}

}  // namespace wsm::runtime::wsmfile_service
