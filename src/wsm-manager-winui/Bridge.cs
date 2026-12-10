using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
namespace WsmManager;

// The macOS runtime password and the full-session password never travel through wsmd's HTTP API (any local
// page can reach it). The WebView2 launcher reads and changes them in-process (wsm_manager_launcher.cpp);
// this app calls the same C++ code (runtime_password.cpp, session_secret.cpp) through wsm_manager_bridge.dll.
public static class Bridge
{
    const string Dll = "wsm_manager_bridge.dll";
    static readonly object gate = new();
    static bool busy;

    static Bridge()
    {
        NativeLibrary.SetDllImportResolver(typeof(Bridge).Assembly, (name, asm, path) =>
        {
            if (name != Dll) return IntPtr.Zero;
            var here = AppContext.BaseDirectory;
            foreach (var dir in new[] { here, Path.GetDirectoryName(here.TrimEnd('\\', '/')) ?? here, Path.Combine(WsmRoot.Path, "bin") })
                if (NativeLibrary.TryLoad(Path.Combine(dir, Dll), out var h)) return h;
            return IntPtr.Zero;
        });
    }

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_version();
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_runtime_password_pending();
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_runtime_password_read(byte[] pw, int pwCap, byte[] err, int errCap);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_runtime_password_reconcile(byte[] err, int errCap);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_runtime_password_change(byte[] pw, byte[] err, int errCap);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)] static extern int wsm_bridge_session_password_read(byte[] pw, int pwCap, byte[] err, int errCap);

    public static bool Available
    {
        get { try { return wsm_bridge_version() >= 1; } catch { return false; } }
    }

    static string Text(byte[] b) { int n = Array.IndexOf(b, (byte)0); return Encoding.UTF8.GetString(b, 0, n < 0 ? b.Length : n); }

    // Wakes (resumes or boots) macOS so a password change never fails only because it was resting.
    static Task Wake() => Api.Post("/api/vm/start", "", Api.Slow);

    public record Result(bool Ok, string Value);

    public static async Task<Result> GetRuntimePassword()
    {
        lock (gate) { if (busy) return new(false, "A password change is in progress."); busy = true; }
        try
        {
            bool pending = await Task.Run(() => wsm_bridge_runtime_password_pending() != 0);
            if (pending)
            {
                // An earlier change was interrupted: ask macOS which password it accepts first (needs SSH).
                await Wake();
                var err = new byte[1024];
                if (await Task.Run(() => wsm_bridge_runtime_password_reconcile(err, err.Length)) == 0) return new(false, Text(err));
            }
            return await Task.Run(() =>
            {
                var pw = new byte[512]; var err = new byte[1024];
                try { return wsm_bridge_runtime_password_read(pw, pw.Length, err, err.Length) != 0 ? new Result(true, Text(pw)) : new Result(false, Text(err)); }
                finally { Array.Clear(pw); }
            });
        }
        catch (Exception e) when (e is DllNotFoundException or EntryPointNotFoundException) { return new(false, "This WSM install can't show the password here."); }
        finally { lock (gate) busy = false; }
    }

    public static async Task<Result> ChangeRuntimePassword(string password)
    {
        foreach (var c in password) if (c < 32 || c > 126) return new(false, "Use standard printable characters without line breaks.");
        lock (gate) { if (busy) return new(false, "A password change is already in progress."); busy = true; }
        var bytes = Encoding.ASCII.GetBytes(password + "\0");
        try
        {
            await Wake();
            return await Task.Run(() =>
            {
                var err = new byte[1024];
                return wsm_bridge_runtime_password_change(bytes, err, err.Length) != 0 ? new Result(true, "") : new Result(false, Text(err));
            });
        }
        catch (Exception e) when (e is DllNotFoundException or EntryPointNotFoundException) { return new(false, "This WSM install can't change the password here."); }
        catch { return new(false, "The password change stopped unexpectedly. Check the runtime and any pending password file before retrying."); }
        finally { Array.Clear(bytes); lock (gate) busy = false; }
    }

    public static async Task<Result> GetFullSessionPassword()
    {
        try
        {
            return await Task.Run(() =>
            {
                var pw = new byte[512]; var err = new byte[1024];
                try { return wsm_bridge_session_password_read(pw, pw.Length, err, err.Length) != 0 ? new Result(true, Text(pw)) : new Result(false, Text(err)); }
                finally { Array.Clear(pw); }
            });
        }
        catch (Exception e) when (e is DllNotFoundException or EntryPointNotFoundException) { return new(false, "This WSM install can't show the password here."); }
    }
}
