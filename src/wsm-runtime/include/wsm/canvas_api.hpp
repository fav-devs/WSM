#pragma once
// GET|POST /api/settings/canvas-display (docs/canvas-display.md). Portable (std only); tested in wsm_canvas_tests.
//   GET  -> {"ok":true,"settings":{mode,source,gap},"restart_needed":bool,"vnc_head1":bool,"state":{...}|null}
//   POST {"mode":"off|auto|on","source":"auto|vnc|screendump","gap":48} (any subset; "mode" also true/false)
// The window streamer reads the file every 2 s, so mode/gap/source take effect without a restart; only the VNC server
// for head 1 (the fast frame source) needs the VM started again: restart_needed says so (auto uses screendumps meanwhile).
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>

#include "wsm/canvas_state.hpp"

namespace wsm::runtime::canvas {

inline std::string settings_path(const std::string& root) { return root + "/runtime/config/canvas-display.json"; }

inline Settings load_settings(const std::string& root) {
    Settings s;
    std::ifstream f(settings_path(root), std::ios::binary);
    if (!f) return s;
    std::stringstream ss;
    ss << f.rdbuf();
    Settings parsed;
    if (from_json(ss.str(), Settings{}, parsed)) s = parsed;
    return s;
}

// True when the request was this endpoint's; `code` and `json` are then the response.
// vnc_listening: whether 127.0.0.1:5916 answers (the running VM has the head-1 VNC server).
// state_json: the streamer's canvas state ("null" when there is none).
inline bool handle_api(const std::string& method, const std::string& path, const std::string& body, const std::string& root,
                       const std::function<bool()>& vnc_listening, const std::function<std::string()>& state_json, int& code,
                       std::string& json) {
    if (path != "/api/settings/canvas-display") return false;
    if (method != "GET" && method != "POST") {
        code = 405;
        json = "{\"ok\":false,\"error\":\"GET or POST\"}";
        return true;
    }
    Settings cur = load_settings(root);
    if (method == "POST") {
        Settings next;
        if (!from_json(body, cur, next)) {
            code = 400;
            json = "{\"ok\":false,\"error\":\"bad settings: mode off|auto|on, source auto|vnc|screendump, gap 8-200\"}";
            return true;
        }
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(settings_path(root)).parent_path(), ec);
        std::ofstream f(settings_path(root), std::ios::binary | std::ios::trunc);
        f << to_json(next);
        if (!f) {
            code = 500;
            json = "{\"ok\":false,\"error\":\"could not write the settings file\"}";
            return true;
        }
        cur = next;
    }
    const bool vnc = !extra_args(cur).empty() && vnc_listening && vnc_listening();
    const bool restart = !extra_args(cur).empty() && !vnc;
    const std::string state = state_json ? state_json() : std::string("null");
    code = 200;
    json = "{\"ok\":true,\"settings\":" + to_json(cur) + ",\"restart_needed\":" + (restart ? "true" : "false") +
           ",\"vnc_head1\":" + (vnc ? "true" : "false") + ",\"state\":" + (state.empty() ? "null" : state) + "}";
    return true;
}

}  // namespace wsm::runtime::canvas
