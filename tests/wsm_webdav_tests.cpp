// WebDAV share (~/Windows in macOS): requests that must never lose the user's Windows files.
#include "wsm/webdav_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

const uint16_t kPort = 17499;
const std::string kToken = "test-token";

// "/test-token/C/Users/..." for a Windows path, each segment percent-encoded.
std::string url_for(const fs::path& p) {
    const auto u8 = p.u8string();
    const std::string s(u8.begin(), u8.end());
    std::string out = "/" + kToken + "/" + std::string(1, s[0]);
    for (size_t i = 2; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\\') out += '/';
        else if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
        else { char hex[4]; std::snprintf(hex, sizeof(hex), "%%%02X", c); out += hex; }
    }
    return out;
}

// Sends raw bytes; with close_early the connection ends without reading an answer.
std::string send_request(const std::string& raw, bool close_early = false) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return {}; }
    send(s, raw.data(), static_cast<int>(raw.size()), 0);
    std::string reply;
    if (!close_early) {
        char buf[4096];
        int n = recv(s, buf, sizeof(buf), 0);
        if (n > 0) reply.assign(buf, n);
    }
    closesocket(s);
    return reply;
}

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("wsm-webdav-tests-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    wsm::runtime::WebDavServer server(kPort, kToken);
    std::string err;
    if (!server.start(err)) { std::printf("FAIL server: %s\n", err.c_str()); return 1; }

    {   // Finder renames "photos" to "Photos": NTFS sees one folder, which must survive.
        fs::create_directories(dir / "photos");
        std::ofstream(dir / "photos" / "a.txt") << "keep me";
        std::string reply = send_request("MOVE " + url_for(dir / "photos") + " HTTP/1.1\r\nHost: x\r\n"
                                         "Destination: http://x" + url_for(dir / "Photos") + "\r\nConnection: close\r\n\r\n");
        check(read_all(dir / "Photos" / "a.txt") == "keep me", "case-only rename keeps the folder's files");
        bool renamed = false;
        for (const auto& e : fs::directory_iterator(dir)) renamed |= e.path().filename() == L"Photos";
        check(renamed, "case-only rename changes the name's case");
        check(reply.rfind("HTTP/1.1 2", 0) == 0, "case-only rename answers 2xx");
    }
    {   // A MOVE onto its own path changes nothing.
        std::ofstream(dir / "same.txt") << "same";
        send_request("MOVE " + url_for(dir / "same.txt") + " HTTP/1.1\r\nHost: x\r\n"
                     "Destination: http://x" + url_for(dir / "same.txt") + "\r\nConnection: close\r\n\r\n");
        check(read_all(dir / "same.txt") == "same", "MOVE onto itself keeps the file");
    }
    {   // An upload that stops halfway leaves the Windows file as it was.
        std::ofstream(dir / "doc.txt") << "original";
        send_request("PUT " + url_for(dir / "doc.txt") + " HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\npartial", true);
        for (int i = 0; i < 50 && read_all(dir / "doc.txt") != "original"; ++i) Sleep(100);
        Sleep(500);
        check(read_all(dir / "doc.txt") == "original", "interrupted PUT keeps the old file");
        size_t left = 0;
        for (const auto& e : fs::directory_iterator(dir)) left += e.path().filename() != L"doc.txt" &&
                                                                 e.path().filename().wstring().find(L"doc.txt") != std::wstring::npos;
        check(left == 0, "interrupted PUT leaves no partial file");
    }
    {   // A complete upload replaces the file.
        std::string reply = send_request("PUT " + url_for(dir / "doc.txt") + " HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n"
                                         "Connection: close\r\n\r\nnew");
        check(read_all(dir / "doc.txt") == "new", "complete PUT replaces the file");
        check(reply.rfind("HTTP/1.1 204", 0) == 0, "complete PUT over a file answers 204");
    }

    {   // A range that starts past the end: 416, never a Content-Length that wrapped around.
        std::ofstream(dir / "small.txt") << std::string(100, 'x');
        std::string reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=500-\r\n"
                                         "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 416", 0) == 0, "range past the end answers 416");
        check(reply.find("Content-Range: bytes */100") != std::string::npos, "416 names the file size");
        // A reversed range is ignored: the whole file, 200.
        reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=50-10\r\n"
                             "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 200", 0) == 0 && reply.find("Content-Length: 100\r\n") != std::string::npos,
              "reversed range sends the whole file");
        // A normal range still works.
        reply = send_request("GET " + url_for(dir / "small.txt") + " HTTP/1.1\r\nHost: x\r\nRange: bytes=10-19\r\n"
                             "Connection: close\r\n\r\n");
        check(reply.rfind("HTTP/1.1 206", 0) == 0 && reply.find("Content-Length: 10\r\n") != std::string::npos,
              "range inside the file answers 206 with its length");
    }

    server.stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
