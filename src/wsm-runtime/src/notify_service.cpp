#include "wsm/notify_service.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace wsm::runtime {

namespace {
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary); std::stringstream ss; ss << f.rdbuf(); return ss.str();
}
bool write_file_atomic(const std::string& p, const std::string& data) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
    const std::string tmp = p + ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return false; f << data; if (!f.good()) return false; }
    std::filesystem::rename(tmp, p, ec);
    return !ec;
}
std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
}  // namespace

// ---------------------------------------------------------------- NotifyService

NotifyService::NotifyService(std::string root, std::string bin_dir) : root_(std::move(root)), bin_dir_(std::move(bin_dir)) {
    nt::Settings loaded;
    if (nt::settings_from_json(read_file(root_ + "\\runtime\\config\\notifications.json"), nt::Settings{}, loaded)) settings_ = loaded;
}

nt::Settings NotifyService::settings() const { std::lock_guard<std::mutex> lk(mu_); return settings_; }
std::string NotifyService::settings_json() const { return nt::settings_to_json(settings()); }

bool NotifyService::apply_settings_json(const std::string& body, std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    nt::Settings next;
    // A bare "on"/"off" body works too, like the other /api/settings/* switches.
    if (body == "on" || body == "off") { next = settings_; next.enabled = body == "on"; }
    else if (!nt::settings_from_json(body, settings_, next)) { err = "bad settings"; return false; }
    if (!write_file_atomic(root_ + "\\runtime\\config\\notifications.json", nt::settings_to_json(next))) { err = "could not save"; return false; }
    if (next.enabled) {                                  // the toast needs its shortcut and the click handler; harmless to repeat
        std::string ignore; register_link_handlers(bin_dir_, ignore);
    }
    settings_ = next;
    return true;
}

std::string NotifyService::icon_for(const nt::Notification& n) const {
    std::error_code ec;
    if (nt::valid_bundle_id(n.bundle)) {
        const std::string installed = root_ + "\\runtime\\apps\\icons\\" + n.bundle + ".png";
        if (std::filesystem::exists(installed, ec)) return installed;
    }
    if (!n.icon_png.empty() && nt::valid_bundle_id(n.bundle)) {
        const std::string cached = root_ + "\\cache\\tmp\\notify-icon-" + n.bundle + ".png";
        if (write_file_atomic(cached, n.icon_png)) return cached;
    }
    return {};
}

nt::Verdict NotifyService::on_line(const std::string& payload) {
    nt::Notification n; std::string err;
    if (!nt::parse_notify_line(payload, n, err)) return nt::Verdict::Duplicate;     // junk: dropped silently, no ack (no id)
    nt::Settings s;
    nt::Verdict v;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = settings_;
        const bool dnd = s.enabled && s.respect_focus_assist && focus_assist_blocks(query_focus_assist());
        v = gate_.decide(s, n, now_ms(), dnd);
    }
    if (nt::is_shown(v)) {
        ToastRequest r;
        auto t = nt::toast_text(s, n);
        r.app = t.app; r.title = t.title; r.line2 = t.line2; r.line3 = t.line3;
        r.click_uri = nt::click_uri(n.bundle);
        r.icon_path = icon_for(n);
        r.tag = n.id;
        r.silent = v == nt::Verdict::ShowSilent;
        if (!show_toast(bin_dir_, r, err)) v = nt::Verdict::Disabled;
    }
    if (ack_ && v != nt::Verdict::Duplicate) ack_(n.id);
    return v;
}

bool NotifyService::test_toast(const std::string& title, const std::string& body, const std::string& bundle, std::string& err) {
    std::string ignore; register_link_handlers(bin_dir_, ignore);
    nt::Notification n; n.bundle = bundle; n.app = bundle.empty() ? "WSM" : bundle;
    ToastRequest r;
    r.app = n.app; r.title = nt::clip(title); r.line2 = nt::clip(body);
    r.click_uri = nt::click_uri(bundle);
    r.icon_path = icon_for(n);
    r.tag = "wsm-test";
    return show_toast(bin_dir_, r, err);
}

// ---------------------------------------------------------------- LinkService

LinkService::LinkService(std::string root, std::string bin_dir) : root_(std::move(root)), bin_dir_(std::move(bin_dir)) {
    lk::LinkSettings loaded;
    if (lk::link_settings_from_json(read_file(root_ + "\\runtime\\config\\link-rules.json"), lk::LinkSettings{}, loaded)) settings_ = loaded;
}

lk::LinkSettings LinkService::settings() const { std::lock_guard<std::mutex> lk(mu_); return settings_; }
std::string LinkService::settings_json() const { return lk::link_settings_to_json(settings()); }

bool LinkService::apply_settings_json(const std::string& body, std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    lk::LinkSettings next;
    if (!lk::link_settings_from_json(body, settings_, next)) { err = "bad settings"; return false; }
    if (!write_file_atomic(root_ + "\\runtime\\config\\link-rules.json", lk::link_settings_to_json(next))) { err = "could not save"; return false; }
    std::string ignore; register_link_handlers(bin_dir_, ignore);
    settings_ = next;
    return true;
}

lk::OpenVerdict LinkService::on_guest_url(const std::string& payload) {
    std::string url;
    if (!lk::parse_url_line(payload, url)) return lk::OpenVerdict::Refused;
    lk::LinkSettings s; lk::ParsedUrl p; lk::OpenVerdict v;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = settings_;
        v = gate_.decide(s, lk::Direction::MacToWindows, url, now_ms(), &p);
    }
    if (v == lk::OpenVerdict::Open) { std::string err; open_url_on_windows(url, err); }
    else if (v == lk::OpenVerdict::Ask) {
        // Never block the guest reader: ask on a worker thread.
        std::thread([this, p, url] {
            std::wstring msg = L"A Mac app wants to open this link in your Windows browser:\n\n" + widen(p.normalized.substr(0, 300)) + L"\n\nOpen it?";
            if (MessageBoxW(nullptr, msg.c_str(), L"WSM - open link from the Mac", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES) {
                { std::lock_guard<std::mutex> lk(mu_); gate_.accepted(lk::Direction::MacToWindows, url, now_ms()); }
                std::string err; open_url_on_windows(url, err);
            }
        }).detach();
    }
    return v;
}

lk::OpenVerdict LinkService::open_on_mac(const std::string& url, bool force_mac, std::string& err) {
    lk::LinkSettings s; lk::ParsedUrl p; lk::OpenVerdict v;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = settings_;
        v = gate_.decide(s, lk::Direction::WindowsToMac, url, now_ms(), &p);
    }
    if (v == lk::OpenVerdict::Refused) { err = "That link isn't allowed (only http, https, mailto and tel)."; return v; }
    if (v != lk::OpenVerdict::Open) { err = std::string("Not opened: ") + lk::open_verdict_name(v); return v; }
    if (!force_mac && lk::route(s, p) == lk::Target::Windows) {
        // The rules say this host belongs on Windows: do that instead of sending it away.
        if (!open_url_on_windows(url, err)) return lk::OpenVerdict::Refused;
        return lk::OpenVerdict::Open;
    }
    if (!send_ || !send_(lk::openurl_command(p.normalized))) { err = "The Mac isn't running."; return lk::OpenVerdict::Refused; }
    return lk::OpenVerdict::Open;
}

}  // namespace wsm::runtime
