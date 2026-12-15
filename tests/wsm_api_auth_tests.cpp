// wsmd's API token and event stream, pure parts (src/wsm-runtime/include/wsm/api_auth.hpp, api_events.hpp): which
// requests pass, header parsing, the token format, the SSE framing and the hub that feeds GET /api/events.
// Runs anywhere.
#include "wsm/api_auth.hpp"
#include "wsm/api_events.hpp"

#include <atomic>
#include <iostream>
#include <thread>
using namespace wsm;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string Req(const std::string& line, const std::string& headers, const std::string& body = "") {
    return line + "\r\n" + headers + "\r\n" + body;
}

int main() {
    const std::string tok(64, 'a');
    const std::string other = std::string(63, 'a') + "b";

    // ---- header parsing
    {
        const auto r = Req("POST /api/x HTTP/1.1", "Host: 127.0.0.1\r\nAUTHORIZATION:   Bearer  " + tok + "  \r\nContent-Length: 2\r\n", "{}");
        CHECK(api_auth::header(r, "authorization") == "Bearer  " + tok);
        CHECK(api_auth::header(r, "Content-Length") == "2");
        CHECK(api_auth::header(r, "origin").empty());
        CHECK(api_auth::presented(r) == tok);
        // A header named like it in the body, or a longer name, doesn't count.
        CHECK(api_auth::header(Req("GET / HTTP/1.1", "X-Authorization: Bearer " + tok + "\r\n"), "authorization").empty());
        CHECK(api_auth::presented(Req("POST / HTTP/1.1", "Content-Length: 40\r\n", "Authorization: Bearer " + tok)).empty());
        CHECK(api_auth::presented(Req("GET / HTTP/1.1", "Authorization: Basic " + tok + "\r\n")).empty());
        CHECK(api_auth::presented(Req("GET / HTTP/1.1", "authorization: bearer " + tok + "\r\n")) == tok);
        CHECK(api_auth::presented(Req("GET / HTTP/1.1", "Authorization: Bearer\r\n")).empty());
        CHECK(api_auth::header("GET / HTTP/1.1", "host").empty());          // no headers at all
    }

    // ---- token format and comparison
    {
        CHECK(api_auth::well_formed(tok));
        CHECK(!api_auth::well_formed(""));
        CHECK(!api_auth::well_formed(std::string(63, 'a')));
        CHECK(!api_auth::well_formed(std::string(64, 'A')));               // lower case only
        CHECK(!api_auth::well_formed(std::string(62, 'a') + "\r\n"));      // never a header injection
        CHECK(api_auth::same_token(tok, tok));
        CHECK(!api_auth::same_token(other, tok));
        CHECK(!api_auth::same_token(tok.substr(0, 10), tok));
        CHECK(!api_auth::same_token(tok + "a", tok));
        CHECK(!api_auth::same_token("", tok));
        const unsigned char b[] = {0x00, 0x0f, 0xa5, 0xff};
        CHECK(api_auth::to_hex(b, 4) == "000fa5ff");
        CHECK(api_auth::trimmed(" " + tok + "\r\n") == tok);
        CHECK(api_auth::header_line(tok) == "Authorization: Bearer " + tok + "\r\n");
        CHECK(api_auth::header_line("").empty());
        CHECK(api_auth::header_line("abc\r\nX-Evil: 1").empty());
    }

    // ---- which requests pass
    {
        const auto with = [&](const std::string& t) { return Req("POST /api/vm/stop HTTP/1.1", "Authorization: Bearer " + t + "\r\n"); };
        CHECK(api_auth::allowed("POST", "/api/vm/stop", with(tok), tok));
        CHECK(!api_auth::allowed("POST", "/api/vm/stop", with(other), tok));
        CHECK(!api_auth::allowed("POST", "/api/vm/stop", Req("POST /api/vm/stop HTTP/1.1", ""), tok));
        CHECK(!api_auth::allowed("GET", "/api/vm/status", Req("GET /api/vm/status HTTP/1.1", ""), tok));   // reads too
        CHECK(!api_auth::allowed("GET", "/api/events", Req("GET /api/events HTTP/1.1", ""), tok));
        CHECK(api_auth::allowed("GET", "/api/health", Req("GET /api/health HTTP/1.1", ""), tok));
        CHECK(api_auth::allowed("GET", "/api/apps/icon", Req("GET /api/apps/icon HTTP/1.1", ""), tok));
        CHECK(!api_auth::allowed("POST", "/api/apps/icon", Req("POST /api/apps/icon HTTP/1.1", ""), tok));
        CHECK(api_auth::allowed("OPTIONS", "/api/vm/stop", Req("OPTIONS /api/vm/stop HTTP/1.1", ""), tok));
        // wsmd without a usable token of its own refuses everything private, even a request that sends nothing.
        CHECK(!api_auth::allowed("POST", "/api/vm/stop", Req("POST /api/vm/stop HTTP/1.1", ""), ""));
        CHECK(!api_auth::allowed("POST", "/api/vm/stop", Req("POST /api/vm/stop HTTP/1.1", "Authorization: Bearer \r\n"), ""));
        CHECK(api_auth::unauthorized_body().find("\"code\":\"auth\"") != std::string::npos);
    }

    // ---- SSE framing
    {
        CHECK(api_events::message("state", "{\"a\":1}", 7) == "id: 7\nevent: state\ndata: {\"a\":1}\n\n");
        CHECK(api_events::message("ping", "x") == "event: ping\ndata: x\n\n");
        CHECK(api_events::message("m", "one\r\ntwo\nthree") == "event: m\ndata: one\ndata: two\ndata: three\n\n");
        CHECK(api_events::ping(1500) == "event: ping\ndata: {\"status_age_ms\":1500}\n\n");
        CHECK(api_events::head().find("text/event-stream") != std::string::npos);
        CHECK(api_events::head().find("Content-Length") == std::string::npos);
        CHECK(api_events::state_json("{\"state\":\"ready\"}", "", "") == "{\"vm\":{\"state\":\"ready\"},\"setup\":null,\"windows\":[]}");
        CHECK(api_events::state_json("{}", "", "", "[{\"port\":3773}]") == "{\"vm\":{},\"setup\":null,\"windows\":[],\"loopback\":[{\"port\":3773}]}");
    }

    // ---- the hub
    {
        api_events::Hub hub;
        CHECK(hub.age_ms() == 0);
        auto n = hub.wait(0, std::chrono::milliseconds(10));
        CHECK(!n.changed && n.version == 0);                                 // nothing published yet: a ping
        CHECK(hub.publish("A"));
        CHECK(!hub.publish("A"));                                             // same state: no new version
        n = hub.wait(0, std::chrono::milliseconds(10));
        CHECK(n.changed && n.version == 1 && n.state == "A");
        n = hub.wait(1, std::chrono::milliseconds(10));
        CHECK(!n.changed && n.version == 1);
        // A waiting stream wakes when the state changes, before its timeout.
        std::atomic<bool> got{false};
        std::thread t([&] { auto m = hub.wait(1, std::chrono::seconds(10)); got = m.changed && m.state == "B" && m.version == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(hub.publish("B"));
        t.join();
        CHECK(got.load());
        // Streams are limited.
        CHECK(hub.join(2) && hub.join(2) && !hub.join(2));
        hub.leave();
        CHECK(hub.streams() == 1 && hub.join(2));
        // close() ends waits at once.
        std::thread t2([&] { hub.wait(2, std::chrono::seconds(10)); });
        hub.close();
        t2.join();
        CHECK(hub.age_ms() >= 0 && hub.age_ms() < 5000);
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "api auth/events tests passed\n";
    return 0;
}
