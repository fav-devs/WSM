#include "drag_out.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <system_error>
#include <thread>

#include "wsm/window_streamer.hpp"

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
// Drag folders older than an hour: Explorer may still be copying out of a recent one.
void sweep(const fs::path& dir) {
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const auto t = fs::last_write_time(it->path(), e2);
        if (!e2 && now - t > std::chrono::hours(1)) fs::remove_all(it->path(), e2);
    }
}

struct Job {
    std::mutex m;
    std::condition_variable cv;
    int state = 0;   // 0 copying, 1 done, -1 failed
    void finish(bool ok) {
        { std::lock_guard<std::mutex> lk(m); state = ok ? 1 : -1; }
        cv.notify_all();
    }
};
}  // namespace

DragOut::DragOut(std::string wsm_root, WindowStreamer& streamer, Input input, DrivesFn drives)
    : root_(std::move(wsm_root)), streamer_(streamer), input_(std::move(input)), drives_(std::move(drives)) {}

void DragOut::on_offer(const std::string& b64) {
    auto o = macdrag::parse_offer(b64, steady_ms());
    if (!o) { std::fprintf(stderr, "[wsmd] drag: offer from the Mac not valid\n"); return; }
    std::lock_guard<std::mutex> lk(mu_);
    gate_.on_offer(std::move(*o));
}

void DragOut::on_mouse_button(const proto::InputMouseButtonEvent& ev) {
    if (ev.button != 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (ev.pressed) { gate_.on_press(steady_ms()); press_ = ev; }
    else gate_.on_release();
}

std::optional<compositor::OutgoingDrag> DragOut::on_leave(uint64_t window_id) {
    std::optional<macdrag::Offer> offer;
    proto::InputMouseButtonEvent press{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        offer = gate_.on_leave(steady_ms());
        press = press_;
    }
    if (!offer) return std::nullopt;
    const macdrag::Plan plan = macdrag::plan(*offer, "/Users/wsm/Windows", drives_ ? drives_() : std::vector<std::string>{});
    if (plan.empty()) return std::nullopt;   // only Mac folders: the drag stays in macOS

    // The Mac lets go of its drag: Esc cancels it (the icon slides back), then the button comes up.
    proto::InputKeyEvent esc{};
    esc.window_id = window_id;
    esc.vk_code = VK_ESCAPE;
    esc.mac_keycode = 53;   // kVK_Escape
    esc.pressed = 1;
    if (input_.key) { input_.key(esc); esc.pressed = 0; input_.key(esc); }
    press.pressed = 0;
    if (input_.button) input_.button(press);

    compositor::OutgoingDrag d;
    for (const auto& w : plan.direct) d.paths.push_back(wide(w));
    if (!plan.copies.empty()) {
        const fs::path base = fs::path(wide(root_)) / L"runtime" / L"drag";
        std::error_code ec;
        fs::create_directories(base, ec);
        sweep(base);
        const fs::path dir = base / wide(plan.id);
        fs::create_directories(dir, ec);
        for (const auto& c : plan.copies) d.paths.push_back((dir / wide(c.name)).wstring());
        auto job = std::make_shared<Job>();
        std::thread([this, plan, dir, job] {
            bool ok = streamer_.quick(macdrag::stage_command(plan), nullptr, 10 * 60 * 1000) == 0;
            for (const auto& c : plan.copies) {
                if (!ok) break;
                // A partial file never carries the final name: copied to .part, then renamed.
                const fs::path part = dir / (wide(c.name) + L".part"), fin = dir / wide(c.name);
                const int n = WideCharToMultiByte(CP_UTF8, 0, part.c_str(), -1, nullptr, 0, nullptr, nullptr);
                std::string local(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
                if (n > 0) WideCharToMultiByte(CP_UTF8, 0, part.c_str(), -1, local.data(), n, nullptr, nullptr);
                std::error_code e;
                ok = streamer_.copy_from_guest(c.staged, local);
                if (ok) { fs::rename(part, fin, e); ok = !e; }
                if (!ok) { fs::remove(part, e); std::fprintf(stderr, "[wsmd] drag: a file was not copied from the Mac\n"); }
            }
            streamer_.quick(macdrag::unstage_command(plan), nullptr, 60000);
            job->finish(ok);
        }).detach();
        d.wait_ready = [job] {
            std::unique_lock<std::mutex> lk(job->m);
            job->cv.wait_for(lk, std::chrono::minutes(10), [&] { return job->state != 0; });
            return job->state == 1;
        };
    }
    d.done = [this](bool) {
        std::lock_guard<std::mutex> lk(mu_);
        gate_.on_release();   // the button went up inside DoDragDrop: no WM_LBUTTONUP reaches the window
    };
    if (plan.skipped) std::fprintf(stderr, "[wsmd] drag: %zu item(s) left out (Mac folders or over 1 GiB)\n", plan.skipped);
    return d;
}

}  // namespace wsm::runtime
