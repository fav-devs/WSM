#pragma once
// Requests that change things must come from this PC's own tools, not from a web page: a browser tab on any site can
// reach 127.0.0.1:17421 too, and it always sends an Origin header with a POST. The CLI, wsmlaunch and the Manager send
// none; WSM's own pages are served from 127.0.0.1. Pure (tests/wsm_wsmfile_tests.cpp).
#include <cctype>
#include <string>

namespace wsm::http {

// The Origin header of a raw HTTP request ("" when there is none).
inline std::string origin_of(const std::string& req) {
    const std::string head = req.substr(0, req.find("\r\n\r\n"));
    std::string lower = head;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto o = lower.find("\r\norigin:");
    if (o == std::string::npos) return {};
    const auto e = head.find("\r\n", o + 2);
    std::string v = head.substr(o + 9, e == std::string::npos ? std::string::npos : e - o - 9);
    v.erase(0, v.find_first_not_of(" \t"));
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
}

inline bool origin_is_local(const std::string& origin) {
    if (origin.empty() || origin == "null") return true;
    for (const char* p : {"http://127.0.0.1", "https://127.0.0.1", "http://localhost", "https://localhost", "http://[::1]"}) {
        const std::string prefix = p;
        if (origin.compare(0, prefix.size(), prefix) != 0) continue;
        if (origin.size() == prefix.size() || origin[prefix.size()] == ':' || origin[prefix.size()] == '/') return true;   // not localhost.evil.com
    }
    return false;
}

// A header's value from a raw HTTP request ("" when there is none). Name in lower case.
inline std::string header_of(const std::string& req, const std::string& name) {
    const std::string head = req.substr(0, req.find("\r\n\r\n"));
    std::string lower = head;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string key = "\r\n" + name + ":";
    const auto at = lower.find(key);
    if (at == std::string::npos) return {};
    const auto b = at + key.size();
    const auto e = lower.find("\r\n", b);
    std::string v = lower.substr(b, e == std::string::npos ? std::string::npos : e - b);
    v.erase(0, v.find_first_not_of(" \t"));
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
}

// False for a request a web page sent through the user's browser: a DNS-rebinding page reaches 127.0.0.1 under its
// own host name, and a browser marks another site's requests with Sec-Fetch-Site. WSM's programs send neither.
inline bool request_is_local(const std::string& req) {
    std::string host = header_of(req, "host");
    if (!host.empty()) {
        const auto colon = host.rfind(':');
        if (colon != std::string::npos && host.find(']', colon) == std::string::npos) host.erase(colon);
        if (host != "127.0.0.1" && host != "localhost" && host != "[::1]") return false;
    }
    const std::string site = header_of(req, "sec-fetch-site");
    return site.empty() || site == "same-origin" || site == "none";
}

}  // namespace wsm::http
