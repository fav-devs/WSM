using System.Net.Http;
using System.Text;
using System.Text.Json.Nodes;
namespace WsmManager;
// Talks to wsmd on 127.0.0.1:17421, the same endpoints the web Manager uses.
public static class Api
{
    static readonly HttpClient Http = new() { BaseAddress = new Uri("http://127.0.0.1:17421"), Timeout = TimeSpan.FromSeconds(6) };
    public static async Task<JsonNode?> GetAsync(string path)
    {
        try { return JsonNode.Parse(await Http.GetStringAsync(path)); } catch { return null; }
    }
    public static async Task<JsonNode?> PostAsync(string path, string body = "")
    {
        try
        {
            var r = await Http.PostAsync(path, new StringContent(body, Encoding.UTF8, "application/json"));
            var t = await r.Content.ReadAsStringAsync();
            try { return JsonNode.Parse(t) ?? new JsonObject { ["ok"] = r.IsSuccessStatusCode }; } catch { return new JsonObject { ["ok"] = r.IsSuccessStatusCode, ["raw"] = t }; }
        }
        catch { return null; }
    }
}
