using System.Net;
using System.Net.Http;
using System.Text;
using System.Text.Json.Nodes;
namespace WsmManager;

// wsmd pushes its state (GET /api/events, src/wsm-runtime/include/wsm/api_events.hpp):
//   event: state  {"vm":{…/api/vm/status…},"setup":{…/api/provision/status…},"windows":[…]}  when it changes
//   event: ping   {"status_age_ms":N}  every 2 s when nothing changed
// While the stream is live the Manager doesn't poll for status (MainWindow.PollRuntime); when it isn't (an older wsmd
// that answers 404, wsmd restarting, a stream gone quiet) the polls take over. No WinUI here: the unit tests run it
// against a local HTTP server (tests/manager-winui/unit).

public sealed record SseEvent(string Name, string Data, string? Id);

// The text/event-stream format, one line at a time (the WHATWG rules the Manager needs: event, data, id, retry,
// comments; several data lines joined with \n).
public sealed class SseParser
{
    string? name, lastId;
    readonly StringBuilder data = new();
    bool hasData;
    public int? RetryMs { get; private set; }

    // One line without its line break. Returns the event a blank line completes, if any.
    public SseEvent? Line(string line)
    {
        if (line.Length == 0)
        {
            if (!hasData) { name = null; return null; }
            var e = new SseEvent(string.IsNullOrEmpty(name) ? "message" : name, data.ToString(), lastId);
            data.Clear(); hasData = false; name = null;
            return e;
        }
        if (line[0] == ':') return null;                                   // a comment
        var colon = line.IndexOf(':');
        var field = colon < 0 ? line : line[..colon];
        var value = colon < 0 ? "" : line[(colon + 1)..];
        if (value.StartsWith(' ')) value = value[1..];
        switch (field)
        {
            case "event": name = value; break;
            case "data": if (hasData) data.Append('\n'); data.Append(value); hasData = true; break;
            case "id": if (!value.Contains('\0')) lastId = value; break;
            case "retry": if (int.TryParse(value, out var ms) && ms >= 0) RetryMs = ms; break;
        }
        return null;
    }
}

public enum FeedPhase { Off, Connecting, Live, Unsupported }

// What the stream knows, apart from the IO: live or not, and what its pings say. Thread-safe.
public sealed class EventFeedState
{
    // wsmd pings every 2 s: nothing for this long and the stream counts as gone quiet (busy, or a dead connection).
    public static readonly TimeSpan DefaultSilence = TimeSpan.FromSeconds(8);
    public TimeSpan Silence { get; }
    public EventFeedState(TimeSpan? silence = null) => Silence = silence ?? DefaultSilence;
    // A status this old means wsmd's worker can't read the runtime's state (it waits on QEMU or the guest): busy.
    public const long StaleStatusMs = 10_000;
    static readonly int[] Backoff = { 1, 2, 4, 8, 10 };
    public static readonly TimeSpan UnsupportedRetry = TimeSpan.FromSeconds(60);

    readonly object gate = new();
    FeedPhase phase;
    DateTime lastByte;
    long ageMs;

    public FeedPhase Phase { get { lock (gate) return phase; } }
    public long StatusAgeMs { get { lock (gate) return ageMs; } }

    public void Connecting() { lock (gate) phase = FeedPhase.Connecting; }
    public void Opened(DateTime now) { lock (gate) { phase = FeedPhase.Live; lastByte = now; ageMs = 0; } }
    public void Heard(DateTime now) { lock (gate) lastByte = now; }
    public void Closed(bool unsupported) { lock (gate) phase = unsupported ? FeedPhase.Unsupported : FeedPhase.Off; }

    // A ping: how old wsmd's status is. A state event is fresh by definition.
    public void Ping(long statusAgeMs) { lock (gate) ageMs = Math.Max(0, statusAgeMs); }
    public void State() { lock (gate) ageMs = 0; }

    // Open and heard from recently: the status needs no polling.
    public bool Live(DateTime now) { lock (gate) return phase == FeedPhase.Live && now - lastByte < Silence; }
    public bool Fresh { get { lock (gate) return ageMs < StaleStatusMs; } }

    // Waits between attempts: quick while wsmd restarts, then every 10 s; once a minute for a wsmd without the stream.
    public static TimeSpan RetryAfter(int failures, bool unsupported) =>
        unsupported ? UnsupportedRetry : TimeSpan.FromSeconds(Backoff[Math.Clamp(failures, 0, Backoff.Length - 1)]);
}

// The connection: opens GET /api/events, reads it until it ends or goes quiet, and opens it again.
// State and Ping fire on a background thread; callers move them to the UI thread themselves.
public sealed class EventStream
{
    public event Action<JsonNode>? State;
    public event Action<long>? Ping;
    public event Action? LiveChanged;                  // opened or lost: the poll timer starts or stops polling status
    public readonly EventFeedState Feed;
    public bool Live => Feed.Live(DateTime.UtcNow);

