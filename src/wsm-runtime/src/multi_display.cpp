#include "wsm/multi_display.hpp"

#include "wsm/guest_display_api.hpp"
#include "wsm/winshot_client.hpp"

#include <algorithm>
#include <chrono>
#include <sstream>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace wsm::runtime {

namespace {
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::vector<canvas::Display> convert(const std::vector<winshot::DisplayInfo>& in) {
    std::vector<canvas::Display> out;
    for (const auto& d : in) {
        canvas::Display x;
        x.id = d.id; x.bounds = {d.x, d.y, d.w, d.h}; x.scale = d.scale; x.main = d.main;
        out.push_back(x);
    }
    return out;
}
std::string abs_events(int ax, int ay) {
    return "M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) + "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" +
           std::to_string(ay) + "}}";
}
}  // namespace

MultiDisplay::MultiDisplay(Deps deps) : deps_(std::move(deps)) {}

MultiDisplay::~MultiDisplay() { stop(); }

void MultiDisplay::set_state(const std::string& s, const std::string& why) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ == s && why_ == why) return;
        state_ = s; why_ = why;
    }
    log("state " + s + (why.empty() ? "" : ": " + why));
}

void MultiDisplay::start(const sd::Settings& settings, const sd::Plan& plan, const DesktopWindow::Options& base) {
    stop();
    settings_ = settings; plan_ = plan; base_ = base;
    started_ms_ = steady_ms();
    running_.store(true);
    set_state("starting");
    thread_ = std::thread(&MultiDisplay::run, this);
}

void MultiDisplay::stop() {
    const bool was = running_.exchange(false);
    { std::lock_guard<std::mutex> lk(wait_mu_); }
    frame_cv_.notify_all();
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (present_.joinable()) present_.join();
    std::vector<std::unique_ptr<Head>> heads;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ready_ = false;
        heads.swap(heads_);
        pointer_.unknown();
    }
    for (auto& h : heads) {                                   // windows first: their threads call back into this object
        if (h->window) h->window->close();
        h->window.reset();
        if (h->source) h->source->stop();
    }
    heads.clear();
    if (plugged_bits_) unplug();
    if (was) set_state("off");
}

bool MultiDisplay::routed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ready_;
}

bool MultiDisplay::route(int head, int ax, int ay, bool urgent) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!ready_ || displays_.size() < 2 || !deps_.queue_events) return false;
    int gx = 0, gy = 0;
    if (!sd::global_point(displays_, head, ax, ay, gx, gy)) return false;
    const auto st = pointer_.to(displays_, gx, gy);
    if (st.display < 0) return false;
    if (st.warp)
        deps_.queue_events("P" + std::to_string(gx) + " " + std::to_string(gy) + " " + std::to_string(st.nudge_x) + " " + std::to_string(st.ay), urgent);
    deps_.queue_events(abs_events(st.ax, st.ay), urgent);
    return true;
}

bool MultiDisplay::warp(int gx, int gy) {
    if (deps_.winshot && deps_.winshot->warp(gx, gy, 250)) { ++warps_; return true; }
    ++warp_fail_;
    std::lock_guard<std::mutex> lk(mu_);
    pointer_.unknown();                                       // the next event tries again
    return false;
}

