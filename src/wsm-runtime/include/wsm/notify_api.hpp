#pragma once
// Daemon endpoints for notifications and link handoff, kept out of wsmd.cpp:
//   GET|POST /api/settings/notifications   {enabled, respect_focus_assist, show_body, rate_*, apps:[{bundle,mode}]} or "on"/"off"
//   POST     /api/notify/test              {title, body, bundle?}  raises a toast without any Mac
//   GET|POST /api/settings/links           {rules:[{match,target}], default, mac_to_windows, ask_first:[host]}
//   GET|POST /api/settings/second-display {enabled, monitor, width, height}; applies at the next VM start
//   POST     /api/open-url                 "<url>" or {url, mac?} : open a Windows link on the Mac (sends OPENURL)
#include <string>

#include "wsm/mini_json.hpp"
#include "wsm/notify_service.hpp"
#include "wsm/second_display.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace wsm::runtime {

inline std::string api_error(const std::string& e) { return "{\"ok\":false,\"error\":" + mj::quote(e) + "}"; }

// True when the request was ours; `code` and `json` are then the response.
inline bool handle_notify_api(const std::string& method, const std::string& path, const std::string& body,
                              NotifyService& notify, LinkService& links, int& code, std::string& json) {
    std::string err;
    if (path == "/api/settings/notifications" && method == "GET") { code = 200; json = notify.settings_json(); return true; }
    if (path == "/api/settings/notifications" && method == "POST") {
        if (notify.apply_settings_json(body, err)) { code = 200; json = "{\"ok\":true,\"settings\":" + notify.settings_json() + "}"; }
        else { code = 400; json = api_error(err); }
        return true;
    }
    if (path == "/api/notify/test" && method == "POST") {
        mj::Value v; std::string title = "WSM test notification", text = "If you can read this, Mac notifications can reach Windows.", bundle;
        if (mj::parse(body, v) && v.is_obj()) { title = v.str("title", title); text = v.str("body", text); bundle = v.str("bundle"); }
        if (!bundle.empty() && !nt::valid_bundle_id(bundle)) bundle.clear();
        if (notify.test_toast(title, text, bundle, err)) { code = 200; json = "{\"ok\":true}"; }
        else { code = 500; json = api_error(err); }
        return true;
    }
    if (path == "/api/settings/links" && method == "GET") { code = 200; json = links.settings_json(); return true; }
    if (path == "/api/settings/links" && method == "POST") {
        if (links.apply_settings_json(body, err)) { code = 200; json = "{\"ok\":true,\"settings\":" + links.settings_json() + "}"; }
        else { code = 400; json = api_error(err); }
        return true;
    }
    if (path == "/api/settings/second-display" && (method == "GET" || method == "POST")) {
        const std::string file = notify.root() + "/runtime/config/second-display.json";
        sd::Settings cur;
        { std::ifstream f(file, std::ios::binary); std::stringstream ss; ss << f.rdbuf(); sd::from_json(ss.str(), sd::Settings{}, cur); }
        if (method == "POST") {
            sd::Settings next;
            if (!sd::from_json(body, cur, next)) { code = 400; json = api_error("bad settings"); return true; }
            std::error_code ec; std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
            std::ofstream(file, std::ios::binary | std::ios::trunc) << sd::to_json(next);
            cur = next;
        }
        code = 200; json = "{\"ok\":true,\"restart_needed\":" + std::string(method == "POST" ? "true" : "false") + ",\"settings\":" + sd::to_json(cur) + "}";
        return true;
    }
    if (path == "/api/open-url" && method == "POST") {
        std::string url = body; bool force_mac = false;
        mj::Value v;
        if (!body.empty() && body[0] == '{' && mj::parse(body, v)) { url = v.str("url"); force_mac = v.boolean("mac", false); }
        auto r = links.open_on_mac(url, force_mac, err);
        if (r == lk::OpenVerdict::Open) { code = 200; json = "{\"ok\":true}"; }
        else { code = r == lk::OpenVerdict::RateLimited ? 429 : r == lk::OpenVerdict::Loop ? 409 : 400; json = api_error(err.empty() ? lk::open_verdict_name(r) : err); }
        return true;
    }
    return false;
}

}  // namespace wsm::runtime
