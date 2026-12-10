#pragma once
// Where each Windows window sits relative to its Mac window (host = runtime + offset), per window.
// Pure (no OS calls), tested in tests/wsm_window_offsets_tests.cpp.
//
// The offset used to be per app: moving one Safari window on Windows changed it for all of them, and
// the others jumped the next time anything about them changed. Now every window keeps its own:
//   - a new window takes its owner's offset (a sheet lines up with its window), else the app's
//   - the app's offset is the one of its window last moved or focused on Windows: menus and popovers,
//     which belong to whatever window the user is working in, use it
//   - moving a window changes its own offset (and the app's); its owned windows are given the same one
//     by the caller, so they move with it
#include <cstdint>
#include <map>
#include <optional>
#include <utility>

namespace wsm::runtime::offsets {

using Off = std::pair<int, int>;

class Book {
public:
    // The offset of a window. `own`: an app window (it keeps an offset of its own); otherwise (menus,
    // popovers) the app's. A window without one adopts its owner's, else the app's. nullopt: nothing
    // known yet for the app (its first window: the caller places it and calls set_app).
    std::optional<Off> get(uint32_t wid, uint32_t pid, uint32_t owner, bool own) {
        if (own) {
            if (auto it = wins_.find(wid); it != wins_.end()) return it->second.off;
            if (owner) if (auto o = wins_.find(owner); o != wins_.end()) return adopt(wid, pid, o->second.off);
        }
        auto a = apps_.find(pid);
        if (a == apps_.end()) return std::nullopt;
        return own ? adopt(wid, pid, a->second) : a->second;
    }
    // The window was moved (or placed) on Windows: its own offset, and the app's.
    void set(uint32_t wid, uint32_t pid, Off o, bool own) {
        if (own) wins_[wid] = {pid, o};
        apps_[pid] = o;
    }
    // The app's offset only (its first window, before it has one of its own).
    void set_app(uint32_t pid, Off o) { apps_[pid] = o; }
    // The user works in this window now: the app's menus open where it is.
    void focus(uint32_t wid) {
        if (auto it = wins_.find(wid); it != wins_.end()) apps_[it->second.pid] = it->second.off;
    }
    // WSM moved the Mac window itself by (dx, dy) (the canvas display, docs/canvas-display.md): its Windows window
    // stays where it is, so its offset moves the other way. The app's offset follows only when it was this window's.
    // False: the window has no offset of its own (nothing changed).
    bool shift(uint32_t wid, int dx, int dy) {
        auto it = wins_.find(wid);
        if (it == wins_.end()) return false;
        const Off old = it->second.off;
        it->second.off = {old.first - dx, old.second - dy};
        if (auto a = apps_.find(it->second.pid); a != apps_.end() && a->second == old) a->second = it->second.off;
        return true;
    }
    void forget(uint32_t wid) { wins_.erase(wid); }
    void forget_app(uint32_t pid) {
        apps_.erase(pid);
        for (auto it = wins_.begin(); it != wins_.end();) it = it->second.pid == pid ? wins_.erase(it) : std::next(it);
    }
    std::optional<Off> app(uint32_t pid) const {
        auto a = apps_.find(pid);
        return a == apps_.end() ? std::nullopt : std::optional<Off>(a->second);
    }
    size_t windows() const { return wins_.size(); }

private:
    struct Entry { uint32_t pid = 0; Off off; };
    Off adopt(uint32_t wid, uint32_t pid, Off o) { wins_[wid] = {pid, o}; return o; }
    std::map<uint32_t, Entry> wins_;
    std::map<uint32_t, Off> apps_;
};

} // namespace wsm::runtime::offsets