void MultiDisplay::refresh_displays() {
    if (!deps_.winshot) return;
    const auto now = convert(deps_.winshot->last_displays());
    if (now.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (now != displays_) { displays_ = now; pointer_.unknown(); }
}

bool MultiDisplay::plug(std::string& err) {
    std::string r;
    bool dc = false;
    if (!deps_.qmp || !deps_.qmp(canvas::qom_get_cmd("display-changes"), r)) { err = "QMP did not answer (display-changes)"; return false; }
    if (!canvas::parse_return_bool(r, dc)) { err = "qom-get display-changes: " + r.substr(0, 160); return false; }
    if (!dc) { err = "the Mac's display driver is not up yet (display-changes is false)"; return false; }
    long cur = -1;
    if (!deps_.qmp(canvas::qom_get_cmd("connected"), r) || !canvas::parse_return_int(r, cur) || cur < 0) { err = "qom-get connected: " + r.substr(0, 160); return false; }
    uint32_t mask = static_cast<uint32_t>(cur) | 1u, add = 0;
    for (const auto& h : heads_) { const uint32_t bit = 1u << h->head; if (!(mask & bit)) add |= bit; mask |= bit; }
    if (add == 0) { log("heads were already connected (mask " + std::to_string(cur) + ")"); return true; }
    if (!deps_.qmp(canvas::qom_set_connected_cmd(mask), r) || r.find("\"error\"") != std::string::npos) {
        err = "qom-set connected " + std::to_string(mask) + ": " + r.substr(0, 160);
        return false;
    }
    plugged_bits_ = add;
    log("plugged heads (connected " + std::to_string(cur) + " -> " + std::to_string(mask) + ")");
    return true;
}

void MultiDisplay::unplug() {
    std::string r;
    long cur = -1;
    if (deps_.qmp && deps_.qmp(canvas::qom_get_cmd("connected"), r) && canvas::parse_return_int(r, cur) && cur >= 0) {
        const uint32_t mask = (static_cast<uint32_t>(cur) | 1u) & ~plugged_bits_;
        if (mask != static_cast<uint32_t>(cur) && deps_.qmp(canvas::qom_set_connected_cmd(mask), r) && r.find("\"error\"") == std::string::npos)
            log("unplugged heads (connected " + std::to_string(cur) + " -> " + std::to_string(mask) + ")");
        else if (mask != static_cast<uint32_t>(cur)) log("unplug failed: " + r.substr(0, 160));
    } else {
        log("unplug: QMP did not answer (the heads stay connected until the next VM start)");
    }
    plugged_bits_ = 0;
}

bool MultiDisplay::wait_displays(int timeout_ms, std::string& err) {
    const int64_t until = steady_ms() + timeout_ms;
    while (alive() && steady_ms() < until) {
        std::vector<winshot::DisplayInfo> ds;
        if (deps_.winshot && deps_.winshot->displays(ds, 1500)) {
            const auto cd = convert(ds);
            bool all = sd::display_of_head(cd, 0) >= 0;
            for (const auto& h : heads_) all = all && sd::display_of_head(cd, h->head) >= 0;
            if (all) { std::lock_guard<std::mutex> lk(mu_); displays_ = cd; pointer_.unknown(); return true; }
        }
        for (int i = 0; i < 5 && alive(); ++i) Sleep(100);
    }
    err = "the helper did not report the new displays in time";
    return false;
}

void MultiDisplay::do_arrange() {
    std::vector<canvas::Display> ds;
    { std::lock_guard<std::mutex> lk(mu_); ds = displays_; }
    const int m = canvas::main_index(ds);
    if (m < 0) return;
    if (!deps_.winshot || !deps_.winshot->can_arrange()) {
        arrange_note_ = "the Mac helper cannot arrange displays (no arrange=1): macOS's own arrangement is used";
        log(arrange_note_);
        return;
    }
    const auto rects = sd::rects_of(gd::windows_monitors());
    std::vector<sd::Size> sizes;
    for (const auto& h : heads_) {
        const int i = sd::display_of_head(ds, h->head);
        sizes.push_back(i >= 0 ? sd::Size{ds[static_cast<size_t>(i)].bounds.w, ds[static_cast<size_t>(i)].bounds.h} : h->size);
    }
    const sd::Size main_size{ds[static_cast<size_t>(m)].bounds.w, ds[static_cast<size_t>(m)].bounds.h};
    if (plan_.a.main < 0 || plan_.a.main >= static_cast<int>(rects.size())) return;
    for (int mon : plan_.a.monitors) if (mon < 0 || mon >= static_cast<int>(rects.size())) return;
    // `sizes` follows heads_ (extra 0, 1, ...), which is the order Assignment.monitors has.
    const auto placed = sd::arrange(rects, plan_.a, main_size, sizes);
    std::vector<winshot::ArrangeItem> items;
    std::string text;
    for (const auto& p : placed) {
        const int i = sd::display_of_head(ds, p.head);
        if (i < 0) continue;
        items.push_back({ds[static_cast<size_t>(i)].id, p.x, p.y});
        text += " head" + std::to_string(p.head) + "@" + std::to_string(p.x) + "," + std::to_string(p.y);
    }
    std::string why;
    if (!deps_.winshot->arrange(items, &why, 5000)) { arrange_note_ = "ARRANGE failed (" + why + "): macOS's own arrangement is used"; log(arrange_note_); return; }
    log("arranged:" + text);
    // The helper reports the change by itself; give it a moment, then read it.
    const int64_t until = steady_ms() + 3000;
    while (alive() && steady_ms() < until) {
        refresh_displays();
        std::lock_guard<std::mutex> lk(mu_);
        bool same = true;
        for (const auto& p : placed) {
            const int i = sd::display_of_head(displays_, p.head);
            same = same && i >= 0 && displays_[static_cast<size_t>(i)].bounds.x == p.x && displays_[static_cast<size_t>(i)].bounds.y == p.y;
        }
        if (same) { arranged_ = true; return; }
        Sleep(150);
    }
    arrange_note_ = "macOS did not take the arrangement as asked";
    log(arrange_note_);
}

std::string MultiDisplay::dump_path(int head) const {
    const std::string& p = deps_.ppm_path;
    return p.substr(0, p.size() > 4 ? p.size() - 4 : 0) + "_h" + std::to_string(head) + ".ppm";
}

void MultiDisplay::run() {
    // 1. Head 1 (the canvas) toggles the same `connected` property: let it finish its unplug first (Desktop mode tears it down).
    for (int i = 0; i < 80 && alive() && deps_.canvas_plugged && deps_.canvas_plugged(); ++i) Sleep(100);
    if (!alive()) return;

    for (size_t i = 0; i < plan_.a.monitors.size(); ++i) {
        auto h = std::make_unique<Head>();
        h->head = sd::head_of_extra(static_cast<int>(i));
        h->monitor = plan_.a.monitors[i];
        h->size = i < plan_.sizes.size() ? plan_.sizes[i] : sd::Size{};
        std::lock_guard<std::mutex> lk(mu_);
        heads_.push_back(std::move(h));
    }
    if (heads_.empty()) { set_state("idle", "no extra Windows monitor to show an extra display on"); return; }

    // 2. Plug, wait for the helper to see the displays, arrange them.
    set_state("plugging");
    std::string err;
    if (!plug(err)) { set_state("failed", err); return; }
    set_state("waiting-displays");
    // A failure after plug() takes the heads out again: else macOS keeps displays nobody sees (windows and menus can open
    // there) until Desktop mode closes. No window exists yet on these paths.
    if (!wait_displays(12000, err)) { set_state("failed", err); unplug(); return; }
    set_state("arranging");
    do_arrange();
    if (!alive()) return;

    // 3. Frame sources: VNC when the VM was started with the servers, else QMP screendumps of that head (about 10 fps).
    set_state("waiting-frames");
    auto kick = [this] { frame_ready_.store(true); frame_cv_.notify_all(); if (deps_.kick) deps_.kick(); };
    for (auto& h : heads_) {
        const bool vnc = canvas_vnc_listening(sd::vnc_port(h->head));
        auto src = vnc ? make_vnc_source(sd::vnc_port(h->head), kick) : make_screendump_source(deps_.cap_qmp, dump_path(h->head), h->head, kick);
        { std::lock_guard<std::mutex> lk(mu_); h->kind = vnc ? "vnc" : "screendump"; h->source = std::move(src); }
        h->source->want(true);
        h->source->start();
        log("head " + std::to_string(h->head) + ": frame source " + h->kind + (vnc ? "" : " (the VM was started without the VNC server for this head; restart macOS)") +
            ", Windows monitor " + std::to_string(h->monitor));
    }
    for (auto& h : heads_) {
        int w = 0, ht = 0;
        for (int i = 0; i < 100 && alive() && !h->source->frame_size(w, ht); ++i) Sleep(100);
        if (w <= 0 && std::string(h->kind) == "vnc" && alive()) {   // a VNC server that does not answer: the dump path
            log("head " + std::to_string(h->head) + ": no VNC frame in 10 s, using screendumps");
            h->source->stop();
            auto dump = make_screendump_source(deps_.cap_qmp, dump_path(h->head), h->head, kick);
            { std::lock_guard<std::mutex> lk(mu_); h->kind = "screendump"; h->source = std::move(dump); }
            h->source->want(true);
            h->source->start();
            for (int i = 0; i < 60 && alive() && !h->source->frame_size(w, ht); ++i) Sleep(100);
        }
        if (w <= 0) { if (alive()) { set_state("failed", "no frame from head " + std::to_string(h->head)); unplug(); } return; }
        log("head " + std::to_string(h->head) + ": first frame " + std::to_string(w) + "x" + std::to_string(ht));
    }
    if (!alive()) return;

    // 4. One borderless window per extra display, on its monitor.
    for (auto& h : heads_) {
        DesktopWindow::Callbacks cb = deps_.shared;
        const int head = h->head;
        cb.on_pointer_move = [this, head](int ax, int ay) { route(head, ax, ay, false); };
        cb.on_button = [this, head](int b, bool down, int ax, int ay) {
            route(head, ax, ay);
            if (deps_.button) deps_.button(b, down);
        };
        cb.on_log = [this, head](const std::string& t) { log("window head " + std::to_string(head) + ": " + t); };
        cb.on_open_settings = nullptr;
        auto win = std::make_unique<DesktopWindow>(cb);
        DesktopWindow::Options o = base_;
        o.monitor = h->monitor;
        o.span = false; o.span_monitors.clear();
        o.show_toolbar = false; o.show_indicator = false; o.exclusive = false;
        o.title = L"macOS " + std::to_wstring(head);
        std::string werr;
        if (!win->open(o, werr)) { set_state("failed", "window for head " + std::to_string(head) + ": " + werr); return; }
        std::lock_guard<std::mutex> lk(mu_);
        h->window = std::move(win);
    }
    present_ = std::thread(&MultiDisplay::present_loop, this);
    refresh_displays();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ready_ = true;
    }
    set_state("ready");

    // 5. Supervise: the helper's DISPLAYS reports keep the pointer map current; losing a head is reported, never waited on.
    bool lost_logged = false;
    while (alive()) {
        {
            std::unique_lock<std::mutex> lk(wait_mu_);
            frame_cv_.wait_for(lk, std::chrono::milliseconds(300), [this] { return !alive(); });
        }
        refresh_displays();
        std::lock_guard<std::mutex> lk(mu_);
        bool all = sd::display_of_head(displays_, 0) >= 0;
        for (const auto& h : heads_) all = all && sd::display_of_head(displays_, h->head) >= 0;
        if (!all && !lost_logged) { lost_logged = true; log("a head disappeared from the Mac's display list"); }
        if (all) lost_logged = false;
    }
}

