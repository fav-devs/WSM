using System.Text.Json.Nodes;
namespace WsmManager;

// Setting changes (POST /api/settings/* and the like). No WinUI here: tests/manager-winui/unit runs it against a fake
// wsmd that stalls, refuses or answers with an error.
//   - A generous timeout (SendTimeoutMs): wsmd queues requests and under load answers in tens of seconds.
//   - Unanswered in time (busy): sent again after Retry[0], Retry[1], ... (setting a value twice is harmless).
//   - Refused (wsmd restarting): waits for WSM to answer (the lifecycle host starts it) and sends it then.
//   - Still unanswered after that: kept as Queued, the page shows it is saved here, and Resume() (called when wsmd
//     answers again) applies it. Only the newest value per endpoint is kept.
//   - Answered with an error: the error text wsmd gave, or its HTTP status; never "could not be set".
//   - Answered ok: read back with the caller's check, if any, and a value that didn't stick is an error too.
// Applying and Queued drive the "Applying…" note in the title bar.
public sealed class SettingWriter
{
    public const int SendTimeoutMs = 30_000;
    public static readonly TimeSpan[] DefaultRetry = { TimeSpan.FromSeconds(2), TimeSpan.FromSeconds(5) };
    public static readonly TimeSpan ServiceWait = TimeSpan.FromMinutes(2);
    const int MaxRefusedRounds = 3;

    public delegate Task<ApiResult> Send(string path, string body, int timeoutMs);
    // Reads the value back after an ok answer: null when it took, else what is wrong.
    public delegate Task<string?> Verify();

    sealed class Change { public string Body = ""; public Verify? Check; }

    readonly Send send;
    readonly Func<TimeSpan, Task<bool>> waitForService;
    readonly Func<TimeSpan, Task> delay;
    readonly TimeSpan[] retry;
    readonly object gate = new();
    readonly Dictionary<string, Change> latest = new();   // endpoint -> its newest change, while in flight or queued
    readonly HashSet<string> queued = new();
    int applying;

    public SettingWriter(Send send, Func<TimeSpan, Task<bool>> waitForService, Func<TimeSpan, Task>? delay = null, TimeSpan[]? retry = null)
    {
        this.send = send;
        this.waitForService = waitForService;
        this.delay = delay ?? (t => Task.Delay(t));
        this.retry = retry ?? DefaultRetry;
    }

    public int Applying { get { lock (gate) return applying; } }
    public int Queued { get { lock (gate) return queued.Count; } }
    public bool IsQueued(string path) { lock (gate) return queued.Contains(path); }
    public event Action? Changed;
    public event Action<string, ApiResult>? QueuedFailed;   // a queued change was refused when applied later

    public Task<ApiResult> Apply(string path, JsonNode body, Verify? check = null) => Apply(path, Api.Text(body), check);
    public async Task<ApiResult> Apply(string path, string body, Verify? check = null)
    {
        var c = new Change { Body = body, Check = check };
        lock (gate) { latest[path] = c; queued.Remove(path); applying++; }
        Changed?.Invoke();
        try { return await Run(path, c); }
        finally { lock (gate) applying--; Changed?.Invoke(); }
    }

    // wsmd answers again: apply what was queued, newest value per endpoint.
    public async Task Resume()
    {
        string[] paths;
        lock (gate) paths = queued.ToArray();
        foreach (var path in paths)
        {
            Change? c;
            lock (gate)
            {
                if (!queued.Remove(path) || !latest.TryGetValue(path, out c)) continue;
                applying++;
            }
            Changed?.Invoke();
            try
            {
                var r = await Run(path, c);
                if (!r.Ok && !r.Queued && !r.Offline) QueuedFailed?.Invoke(path, r);
            }
            finally { lock (gate) applying--; Changed?.Invoke(); }
        }
    }

    bool Current(string path, Change c) { lock (gate) return latest.TryGetValue(path, out var x) && ReferenceEquals(x, c); }
    void Done(string path, Change c) { lock (gate) if (Current(path, c)) latest.Remove(path); }

    async Task<ApiResult> Run(string path, Change c)
    {
        ApiResult r;
        int busy = 0, refused = 0;
        for (;;)
        {
            // A newer value for the same endpoint replaced this one: it carries the user's latest choice.
            if (!Current(path, c)) return new ApiResult { Status = 200, Superseded = true };
            r = await send(path, c.Body, SendTimeoutMs);
            if (r.Reach == Reach.Up)                         // answered (a 503 "too busy" is retried like a stall)
            {
                if (r.Ok && c.Check != null)
                {
                    var wrong = await c.Check();
                    if (wrong != null) r = new ApiResult { Status = r.Status, Json = new JsonObject { ["ok"] = false, ["error"] = wrong } };
                }
                Done(path, c);
                return r;
            }
            if (r.Refused && refused++ < MaxRefusedRounds)
            {
                if (await waitForService(ServiceWait)) continue;
                break;
            }
            if (!r.Refused && busy < retry.Length) { await delay(retry[busy++]); continue; }
            break;
        }
        // Still unanswered: keep it and apply it when wsmd answers again.
        lock (gate) if (Current(path, c)) queued.Add(path);
        r.Queued = true;
        return r;
    }

    // A check for Apply: GET the endpoint again and compare each plain value of the change. Unanswered: can't tell,
    // so it doesn't claim a failure.
    public static Verify ReadBack(Func<string, Task<ApiResult>> get, string path, JsonObject change) => async () =>
    {
        var r = await get(path);
        if (r.Offline || r.Json is not JsonObject now) return null;
        foreach (var (key, want) in change)
        {
            if (want is not JsonValue) continue;
            now.TryGetPropertyValue(key, out var got);
            if (got?.ToJsonString() != want.ToJsonString())
                return $"WSM took the change, but {key} reads back as {got?.ToJsonString() ?? "nothing"} instead of {want.ToJsonString()}.";
        }
        return null;
    };

    // The words for a failed answer: wsmd's own error, else its HTTP status.
    public static string Describe(ApiResult r, string what) =>
        r.Error is { Length: > 0 } e ? $"{what}: {e}"
        : r.Status > 0 ? $"{what}: WSM answered HTTP {r.Status}{(r.Raw.Length is > 0 and < 120 ? $" ({r.Raw.Trim()})" : "")}."
        : $"{what}: WSM didn't answer.";
}
