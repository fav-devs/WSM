#pragma once
// Pure logic for keeping a Mac window and the Windows window that shows it the same size.
// No Win32 and no I/O in here (unit tested by wsm_window_sync_tests); window_streamer.cpp
// (Mac side, pointer edge drags) and compositor.cpp (Windows side) feed it measurements.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <optional>

namespace wsm::sync {

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
};

// Size range the Mac app accepts. Learned: when an edge drag makes no progress the window sits
// at a limit (the app's minimum or maximum size, or the screen's edge).
struct SizeLimits {
    int min_w = 0, min_h = 0;
    int max_w = INT_MAX, max_h = INT_MAX;
    bool any() const { return min_w > 0 || min_h > 0 || max_w != INT_MAX || max_h != INT_MAX; }
    int clamp_w(int w) const { return std::clamp(w, min_w, std::max(min_w, max_w)); }
    int clamp_h(int h) const { return std::clamp(h, min_h, std::max(min_h, max_h)); }
};

// Reconcile a size asked for (the Windows client size, in runtime points) with what the Mac app
// accepts, and the screen it has to fit on (`screen_w` x `screen_h` below the menu bar).
inline void reconcile_size(int want_w, int want_h, const SizeLimits& lim, int screen_w, int screen_h, int& out_w, int& out_h) {
    out_w = lim.clamp_w(std::min(want_w, screen_w > 0 ? screen_w : want_w));
    out_h = lim.clamp_h(std::min(want_h, screen_h > 0 ? screen_h : want_h));
}

// True when the Mac window is as close to `want` as it can be (or the difference is noise).
inline bool sizes_match(int aw, int ah, int bw, int bh, int tol = 3) {
    return std::abs(aw - bw) <= tol && std::abs(ah - bh) <= tol;
}

enum class Edge { Left, Top, Right, Bottom };

struct EdgeMove {
    Edge edge = Edge::Right;
    int from = 0;   // where the edge is now (guest x for Left/Right, y for Top/Bottom)
    int to = 0;     // where it should be
};

// Closed-loop correction of a window frame by dragging one edge at a time. Called again after
// every drag with the frame measured afterwards, so wrong or partial drags (animation, a
// stolen press, macOS' own snapping) are simply corrected by the next round.
class EdgePlanner {
public:
    explicit EdgePlanner(Rect target, int tol = 2, int max_rounds = 10) : target_(target), tol_(tol), max_rounds_(max_rounds) {}

    // Next drag, or nothing when the frame matches or no edge can make progress.
    std::optional<EdgeMove> next(const Rect& cur) {
        if (rounds_ >= max_rounds_) return std::nullopt;
        // A drag that was planned last time must have moved its edge; otherwise the edge is stuck.
        if (pending_) {
            const int now = edge_pos(cur, pending_->edge), was = pending_->from;
            const int goal = pending_->to;
            if (std::abs(now - goal) > std::abs(was - goal) - 2) {   // closer by less than 2 px
                if (++stuck_[idx(pending_->edge)] >= 2) blocked_[idx(pending_->edge)] = true;
            } else stuck_[idx(pending_->edge)] = 0;
            pending_.reset();
        }
        struct Cand { Edge e; int cur, goal; bool grow; };
        const Cand cands[] = {
            {Edge::Left,   cur.x,       target_.x,       target_.x < cur.x},
            {Edge::Top,    cur.y,       target_.y,       target_.y < cur.y},
            {Edge::Right,  cur.right(), target_.right(), target_.right() > cur.right()},
            {Edge::Bottom, cur.bottom(), target_.bottom(), target_.bottom() > cur.bottom()},
        };
        // Edges that grow the window first (the app's minimum size is never hit on the way),
        // then the ones that shrink it.
        for (int pass = 0; pass < 2; ++pass)
            for (const auto& c : cands) {
                if (c.grow != (pass == 0) || blocked_[idx(c.e)] || std::abs(c.cur - c.goal) <= tol_) continue;
                pending_ = EdgeMove{c.e, c.cur, c.goal};
                ++rounds_;
                return pending_;
            }
        return std::nullopt;
    }

    // After next() returned nothing: which dimension ended short because an edge was stuck.
    bool blocked(Edge e) const { return blocked_[idx(e)]; }
    // Learned limit for the final frame: the window could not be made smaller / larger than this.
    void learn_limits(const Rect& final_frame, SizeLimits& lim) const {
        const bool w_short = blocked_[idx(Edge::Left)] || blocked_[idx(Edge::Right)];
        const bool h_short = blocked_[idx(Edge::Top)] || blocked_[idx(Edge::Bottom)];
        if (w_short && final_frame.w != target_.w) (final_frame.w > target_.w ? lim.min_w : lim.max_w) = final_frame.w;
        if (h_short && final_frame.h != target_.h) (final_frame.h > target_.h ? lim.min_h : lim.max_h) = final_frame.h;
    }
    int rounds() const { return rounds_; }

private:
    static int idx(Edge e) { return static_cast<int>(e); }
    static int edge_pos(const Rect& r, Edge e) {
        switch (e) { case Edge::Left: return r.x; case Edge::Top: return r.y; case Edge::Right: return r.right(); default: return r.bottom(); }
    }
    Rect target_;
    int tol_, max_rounds_, rounds_ = 0;
    std::optional<EdgeMove> pending_;
    int stuck_[4]{};
    bool blocked_[4]{};
};