void MultiDisplay::present_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    std::vector<uint8_t> scratch;
    while (alive()) {
        {
            std::unique_lock<std::mutex> lk(wait_mu_);
            frame_cv_.wait_for(lk, std::chrono::milliseconds(250), [this] { return !alive() || frame_ready_.load(); });
            frame_ready_.store(false);
        }
        if (!alive()) break;
        for (auto& h : heads_) {
            if (!h->source || !h->window) continue;
            h->source->read([&](const CanvasFrameSource::View& v) {
                if (!v.px || v.w <= 0 || v.h <= 0) return;
                const bool full = v.w != h->src_w || v.h != h->src_h;
                if (v.bpp == 4) {
                    canvas::Rect d = full ? canvas::Rect{0, 0, v.w, v.h} : v.dirty;
                    const int x0 = std::max(d.x, 0), y0 = std::max(d.y, 0), x1 = std::min(d.right(), v.w), y1 = std::min(d.bottom(), v.h);
                    if (x1 <= x0 || y1 <= y0) return;
                    if (h->window->upload(v.px, v.w, v.h, static_cast<size_t>(v.w) * 4, x0, y0, x1 - x0, y1 - y0)) { h->src_w = v.w; h->src_h = v.h; ++h->frames_shown; }
                } else {                                                   // screendump: RGB -> BGRX, the whole frame
                    if (!full && v.dirty.empty()) return;
                    scratch.resize(static_cast<size_t>(v.w) * v.h * 4);
                    for (size_t i = 0, n = static_cast<size_t>(v.w) * v.h; i < n; ++i) {
                        scratch[i * 4] = v.px[i * 3 + 2]; scratch[i * 4 + 1] = v.px[i * 3 + 1]; scratch[i * 4 + 2] = v.px[i * 3]; scratch[i * 4 + 3] = 255;
                    }
                    if (h->window->upload(scratch.data(), v.w, v.h, static_cast<size_t>(v.w) * 4, 0, 0, v.w, v.h)) { h->src_w = v.w; h->src_h = v.h; ++h->frames_shown; }
                }
            });
        }
    }
}

