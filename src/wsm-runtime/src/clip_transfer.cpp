#include "clip_transfer.hpp"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

#include "wsm/window_streamer.hpp"

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {
int64_t epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
fs::path wpath(const std::string& utf8) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring w(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return fs::path(w);
}
bool read_all(const std::string& path, std::string& out) {
    std::ifstream in(wpath(path), std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}
bool write_all(const std::string& path, const std::string& data) {
    std::ofstream out(wpath(path), std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}
void remove_quiet(const std::string& path) { std::error_code ec; fs::remove(wpath(path), ec); }
}  // namespace

ClipTransfer::ClipTransfer(std::string wsm_root, WindowStreamer& streamer, services::ClipboardBridge& clipboard)
    : root_(std::move(wsm_root)), streamer_(streamer), clipboard_(clipboard) {}

ClipTransfer::~ClipTransfer() { stop(); }

void ClipTransfer::start() {
    if (worker_.joinable()) return;
    { std::lock_guard<std::mutex> lk(mu_); stop_ = false; }
    worker_ = std::thread([this] { run(); });
}

void ClipTransfer::stop() {
    { std::lock_guard<std::mutex> lk(mu_); stop_ = true; }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void ClipTransfer::on_mac_offer(const std::string& b64) {
    auto doc = clip::parse_offer(b64);
    if (!doc) { std::fprintf(stderr, "[wsmd] clipboard: offer from the Mac not valid\n"); return; }
    {
        std::lock_guard<std::mutex> lk(mu_);
        mac_offer_ = std::move(*doc);
        mac_tick_ = ++tick_;
        mac_win_seq_ = GetClipboardSequenceNumber();
    }
    cv_.notify_all();
}

void ClipTransfer::on_windows_change(const services::ClipboardBridge::RichClip& c) {
    clip::WinClip w;
    w.has_text = c.has_text;
    w.text = c.text;
    w.html_cf = c.html_cf;
    w.rtf = c.rtf;
    w.png = c.png;
    w.dib = c.dib;
    {
        std::lock_guard<std::mutex> lk(mu_);
        win_change_ = std::move(w);
        win_tick_ = ++tick_;
    }
    cv_.notify_all();
}

bool ClipTransfer::superseded(uint64_t tick) {
    std::lock_guard<std::mutex> lk(mu_);
    return stop_ || tick_ != tick;
}

std::string ClipTransfer::temp_dir() {
    const std::string dir = root_ + "\\runtime\\clip";
    std::error_code ec;
    fs::create_directories(wpath(dir), ec);
    return dir;
}

void ClipTransfer::run() {
    for (;;) {
        std::optional<clip::Doc> offer;
        std::optional<clip::WinClip> change;
        uint32_t win_seq = 0;
        uint64_t tick = 0;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return stop_ || mac_offer_ || win_change_; });
            if (stop_) return;
            if (mac_offer_ && (!win_change_ || mac_tick_ > win_tick_)) {
                offer = std::move(mac_offer_);
                win_seq = mac_win_seq_;
            } else {
                change = std::move(win_change_);
            }
            mac_offer_.reset();
            win_change_.reset();
            tick = tick_;
        }
        if (offer) to_windows(*offer, win_seq, tick);
        if (change) to_mac(*change, tick);
    }
}

void ClipTransfer::to_windows(const clip::Doc& doc, uint32_t win_seq, uint64_t tick) {
    const std::string dir = temp_dir();
    std::vector<std::pair<clip::Type, std::string>> files;
    for (const auto& it : doc.items) {
        const std::string local = dir + "\\" + doc.id + "." + clip::type_name(it.type);
        std::string data;
        const bool ok = streamer_.copy_from_guest(clip::remote_offer_path(doc.id, it.type), local) && read_all(local, data);
        remove_quiet(local);
        if (!ok || data.size() != it.bytes) {
            std::fprintf(stderr, "[wsmd] clipboard: %s from the Mac not copied\n", clip::type_name(it.type));
            return;
        }
        files.emplace_back(it.type, std::move(data));
        if (superseded(tick)) return;                      // something newer was copied meanwhile
    }
    const clip::ToWindows w = clip::windows_formats(files);
    if (!w.any()) return;
    // Copied on Windows since the offer came (and not by WSM's own text path): that copy is newer.
    const DWORD now_seq = GetClipboardSequenceNumber();
    if (now_seq != win_seq && now_seq != clipboard_.own_sequence()) return;
    services::ClipboardBridge::RichClip rc;
    rc.has_text = w.text.has_value();
    if (w.text) rc.text = *w.text;
    rc.html_cf = w.html_cf;
    rc.rtf = w.rtf;
    rc.png = w.png;
    rc.dib = w.dib;
    if (!clipboard_.set_host_rich(rc)) { std::fprintf(stderr, "[wsmd] clipboard: Windows clipboard busy\n"); return; }
    if (w.text) streamer_.note_clipboard_text(*w.text, false);
    guard_.reset();                                            // the same Windows copy may go to the Mac again later
}

void ClipTransfer::to_mac(const clip::WinClip& c, uint64_t tick) {
    if (!streamer_.watching()) return;
    auto plan = clip::plan_to_mac(c, clip::make_id('w', epoch_ms(), ++seq_));
    if (!plan || !guard_.should_send(clip::content_hash(plan->files))) return;
    // One document in flight: what an older copy left is cleared first (the guest drops a document
    // whose files are gone, and the newer one follows).
    const std::string rdir = "~/" + clip::remote_in_dir();
    if (streamer_.quick("mkdir -p " + rdir + " && find " + rdir + " -type f -delete", nullptr, 15000) != 0) {
        guard_.reset();
        return;
    }
    const std::string dir = temp_dir();
    for (const auto& [type, data] : plan->files) {
        const std::string local = dir + "\\" + plan->doc.id + "." + clip::type_name(type);
        const bool ok = write_all(local, data) && streamer_.copy_to_guest(local, clip::remote_in_path(plan->doc.id, type));
        remove_quiet(local);
        if (!ok) {
            std::fprintf(stderr, "[wsmd] clipboard: %s not copied to the Mac\n", clip::type_name(type));
            guard_.reset();
            return;
        }
        if (superseded(tick)) { guard_.reset(); return; }
    }
    if (!streamer_.send_guest_command(clip::clip_command(plan->doc))) { guard_.reset(); return; }
    for (const auto& [type, data] : plan->files)
        if (type == clip::Type::Txt) streamer_.note_clipboard_text(data, true);
}

}  // namespace wsm::runtime
