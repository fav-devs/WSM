#pragma once
// Who may wake the Mac. When a remote client reaches a port that leads to a frozen or stopped Mac, the wake gateway asks
// this policy: a rule says allow or deny; no rule makes the attempt a pending request that the user decides on (a toast and
// the Manager's Network page). "local" (this PC itself) is always allowed. Pure logic, no I/O; the file format is one rule per
// line:  allow|deny <port> <who>   (who = a Tailscale login, an address, or * for anyone).
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {

struct WakeRule { bool allow = false; int port = 0; std::string who; int64_t expires_ms = 0; };   // expires_ms 0: until removed
struct WakeRequest {
    int id = 0, port = 0, count = 0;
    std::string who, app, state;          // state: pending, allowed, denied
    int64_t first_ms = 0, last_ms = 0;
};
enum class WakeDecision { Allow, Deny, Pending };

// A caller name that is safe to store and show: no whitespace, no control or markup characters; clipped.
inline std::string wake_clean_who(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (o.size() >= 80) break;
        if (c <= 32 || c == 127 || c == '<' || c == '>' || c == '"' || c == '\'' || c == '&' || c == '\\') continue;
        o += static_cast<char>(c);
    }
    return o.empty() ? "unknown" : o;
}

// The value of one request header (name lower case, with the colon), looked up only in the header block: the peeked bytes
// can include the start of the body, and a POST body is the caller's own text. Empty if absent.
inline std::string wake_header(const std::string& head, const char* name_colon) {
    std::string low(head.size(), ' ');
    std::transform(head.begin(), head.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const size_t end = low.find("\r\n\r\n");
    const size_t limit = end == std::string::npos ? low.size() : end + 2;
    const std::string key = std::string("\n") + name_colon;
    for (size_t p = low.find(key); p != std::string::npos && p < limit; p = low.find(key, p + 1)) {
        const size_t b = p + key.size();
        size_t e = head.find('\n', b);
        if (e == std::string::npos || e > limit) e = limit;
        std::string v = head.substr(b, e - b);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ' || v.back() == '\t')) v.pop_back();
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
        return v;
    }
    return "";
}

// A remote caller's name never reads as "local" (which is always allowed), whatever the header says.
inline std::string wake_remote_who(const std::string& v) {
    const std::string w = wake_clean_who(v);
    return w == "local" ? "unknown" : w;
}

// The Tailscale identity `tailscale serve` adds to proxied HTTP requests ("Tailscale-User-Login: a@b.c"). Empty if absent.
inline std::string tailscale_login(const std::string& head) {
    const std::string v = wake_header(head, "tailscale-user-login:");
    return v.empty() ? "" : wake_remote_who(v);
}

// Who is asking to wake the Mac, from the first bytes of a connection to the gateway. "local" (always allowed) only for a
// complete HTTP request that no proxy forwarded. `tailscale serve` adds X-Forwarded-For to everything it proxies, but no
// login for tagged devices or Funnel visitors. Anything that can't be told apart (not HTTP, headers cut off) is "unknown".
inline std::string wake_caller(const std::string& head) {
    const std::string login = tailscale_login(head);
    if (!login.empty()) return login;
    std::string low(head.size(), ' ');
    std::transform(head.begin(), head.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const size_t end = low.find("\r\n\r\n");
    if (end == std::string::npos || low.find(" http/1.") == std::string::npos) return "unknown";
    if (low.find("\nx-forwarded-for:") > end) return "local";
    return wake_remote_who(wake_header(head, "x-forwarded-for:"));
}

class WakePolicy {
public:
    static constexpr int64_t kOnceMs = 10 * 60 * 1000;

    WakeDecision check(int port, const std::string& who_in, const std::string& app, int64_t now, bool* created = nullptr) {
        const std::string who = wake_clean_who(who_in);
        std::lock_guard<std::mutex> l(mu_);
        if (created) *created = false;
        if (who == "local") return WakeDecision::Allow;
        prune(now);
        for (const char* w : {who.c_str(), "*"})
            for (const auto& r : rules_) if (r.port == port && r.who == w) return r.allow ? WakeDecision::Allow : WakeDecision::Deny;
        for (auto& q : reqs_) if (q.port == port && q.who == who && q.state == "pending") { ++q.count; q.last_ms = now; return WakeDecision::Pending; }
        WakeRequest q; q.id = ++next_id_; q.port = port; q.who = who; q.app = app; q.state = "pending"; q.count = 1; q.first_ms = q.last_ms = now;
        reqs_.push_back(q);
        if (reqs_.size() > 60) reqs_.erase(reqs_.begin());
        if (created) *created = true;
        return WakeDecision::Pending;
    }
    // mode: "allow-once" (10 minutes), "allow" (until removed), "deny" (until removed)
    bool decide(int id, const std::string& mode, int64_t now) {
        std::lock_guard<std::mutex> l(mu_);
        auto it = std::find_if(reqs_.begin(), reqs_.end(), [&](const WakeRequest& q) { return q.id == id; });
        if (it == reqs_.end() || (mode != "allow-once" && mode != "allow" && mode != "deny")) return false;
        WakeRule r; r.allow = mode != "deny"; r.port = it->port; r.who = it->who; r.expires_ms = mode == "allow-once" ? now + kOnceMs : 0;
        erase_rule(r.port, r.who);
        rules_.push_back(r);
        it->state = r.allow ? "allowed" : "denied";
        return true;
    }
    bool add_rule(bool allow, int port, const std::string& who_in) {
        const std::string who = who_in == "*" ? who_in : wake_clean_who(who_in);
        if (port < 1024 || port > 65535) return false;
        std::lock_guard<std::mutex> l(mu_);
        erase_rule(port, who);
        rules_.push_back({allow, port, who, 0});
        return true;
    }
    bool remove(int port, const std::string& who) { std::lock_guard<std::mutex> l(mu_); return erase_rule(port, who); }

    void load(const std::string& text) {
        std::lock_guard<std::mutex> l(mu_);
        std::istringstream in(text); std::string ln;
        while (std::getline(in, ln)) {
            std::istringstream w(ln); std::string verb, who; int port = 0;
            if (!(w >> verb >> port >> who) || (verb != "allow" && verb != "deny") || port < 1024 || port > 65535) continue;
            erase_rule(port, who);
            rules_.push_back({verb == "allow", port, who == "*" ? who : wake_clean_who(who), 0});
        }
    }
    std::string serialize() const {
        std::lock_guard<std::mutex> l(mu_);
        std::string o = "# allow|deny <port> <who>   (who: a Tailscale login or *)\n";
        for (const auto& r : rules_) if (r.expires_ms == 0) o += std::string(r.allow ? "allow " : "deny ") + std::to_string(r.port) + " " + r.who + "\n";
        return o;
    }
    std::vector<WakeRequest> requests() const { std::lock_guard<std::mutex> l(mu_); return reqs_; }
    std::vector<WakeRule> rules(int64_t now) { std::lock_guard<std::mutex> l(mu_); prune(now); return rules_; }
    int pending_count() const { std::lock_guard<std::mutex> l(mu_); return static_cast<int>(std::count_if(reqs_.begin(), reqs_.end(), [](const WakeRequest& q) { return q.state == "pending"; })); }

private:
    void prune(int64_t now) { rules_.erase(std::remove_if(rules_.begin(), rules_.end(), [&](const WakeRule& r) { return r.expires_ms && r.expires_ms <= now; }), rules_.end()); }
    bool erase_rule(int port, const std::string& who) {
        const auto n = rules_.size();
        rules_.erase(std::remove_if(rules_.begin(), rules_.end(), [&](const WakeRule& r) { return r.port == port && r.who == who; }), rules_.end());
        return rules_.size() != n;
    }
    mutable std::mutex mu_;
    std::vector<WakeRule> rules_;
    std::vector<WakeRequest> reqs_;
    int next_id_ = 0;
};

} // namespace wsm::runtime