std::string MultiDisplay::state_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "{\"state\":\"" << state_ << "\",\"why\":\"" << mj::quote(why_).substr(1, mj::quote(why_).size() - 2) << "\",\"ready\":" << (ready_ ? "true" : "false")
      << ",\"arranged\":" << (arranged_ ? "true" : "false") << ",\"note\":\"" << mj::quote(arrange_note_).substr(1, mj::quote(arrange_note_).size() - 2)
      << "\",\"warps\":" << warps_.load() << ",\"warp_failures\":" << warp_fail_.load() << ",\"heads\":[";
    bool first = true;
    for (const auto& h : heads_) {
        int w = 0, ht = 0;
        if (h->source) h->source->frame_size(w, ht);
        const int di = sd::display_of_head(displays_, h->head);
        o << (first ? "" : ",") << "{\"head\":" << h->head << ",\"monitor\":" << h->monitor << ",\"source\":\"" << h->kind << "\",\"frames\":"
          << (h->source ? h->source->frames() : 0) << ",\"shown\":" << h->frames_shown << ",\"frame\":\"" << w << "x" << ht << "\"";
        if (di >= 0) {
            const auto& b = displays_[static_cast<size_t>(di)].bounds;
            o << ",\"display\":{\"id\":" << displays_[static_cast<size_t>(di)].id << ",\"x\":" << b.x << ",\"y\":" << b.y << ",\"w\":" << b.w << ",\"h\":" << b.h << "}";
        }
        o << "}";
        first = false;
    }
    o << "]}";
    return o.str();
}

}  // namespace wsm::runtime