// Feedback-loop guard between the two sides. The Windows window size drives the Mac window
// (snap, maximize, drag) and the Mac window's size drives the Windows window (the app resized
// itself, zoom, Stage Manager). Without a guard the two chase each other: Windows says 1920,
// the Mac app refuses and stays at 1400, Mac->Windows then shrinks the Windows window, which
// again says "1400"... A size we caused ourselves is an echo; and when sizes keep flipping
// direction the side that the user is operating (Windows) wins for a while.
class SizeSync {
public:
    enum class Side { Windows, Mac };
    struct Decision { bool act = false; int w = 0, h = 0; };

    // The Windows client size changed (runtime points). Returns whether to resize the Mac window.
    Decision windows_changed(int w, int h, int64_t now_ms, int mac_w, int mac_h) {
        if (sizes_match(w, h, mac_w, mac_h)) { note_agreement(); return {}; }
        if (echo(Side::Windows, w, h, now_ms)) return {};
        if (refused_for(w, h, now_ms)) return {};
        note_flip(Side::Windows, now_ms);
        last_asked_ = {w, h, now_ms};
        ++asks_;
        return {true, w, h};
    }
    // The Mac window size changed on its own (not from our resize). Returns whether the Windows
    // window should follow. Never while Windows is authoritative (snapped/maximized/fullscreen or
    // the user just resized it); then the Mac is asked again, a limited number of times.
    Decision mac_changed(int w, int h, int64_t now_ms, bool windows_authoritative, int win_w, int win_h) {
        if (sizes_match(w, h, win_w, win_h)) { note_agreement(); return {}; }
        if (echo(Side::Mac, w, h, now_ms)) return {};
        if (windows_authoritative || now_ms < windows_wins_until_) {
            // Fit the Mac to the Windows window instead (bounded: the app may refuse).
            return windows_changed(win_w, win_h, now_ms, w, h);
        }
        note_flip(Side::Mac, now_ms);
        last_applied_ = {w, h, now_ms};
        return {true, w, h};
    }
    // The Mac ended at a size other than the one asked for, after the drags settled: it cannot
    // do better. Asking for that Windows size again is pointless for a while.
    void mac_refused(int asked_w, int asked_h, int64_t now_ms) { refused_ = {asked_w, asked_h, now_ms}; }
    bool windows_wins(int64_t now_ms) const { return now_ms < windows_wins_until_; }
    int asks() const { return asks_; }

private:
    struct Stamp { int w = 0, h = 0; int64_t ms = INT64_MIN / 2; };
    bool echo(Side s, int w, int h, int64_t now) const {
        // Windows side: the same size asked of the Mac a moment ago (a repeat while it animates), or
        // the size we just gave the Windows window coming back as its own WM_SIZE. Mac side: the
        // size we just applied to Windows reported again.
        auto recent = [&](const Stamp& st) { return now - st.ms < 1200 && sizes_match(w, h, st.w, st.h); };
        return s == Side::Windows ? (recent(last_asked_) || recent(last_applied_)) : recent(last_applied_);
    }
    bool refused_for(int w, int h, int64_t now) const {
        return now - refused_.ms < 5000 && sizes_match(w, h, refused_.w, refused_.h);
    }
    void note_agreement() { flips_ = 0; }
    void note_flip(Side s, int64_t now) {
        if (s != last_side_ && now - last_flip_ms_ < 2500) {
            if (++flips_ >= 4) windows_wins_until_ = now + 3000;   // oscillating: the user's side wins
        } else if (now - last_flip_ms_ >= 2500) flips_ = 0;
        last_side_ = s;
        last_flip_ms_ = now;
    }
    Stamp last_asked_{}, last_applied_{}, refused_{};
    Side last_side_ = Side::Windows;
    int64_t last_flip_ms_ = INT64_MIN / 2, windows_wins_until_ = INT64_MIN / 2;
    int flips_ = 0, asks_ = 0;
};

// Where a source picture of `src_w` x `src_h` is drawn inside a `client_w` x `client_h` window when
// the Mac window is not the size of the Windows window (it refused a size): 1:1 and centred,
// shrunk to fit if it is bigger. Returns false if there is nothing to draw.
struct Placement { float x = 0, y = 0, w = 0, h = 0; };
inline Placement centered_placement(int client_w, int client_h, int src_w, int src_h) {
    if (client_w <= 0 || client_h <= 0 || src_w <= 0 || src_h <= 0) return {};
    const float s = std::min(1.0f, std::min(static_cast<float>(client_w) / src_w, static_cast<float>(client_h) / src_h));
    const float w = src_w * s, h = src_h * s;
    return {(client_w - w) / 2, (client_h - h) / 2, w, h};
}

// Windows min/max track size (WM_GETMINMAXINFO) for the limits the Mac app has. In Windows pixels:
// runtime points x `scale`. 0 = leave Windows' default.
struct TrackLimits { int min_w = 0, min_h = 0, max_w = 0, max_h = 0; };
inline TrackLimits track_limits(const SizeLimits& lim, float scale) {
    TrackLimits t;
    if (lim.min_w > 0) t.min_w = static_cast<int>(std::lround(lim.min_w * scale));
    if (lim.min_h > 0) t.min_h = static_cast<int>(std::lround(lim.min_h * scale));
    if (lim.max_w != INT_MAX) t.max_w = static_cast<int>(std::lround(lim.max_w * scale));
    if (lim.max_h != INT_MAX) t.max_h = static_cast<int>(std::lround(lim.max_h * scale));
    return t;
}

} // namespace wsm::sync
