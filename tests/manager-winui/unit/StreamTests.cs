// wsmd's event stream and access token on the Manager's side (src/wsm-manager-winui/Events.cs, Api.cs, LifecycleHost
// via Lifecycle.cs): the SSE parser, the feed's liveness, the stream against a real local HTTP server (state, ping,
// 404 from an older wsmd, 401 with a stale token, a stream gone quiet), the token file, and Api's 401 retry.
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Text;
using System.Text.Json.Nodes;
using WsmManager;

static partial class Tests
{
    // A local HTTP server: each request goes to Handle on its own task.
    sealed class TestServer : IDisposable
    {
        readonly HttpListener listener = new();
        public readonly string Url;
        public Func<HttpListenerContext, Task> Handle = c => { c.Response.StatusCode = 404; c.Response.Close(); return Task.CompletedTask; };
        public readonly List<string?> Auth = new();
        public TestServer()
        {
            var probe = new TcpListener(IPAddress.Loopback, 0); probe.Start();
            var port = ((IPEndPoint)probe.LocalEndpoint).Port; probe.Stop();
            Url = $"http://127.0.0.1:{port}/";
            listener.Prefixes.Add(Url);
            listener.Start();
            _ = Task.Run(Loop);
        }
        async Task Loop()
        {
            while (listener.IsListening)
            {
                HttpListenerContext c;
                try { c = await listener.GetContextAsync(); } catch { return; }
                lock (Auth) Auth.Add(c.Request.Headers["Authorization"]);
                _ = Task.Run(async () => { try { await Handle(c); } catch { } });
            }
        }
        public void Dispose() { try { listener.Stop(); listener.Close(); } catch { } }
    }

    static async Task Write(HttpListenerResponse r, string text)
    {
        var b = Encoding.UTF8.GetBytes(text);
        await r.OutputStream.WriteAsync(b);
        await r.OutputStream.FlushAsync();
    }

    static async Task<bool> Until(Func<bool> cond, int ms = 5000)
    {
        var end = DateTime.UtcNow.AddMilliseconds(ms);
        while (DateTime.UtcNow < end) { if (cond()) return true; await Task.Delay(20); }
        return cond();
    }

    static void StreamTests()
    {
        // ---- SSE parser
        var p = new SseParser();
        Check(p.Line(": comment") == null && p.Line("retry: 2000") == null && p.Line("") == null, "comments, retry, empty event");
        Eq(p.RetryMs, 2000);
        p.Line("id: 7"); p.Line("event: state"); p.Line("data: {\"a\":1,"); p.Line("data:\"b\":2}");
        var ev = p.Line("");
        Check(ev is { Name: "state", Id: "7" }, "named event with id");
        Eq(ev?.Data, "{\"a\":1,\n\"b\":2}");
        p.Line("data: x");
        Check(p.Line("") is { Name: "message", Data: "x", Id: "7" }, "unnamed event: message; the last id stays");
        p.Line("event: ping"); p.Line("retry: soon");
        Check(p.Line("") == null, "an event without data isn't dispatched");
        Eq(p.RetryMs, 2000);
        Check(p.Line("data") == null && p.Line("") is { Data: "" }, "a field without a colon");

        // ---- feed liveness
        var t0 = new DateTime(2026, 1, 1, 12, 0, 0, DateTimeKind.Utc);
        var f = new EventFeedState();
        Check(!f.Live(t0), "not live before it opens");
        f.Opened(t0);
        Check(f.Live(t0.AddSeconds(7)), "live within the silence window");
        Check(!f.Live(t0.AddSeconds(9)), "quiet for 8 s: not live (the timer polls again)");
        f.Heard(t0.AddSeconds(8)); Check(f.Live(t0.AddSeconds(9)), "a ping keeps it live");
        f.Ping(12_000); Check(!f.Fresh, "a 12 s old status is stale"); f.State(); Check(f.Fresh, "a state event is fresh");
        f.Closed(false); Check(!f.Live(t0.AddSeconds(9)), "closed: not live");
        Eq(EventFeedState.RetryAfter(0, false), TimeSpan.FromSeconds(1));
        Eq(EventFeedState.RetryAfter(3, false), TimeSpan.FromSeconds(8));
        Eq(EventFeedState.RetryAfter(50, false), TimeSpan.FromSeconds(10));
        Eq(EventFeedState.RetryAfter(0, true), TimeSpan.FromSeconds(60));

        // ---- ApiResult: what counts as an answer
        Eq(new ApiResult { Status = 503, Json = J("""{"ok":false}""") }.Reach, Reach.Busy);   // too many requests: busy
        Check(new ApiResult { Status = 200, Json = J("{}") }.Fresh, "200 with a body is fresh");
        Check(!new ApiResult { Status = 401, Json = J("""{"ok":false}""") }.Fresh, "401 isn't");
        Check(new ApiResult { Status = 401 }.Unauthorized && !new ApiResult { Offline = true, Status = 401 }.Unauthorized, "unauthorized");
        Eq(new ApiResult { Status = 401 }.Reach, Reach.Up);                                       // it answered: alive

        // ---- banner: a refused token says so, with the way out
        var sv = new ServiceSupervisor(new FixedLauncher(true)); sv.Observe(Reach.Up, t0);
        var b = LifeView.BannerFor(sv, new MacMachine(), "This request needs WSM's access token.");
        Check(b is { Error: true, Action: "Restart service" } && b.Message!.StartsWith("This request needs"), "auth banner");
        Check(LifeView.BannerFor(sv, new MacMachine(), null) == null, "no auth banner without a problem");

        TokenFileTests();
        StreamAgainstServer().GetAwaiter().GetResult();
        ApiRetryAgainstServer().GetAwaiter().GetResult();
    }

