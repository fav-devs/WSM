#pragma once
// Windows side of Mac notifications and link handoff (docs/notifications.md, docs/link-handoff.md).
// The decisions live in notify_rules.hpp / link_rules.hpp (pure, tested); this file does the OS work:
// settings files, toast notifications, the Windows default browser, protocol handlers.
#include <functional>
#include <mutex>
#include <string>

#include "wsm/link_rules.hpp"
#include "wsm/notify_rules.hpp"

namespace wsm::runtime {

// ---- OS helpers (notify_os.cpp)

// -1 unknown, 0 off, 1 priority only, 2 alarms only (Windows Focus Assist / Do Not Disturb).
int query_focus_assist();
inline bool focus_assist_blocks(int state) { return state > 0; }

struct ToastRequest {
    std::string app, title, line2, line3;
    std::string click_uri;        // activates when the toast is clicked, e.g. wsm-app:com.apple.Safari
    std::string icon_path;        // PNG/JPG on disk, optional
    std::string tag;              // replaces an earlier toast with the same tag
    bool silent = false;
};
// Creates the Start menu shortcut with the toast AUMID on first use. `bin_dir` holds WsmManager.exe etc.
bool show_toast(const std::string& bin_dir, const ToastRequest& r, std::string& err);

// HKCU only; never touches the default browser. wsm-app: (toast click), wsm-open: (open on the Mac),
// and an "Open in macOS" verb for .url shortcuts.
bool register_link_handlers(const std::string& bin_dir, std::string& err);
void unregister_link_handlers();

// ShellExecute of an already validated http/https/mailto/tel URL in the Windows default handler.
bool open_url_on_windows(const std::string& url, std::string& err);

// ---- NotifyService

class NotifyService {
public:
    // root = %LOCALAPPDATA%\Programs\WSM (settings under runtime\config), bin_dir = where wsm.exe lives.
    NotifyService(std::string root, std::string bin_dir);
    // Called for every notification the host is finished with (shown or dropped): sends NOTIFY_ACK <id>.
    void set_ack(std::function<void(const std::string& id)> f) { ack_ = std::move(f); }

    const std::string& root() const { return root_; }
    nt::Settings settings() const;
    std::string settings_json() const;
    bool apply_settings_json(const std::string& body, std::string& err);   // POST /api/settings/notifications

    // `payload` = text after "N ". Never throws.
    nt::Verdict on_line(const std::string& payload);
    // For `wsm notify --test` and POST /api/notify/test: bypasses the enabled switch and the mute list, not the toast.
    bool test_toast(const std::string& title, const std::string& body, const std::string& bundle, std::string& err);

private:
    std::string icon_for(const nt::Notification& n) const;
    mutable std::mutex mu_;
    std::string root_, bin_dir_;
    nt::Settings settings_;
    nt::Gate gate_;
    std::function<void(const std::string&)> ack_;
};

// ---- LinkService

class LinkService {
public:
    LinkService(std::string root, std::string bin_dir);
    // How a command reaches the guest ("OPENURL <b64>"): set by the daemon (WindowStreamer::send_guest_command).
    void set_send_to_guest(std::function<bool(const std::string& line)> f) { send_ = std::move(f); }

    lk::LinkSettings settings() const;
    std::string settings_json() const;
    bool apply_settings_json(const std::string& body, std::string& err);   // POST /api/settings/links

    // `payload` = text after "U ". Opens in the Windows default browser when the rules allow.
    lk::OpenVerdict on_guest_url(const std::string& payload);
    // POST /api/open-url and `wsm open-url`: a Windows link the user wants on the Mac. Routed by the rules
    // unless `force_mac` (an explicit "Open in macOS" request).
    lk::OpenVerdict open_on_mac(const std::string& url, bool force_mac, std::string& err);

private:
    mutable std::mutex mu_;
    std::string root_, bin_dir_;
    lk::LinkSettings settings_;
    lk::OpenGate gate_;
    std::function<bool(const std::string&)> send_;
};

}  // namespace wsm::runtime
