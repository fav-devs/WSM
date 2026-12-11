#pragma once
// GET|POST /api/settings/second-display (docs/multi-display.md). Portable (std only); tested in wsm_second_display_tests.
//   GET  -> {"ok":true,"settings":{mode,count,main_monitor,displays:[{monitor,width,height}x2]},"restart_needed":bool,
//            "vnc":{"head2":bool,"head3":bool},"monitors":[{x,y,width,height,scale,primary}],
//            "plan":{"main":N,"monitors":[N,..],"sizes":["WxH",..]},"state":{...}|null}
//   POST any subset of the settings (mode off|auto|on, count 1..2, main_monitor, displays[]); answers like GET.
// The setting is read at Desktop-mode open, but the VNC servers of heads 2 and 3 and the heads' sizes exist only from the next
// VM start: restart_needed says so (the settings file is rewritten into vm.toml's extra args by RuntimeHost::apply_profile).
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "wsm/second_display.hpp"

namespace wsm::runtime::sd {

inline std::string settings_path(const std::string& root) { return root + "/runtime/config/second-display.json"; }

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

inline std::vector<Rect> rects_of(const std::vector<gd::Monitor>& m) {
    std::vector<Rect> r;
    for (const auto& x : m) r.push_back({x.x, x.y, x.width, x.height, x.primary});
    return r;
}

// The plan the settings give on these monitors: head 0's monitor, each extra display's monitor and its size.
struct Plan { Assignment a; std::vector<Size> sizes; };
inline Plan plan_for(const Settings& s, const std::vector<gd::Monitor>& mons, int opened_on, Size head0) {
    Plan p;
    p.a = assign(rects_of(mons), opened_on, s);
    for (size_t i = 0; i < p.a.monitors.size(); ++i) p.sizes.push_back(size_for(s, static_cast<int>(i), p.a.monitors[i], mons, head0));
    return p;
}

inline bool handle_api(const std::string& method, const std::string& path, const std::string& body, const std::string& root,
                       const std::function<bool(int port)>& listening, const std::function<std::vector<gd::Monitor>()>& monitors,
                       const std::function<std::string()>& state_json, int& code, std::string& json) {
    if (path != "/api/settings/second-display") return false;
    if (method != "GET" && method != "POST") { code = 405; json = "{\"ok\":false,\"error\":\"GET or POST\"}"; return true; }
    Settings cur = load_settings(root);
    if (method == "POST") {
        Settings next;
        std::string err;
        if (!from_json(body, cur, next, &err)) { code = 400; json = "{\"ok\":false,\"error\":\"" + err + "\"}"; return true; }
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(settings_path(root)).parent_path(), ec);
        std::ofstream f(settings_path(root), std::ios::binary | std::ios::trunc);
        f << to_json(next);
        if (!f) { code = 500; json = "{\"ok\":false,\"error\":\"could not write the settings file\"}"; return true; }
        cur = next;
    }
    const bool l2 = listening && listening(vnc_port(2)), l3 = listening && listening(vnc_port(3));
    const int want = cur.enabled() ? std::clamp(cur.count, 1, kMaxExtra) : 0;
    const bool restart = (want >= 1 && !l2) || (want >= 2 && !l3);
    const std::vector<gd::Monitor> mons = monitors ? monitors() : std::vector<gd::Monitor>{};
    const Plan p = plan_for(cur, mons, -1, {gd::kDeviceW, gd::kDeviceH});
    std::string j = "{\"ok\":true,\"settings\":" + to_json(cur) + ",\"restart_needed\":" + (restart ? "true" : "false") +
                    ",\"vnc\":{\"head2\":" + (l2 ? "true" : "false") + ",\"head3\":" + (l3 ? "true" : "false") + "},\"monitors\":[";
    for (size_t i = 0; i < mons.size(); ++i) {
        char b[160];
        std::snprintf(b, sizeof b, "%s{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"scale\":%.2f,\"primary\":%s}", i ? "," : "", mons[i].x, mons[i].y,
                      mons[i].width, mons[i].height, mons[i].scale, mons[i].primary ? "true" : "false");
        j += b;
    }
    j += "],\"plan\":{\"main\":" + std::to_string(p.a.main) + ",\"monitors\":[";
    for (size_t i = 0; i < p.a.monitors.size(); ++i) j += (i ? "," : "") + std::to_string(p.a.monitors[i]);
    j += "],\"sizes\":[";
    for (size_t i = 0; i < p.sizes.size(); ++i) j += std::string(i ? "," : "") + "\"" + std::to_string(p.sizes[i].w) + "x" + std::to_string(p.sizes[i].h) + "\"";
    const std::string state = state_json ? state_json() : std::string("null");
    j += "]},\"state\":" + (state.empty() ? std::string("null") : state) + "}";
    code = 200;
    json = j;
    return true;
}

}  // namespace wsm::runtime::sd
