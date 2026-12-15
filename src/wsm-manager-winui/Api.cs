using System.Net.Http;
using System.Text;
using System.Text.Json.Nodes;
namespace WsmManager;

// One answer from wsmd. Offline: the request never got an answer (service down, timeout).
public sealed class ApiResult
{
    public int Status;
    public JsonNode? Json;
    public bool Offline;
    // Why Offline: Refused, nothing listens on 17421 (wsmd isn't running); otherwise it connected but no answer
    // came in time (wsmd is busy with a long request). Lifecycle.cs starts wsmd only on Refused.
    public bool Refused;
    // 503: wsmd is up but has too many requests in flight (src/wsm-runtime/src/wsmd.cpp): busy, like a stall.
    public Reach Reach => Offline ? (Refused ? Reach.Refused : Reach.Busy) : Status == 503 ? Reach.Busy : Reach.Up;
    // A real answer with a body: what the state models may read (not an error page, not a 401 or a 503).
    public bool Fresh => !Offline && Status is >= 200 and < 300 && Json != null;
    // 401: wsmd didn't take the Manager's access token even after reading it again (ApiToken).
    public bool Unauthorized => !Offline && Status == 401;
    // SettingWriter: unanswered, kept and applied when wsmd answers again; or replaced by a newer value.
    public bool Queued, Superseded;
    public string Raw = "";
    // Like the web Manager: a body without "ok" counts as ok when the HTTP status is 2xx.
    public bool Ok => !Offline && (Json is JsonObject o && o.TryGetPropertyValue("ok", out var v) && v is JsonValue jv && jv.TryGetValue(out bool b) ? b : Status is >= 200 and < 300);
    public string? Error => Json.S("error") is { Length: > 0 } e ? e : null;
    public JsonNode? this[string key] => Json?[key];
}

// Talks to wsmd on 127.0.0.1:17421 with its access token (ApiToken). Some requests (start, stop, the file dialogs) only
// return when the work is done, so every call has its own timeout. wsmd's state itself is pushed (EventStream,
// Events.cs); the status GETs are the fallback while that stream isn't live.
public static class Api
{
    public const string Base = "http://127.0.0.1:17421";
    public const int Quick = 8000, Slow = 190_000, Dialog = 30 * 60_000;
    // Settable for the unit tests only (a local test server).
    internal static HttpClient Http { get; set; } = new(new SocketsHttpHandler { UseProxy = false, ConnectTimeout = TimeSpan.FromSeconds(3) })
    { BaseAddress = new Uri(Base), Timeout = Timeout.InfiniteTimeSpan };

    public static Task<ApiResult> Get(string path, int timeoutMs = Quick) => Send(HttpMethod.Get, path, null, timeoutMs);
    public static Task<ApiResult> Post(string path, string body = "", int timeoutMs = Quick) => Send(HttpMethod.Post, path, body, timeoutMs);
    public static Task<ApiResult> Post(string path, JsonNode body, int timeoutMs = Quick) => Send(HttpMethod.Post, path, Text(body), timeoutMs);
    public static string Text(JsonNode body) => body.ToJsonString(Raw);
    // wsmd's JSON readers undo \" and \\ but not \uXXXX, so write text as plain UTF-8 like the web Manager's JSON.stringify.
    // (The default encoder would send ' & + < > and every non-ASCII letter as \uXXXX: "Mac's backup" would arrive as "Macu0027s backup".)
    static readonly System.Text.Json.JsonSerializerOptions Raw = new() { Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping };

    // Set by the lifecycle host: a change (anything but GET) sent while wsmd is still starting waits for it first.
    // GETs never wait: they are how the Manager finds out whether wsmd is up.
    public static Func<Task>? BeforeAction;

    static async Task<ApiResult> Send(HttpMethod method, string path, string? body, int timeoutMs)
    {
        var res = new ApiResult();
        // Off the UI thread from here (ConfigureAwait(false)): a slow wsmd never holds up the window; callers come back
        // to their own thread when they await this.
        if (method != HttpMethod.Get && BeforeAction != null) await BeforeAction().ConfigureAwait(false);
        try
        {
            using var cts = new CancellationTokenSource(timeoutMs);
            for (var attempt = 0; ; attempt++)
            {
                var token = ApiToken.Current;
                using var req = new HttpRequestMessage(method, path);
                if (body != null) req.Content = new StringContent(body, Encoding.UTF8, "text/plain");
                if (token != null) req.Headers.Authorization = new System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", token);
                using var r = await Http.SendAsync(req, cts.Token).ConfigureAwait(false);
                // 401 with a token that has changed since (wsmd restarted and wrote a new one): send it once more.
                if (r.StatusCode == System.Net.HttpStatusCode.Unauthorized && attempt == 0 && ApiToken.Reload() != token) continue;
                res.Status = (int)r.StatusCode;
                res.Raw = await r.Content.ReadAsStringAsync(cts.Token).ConfigureAwait(false);
                try { res.Json = JsonNode.Parse(res.Raw); } catch { res.Json = null; }
                break;
            }
        }
        // Refused: nothing accepted the connection (or it was reset). Anything else (a timeout): busy. Neither means
        // wsmd is gone; the lifecycle model asks whether its process exists.
        catch (HttpRequestException e) when (e.InnerException is System.Net.Sockets.SocketException) { res.Offline = true; res.Refused = true; }
        catch (HttpRequestException e) when (e.InnerException is IOException) { res.Offline = true; res.Refused = true; }
        catch { res.Offline = true; }                                                     // timed out waiting for the answer
        if (res.Offline) Offline?.Invoke(res);
        return res;
    }