    readonly HttpClient http;
    readonly string path;
    readonly Func<string?> token, reloadToken;
    readonly Func<TimeSpan, CancellationToken, Task> delay;
    CancellationTokenSource? run;

    public EventStream(HttpMessageHandler? handler = null, string? baseUrl = null, string path = "/api/events",
                       Func<string?>? token = null, Func<string?>? reloadToken = null, Func<TimeSpan, CancellationToken, Task>? delay = null,
                       TimeSpan? silence = null)
    {
        Feed = new EventFeedState(silence);
        http = new HttpClient(handler ?? new SocketsHttpHandler { UseProxy = false, ConnectTimeout = TimeSpan.FromSeconds(3) })
        { BaseAddress = new Uri(baseUrl ?? Api.Base), Timeout = Timeout.InfiniteTimeSpan };
        this.path = path;
        this.token = token ?? (() => ApiToken.Current);
        this.reloadToken = reloadToken ?? ApiToken.Reload;
        this.delay = delay ?? Task.Delay;
    }

    public void Start()
    {
        if (run != null) return;
        run = new CancellationTokenSource();
        var ct = run.Token;
        _ = Task.Run(() => Loop(ct));
    }

    public void Stop()
    {
        run?.Cancel();
        run = null;
    }

    public enum Outcome { Ended, Quiet, Unsupported, Unauthorized, Failed }

    async Task Loop(CancellationToken ct)
    {
        var failures = 0;
        while (!ct.IsCancellationRequested)
        {
            Feed.Connecting();
            var (outcome, opened) = await Once(ct).ConfigureAwait(false);
            if (ct.IsCancellationRequested) break;
            Feed.Closed(outcome == Outcome.Unsupported);
            LiveChanged?.Invoke();
            failures = opened ? 0 : failures + 1;
            try { await delay(EventFeedState.RetryAfter(failures, outcome == Outcome.Unsupported), ct).ConfigureAwait(false); }
            catch (OperationCanceledException) { break; }
        }
        Feed.Closed(false);
    }

    // One connection, start to end. Opened: it got as far as the stream (the next attempt comes quickly).
    public async Task<(Outcome, bool Opened)> Once(CancellationToken ct)
    {
        try
        {
            using var connect = CancellationTokenSource.CreateLinkedTokenSource(ct);
            connect.CancelAfter(TimeSpan.FromSeconds(10));
            using var req = new HttpRequestMessage(HttpMethod.Get, path);
            req.Headers.Accept.ParseAdd("text/event-stream");
            if (token() is { } t) req.Headers.Authorization = new System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", t);
            using var r = await http.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, connect.Token).ConfigureAwait(false);
            if (r.StatusCode is HttpStatusCode.NotFound or HttpStatusCode.MethodNotAllowed) return (Outcome.Unsupported, false);
            if (r.StatusCode == HttpStatusCode.Unauthorized) { reloadToken(); return (Outcome.Unauthorized, false); }
            if (!r.IsSuccessStatusCode) return (Outcome.Failed, false);
            using var body = await r.Content.ReadAsStreamAsync(ct).ConfigureAwait(false);
            using var reader = new StreamReader(body, Encoding.UTF8);
            Feed.Opened(DateTime.UtcNow);
            LiveChanged?.Invoke();
            var parser = new SseParser();
            try
            {
                for (;;)
                {
                    string? line;
                    using (var quiet = CancellationTokenSource.CreateLinkedTokenSource(ct))
                    {
                        quiet.CancelAfter(Feed.Silence);
                        try { line = await reader.ReadLineAsync(quiet.Token).ConfigureAwait(false); }
                        catch (OperationCanceledException) when (!ct.IsCancellationRequested) { return (Outcome.Quiet, true); }
                    }
                    if (line == null) return (Outcome.Ended, true);
                    Feed.Heard(DateTime.UtcNow);
                    if (parser.Line(line) is { } e) Dispatch(e);
                }
            }
            // However it ends, it is no longer live from this moment (not only when the loop gets to it).
            finally { Feed.Closed(false); }
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested) { return (Outcome.Failed, false); }   // connect timed out
        catch (OperationCanceledException) { return (Outcome.Ended, false); }
        catch (HttpRequestException) { return (Outcome.Failed, false); }
        catch (IOException) { return (Outcome.Ended, true); }
    }

    void Dispatch(SseEvent e)
    {
        JsonNode? n;
        try { n = JsonNode.Parse(e.Data); } catch { return; }
        if (e.Name == "state" && n is JsonObject) { Feed.State(); State?.Invoke(n); }
        else if (e.Name == "ping") { var age = (long)n.D("status_age_ms"); Feed.Ping(age); Ping?.Invoke(age); }
    }
}