    sealed class FixedLauncher(bool running) : IServiceLauncher
    {
        public bool IsRunning() => running;
        public LaunchResult Launch() => LaunchResult.Ok;
        public void Stop() { }
    }

    static readonly string TokA = new('a', 64), TokB = new('b', 64);

    static void TokenFileTests()
    {
        var dir = Path.Combine(Path.GetTempPath(), "wsm-token-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(dir);
        var old = ApiToken.FilePath;
        try
        {
            ApiToken.FilePath = Path.Combine(dir, "api-token");
            Check(ApiToken.Current == null, "no file: no token");
            File.WriteAllText(ApiToken.FilePath, TokA + "\r\n");
            File.SetLastWriteTimeUtc(ApiToken.FilePath, new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc));
            Eq(ApiToken.Current, TokA);
            // wsmd restarted: a new file, a new time. Read again without being asked.
            File.WriteAllText(ApiToken.FilePath, TokB);
            File.SetLastWriteTimeUtc(ApiToken.FilePath, new DateTime(2026, 1, 1, 0, 1, 0, DateTimeKind.Utc));
            Eq(ApiToken.Current, TokB);
            File.WriteAllText(ApiToken.FilePath, "not a token");
            Check(ApiToken.Reload() == null, "a damaged file is never sent");
            Check(ApiToken.WellFormed(TokA) && !ApiToken.WellFormed(TokA.ToUpperInvariant()) && !ApiToken.WellFormed(TokA[..63]), "format");
            // Open without delete sharing elsewhere? Our own read shares delete, so wsmd can replace the file meanwhile.
            using (var held = new FileStream(ApiToken.FilePath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                Check(ApiToken.Reload() == null, "reads while another reader holds it");
        }
        finally { ApiToken.FilePath = old; try { Directory.Delete(dir, true); } catch { } }
    }

    static async Task StreamAgainstServer()
    {
        // A live stream: state, then a ping, with the token in the header.
        using (var srv = new TestServer())
        {
            var release = new TaskCompletionSource();
            srv.Handle = async c =>
            {
                if (c.Request.Headers["Authorization"] != "Bearer " + TokA) { c.Response.StatusCode = 401; c.Response.Close(); return; }
                c.Response.ContentType = "text/event-stream"; c.Response.SendChunked = true;
                await Write(c.Response, "retry: 2000\n\nid: 1\nevent: state\ndata: {\"vm\":{\"state\":\"ready\"},\"setup\":null,\"windows\":[]}\n\n");
                await Write(c.Response, "event: ping\ndata: {\"status_age_ms\":12500}\n\n");
                await release.Task;
                c.Response.Close();
            };
            var es = new EventStream(baseUrl: srv.Url, token: () => TokA, reloadToken: () => TokA);
            JsonNode? state = null; long? age = null; var changes = 0;
            es.State += n => state = n; es.Ping += a => age = a; es.LiveChanged += () => Interlocked.Increment(ref changes);
            var once = es.Once(CancellationToken.None);
            Check(await Until(() => state != null && age != null), "state and ping arrive");
            Eq(state.N("vm").S("state"), "ready");
            Eq(age, 12500L);
            Check(es.Live, "live while open");
            Check(!es.Feed.Fresh, "a ping with a 12.5 s old status is stale (Lifecycle shows busy)");
            Eq(srv.Auth.FirstOrDefault(), "Bearer " + TokA);
            release.SetResult();
            var (outcome, opened) = await once;
            Check(outcome == EventStream.Outcome.Ended && opened, "the server closed it: ended, after opening");
        }

        // An older wsmd: 404. Unsupported, and the next try is a minute away.
        using (var srv = new TestServer())
        {
            var es = new EventStream(baseUrl: srv.Url, token: () => TokA);
            var (outcome, opened) = await es.Once(CancellationToken.None);
            Check(outcome == EventStream.Outcome.Unsupported && !opened, "404: unsupported");
        }

        // A stale token: 401, the token is read again.
        using (var srv = new TestServer())
        {
            srv.Handle = c => { c.Response.StatusCode = 401; c.Response.Close(); return Task.CompletedTask; };
            var reloads = 0;
            var es = new EventStream(baseUrl: srv.Url, token: () => TokA, reloadToken: () => { reloads++; return TokB; });
            var (outcome, _) = await es.Once(CancellationToken.None);
            Check(outcome == EventStream.Outcome.Unauthorized && reloads == 1, "401: unauthorized, token read again");
        }

        // A stream that goes quiet (wsmd starved of CPU, or a dead connection): dropped after the silence window.
        using (var srv = new TestServer())
        {
            var release = new TaskCompletionSource();
            srv.Handle = async c =>
            {
                c.Response.ContentType = "text/event-stream"; c.Response.SendChunked = true;
                await Write(c.Response, "retry: 2000\n\n");
                await release.Task;
                try { c.Response.Abort(); } catch { }
            };
            var es = new EventStream(baseUrl: srv.Url, token: () => TokA, silence: TimeSpan.FromMilliseconds(400));
            var started = DateTime.UtcNow;
            var (outcome, opened) = await es.Once(CancellationToken.None);
            Check(outcome == EventStream.Outcome.Quiet && opened, "quiet: dropped");
            Check(DateTime.UtcNow - started >= TimeSpan.FromMilliseconds(350), "after the silence window");
            Check(!es.Live, "not live once quiet");
            release.SetResult();
        }

        // Nothing listening: failed, not opened (the loop backs off 1, 2, 4… s).
        {
            var probe = new TcpListener(IPAddress.Loopback, 0); probe.Start();
            var port = ((IPEndPoint)probe.LocalEndpoint).Port; probe.Stop();
            var es = new EventStream(baseUrl: $"http://127.0.0.1:{port}/", token: () => TokA);
            var (outcome, opened) = await es.Once(CancellationToken.None);
            Check(outcome == EventStream.Outcome.Failed && !opened, "refused: failed");
        }

        // The loop: reconnects after the server ends a stream, and stops when asked.
        using (var srv = new TestServer())
        {
            var connections = 0;
            srv.Handle = async c =>
            {
                Interlocked.Increment(ref connections);
                c.Response.ContentType = "text/event-stream"; c.Response.SendChunked = true;
                await Write(c.Response, "event: state\ndata: {\"vm\":{\"state\":\"stopped\"}}\n\n");
                c.Response.Close();
            };
            var waits = new List<TimeSpan>();
            var es = new EventStream(baseUrl: srv.Url, token: () => TokA,
                                     delay: (t, ct) => { lock (waits) waits.Add(t); return Task.Delay(10, ct); });
            var states = 0;
            es.State += _ => Interlocked.Increment(ref states);
            es.Start();
            Check(await Until(() => Volatile.Read(ref connections) >= 3 && Volatile.Read(ref states) >= 3), "reconnects after each end");
            es.Stop();
            lock (waits) Check(waits.All(w => w == TimeSpan.FromSeconds(1)), "an opened stream retries after 1 s");
        }
    }

    // Api.Send: wsmd restarted with a new token; the first answer is 401, the file has the new one: sent again once.
    static async Task ApiRetryAgainstServer()
    {
        var dir = Path.Combine(Path.GetTempPath(), "wsm-token-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(dir);
        var oldPath = ApiToken.FilePath; var oldHttp = Api.Http;
        try
        {
            ApiToken.FilePath = Path.Combine(dir, "api-token");
            File.WriteAllText(ApiToken.FilePath, TokA);
            File.SetLastWriteTimeUtc(ApiToken.FilePath, new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc));
            Eq(ApiToken.Current, TokA);
            using var srv = new TestServer();
            srv.Handle = async c =>
            {
                var ok = c.Request.Headers["Authorization"] == "Bearer " + TokB;
                c.Response.StatusCode = ok ? 200 : 401;
                await Write(c.Response, ok ? """{"ok":true}""" : """{"ok":false,"code":"auth","error":"needs the token"}""");
                c.Response.Close();
            };
            Api.Http = new HttpClient { BaseAddress = new Uri(srv.Url), Timeout = Timeout.InfiniteTimeSpan };
            // The new token is on disk, but the cached stamp says the file hasn't changed (same time): only the 401 reloads it.
            File.WriteAllText(ApiToken.FilePath, TokB);
            File.SetLastWriteTimeUtc(ApiToken.FilePath, new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc));
            var r = await Api.Post("/api/vm/start", "");
            Check(r.Ok, "sent again with the new token");
            lock (srv.Auth) Check(srv.Auth.SequenceEqual(new[] { "Bearer " + TokA, "Bearer " + TokB }), "old token, then the new one");
            // Still refused with the token read afresh: the answer is the 401 and its reason (no loop).
            File.WriteAllText(ApiToken.FilePath, "x");
            File.SetLastWriteTimeUtc(ApiToken.FilePath, new DateTime(2026, 1, 1, 0, 2, 0, DateTimeKind.Utc));
            r = await Api.Post("/api/vm/start", "");
            Check(r.Unauthorized && r.Error == "needs the token", "a refused token: 401 with wsmd's reason");
            lock (srv.Auth) Eq(srv.Auth.Count, 3);
        }
        finally { Api.Http = oldHttp; ApiToken.FilePath = oldPath; try { Directory.Delete(dir, true); } catch { } }
    }
}