    // Every unanswered request, from any page: the lifecycle host (LifecycleHost.cs) checks on wsmd at once,
    // so pages never have to say the service is down.
    public static event Action<ApiResult>? Offline;

    public static string IconUrl(string id, int px, string extra = "") =>
        $"{Base}/api/apps/icon?id={Uri.EscapeDataString(id)}&size={Math.Clamp(px, 16, 256)}{extra}";
}

// wsmd's API token (src/wsm-runtime/include/wsm/api_auth.hpp): 64 hex digits in %LOCALAPPDATA%\WSM\api-token, which
// only this Windows user can read. wsmd writes a new one each time it starts: read again when the file changes, and
// when wsmd answers 401.
public static class ApiToken
{
    public static string FilePath { get; set; } =
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WSM", "api-token");
    static readonly object gate = new();
    static string? token;
    static DateTime stamp = DateTime.MinValue;

    public static bool WellFormed(string? t) => t is { Length: 64 } && t.All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f');

    // The token to send (null: none yet; wsmd then answers 401 to everything but its health check and icons).
    public static string? Current
    {
        get
        {
            lock (gate)
            {
                DateTime now;
                try { now = File.Exists(FilePath) ? File.GetLastWriteTimeUtc(FilePath) : DateTime.MinValue; } catch { now = DateTime.MinValue; }
                if (now != stamp) { stamp = now; token = Read(); }
                return token;
            }
        }
    }

    public static string? Reload()
    {
        lock (gate)
        {
            try { stamp = File.Exists(FilePath) ? File.GetLastWriteTimeUtc(FilePath) : DateTime.MinValue; } catch { stamp = DateTime.MinValue; }
            token = Read();
            return token;
        }
    }

    // Shares write and delete, so wsmd can replace the file while it is open here.
    static string? Read()
    {
        try
        {
            using var f = new FileStream(FilePath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var r = new StreamReader(f);
            var t = r.ReadToEnd().Trim();
            return WellFormed(t) ? t : null;
        }
        catch { return null; }
    }
}

// Safe readers: wsmd's JSON is hand-written, so never trust a field's type.
public static class J
{
    public static JsonNode? N(this JsonNode? n, string k) => n is JsonObject o && o.TryGetPropertyValue(k, out var v) ? v : null;
    public static string? S(this JsonNode? n, string k) => n.N(k) is JsonValue v && v.TryGetValue(out string? s) ? s : null;
    public static bool B(this JsonNode? n, string k, bool def = false) => n.N(k) is JsonValue v && v.TryGetValue(out bool b) ? b : def;
    public static bool? Bn(this JsonNode? n, string k) => n.N(k) is JsonValue v && v.TryGetValue(out bool b) ? b : null;
    public static double D(this JsonNode? n, string k, double def = 0)
    {
        if (n.N(k) is not JsonValue v) return def;
        if (v.TryGetValue(out double d)) return d;
        if (v.TryGetValue(out long l)) return l;
        if (v.TryGetValue(out int i)) return i;
        return def;
    }
    public static int I(this JsonNode? n, string k, int def = 0) => (int)Math.Round(n.D(k, def));
    public static JsonArray? A(this JsonNode? n, string k) => n.N(k) as JsonArray;
    public static IEnumerable<JsonNode> Items(this JsonNode? n) => n is JsonArray a ? a.Where(x => x != null).Select(x => x!) : Enumerable.Empty<JsonNode>();
}

public static class Fmt
{
    public static string Gb(double mb) => $"{mb / 1024:0.#} GB";
    public static string GbMib(int mib) => mib % 1024 == 0 ? $"{mib / 1024} GB" : $"{mib / 1024.0:0.0} GB";
    public static string GbBytes(double b) => $"{b / 1e9:0.#} GB";
    public static string Bytes(double b) => b >= 1L << 30 ? $"{b / (1L << 30):0.0} GB" : $"{Math.Max(1, Math.Round(b / 1048576))} MB";
    public static string Minutes(int m) => m >= 120 ? $"{Math.Round(m / 60.0)} hours" : $"{m} minutes";
    public static string Uptime(double ms)
    {
        var m = (long)(ms / 60000);
        if (m < 1) return "Under 1 min";
        if (m < 60) return $"{m} min";
        var h = m / 60;
        return h < 48 ? $"{h} h {m % 60:00} min" : $"{h / 24} days";
    }
    public static string Res(string? s) => string.IsNullOrEmpty(s) ? "–" : s.Replace("x", " × ");
}
