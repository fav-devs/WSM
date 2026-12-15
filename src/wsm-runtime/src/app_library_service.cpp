// The app library's Windows half (docs/app-library.md). See app_library_service.hpp.
#include "app_library_service.hpp"

#include <winsock2.h>
#include <windows.h>
#include <shlobj.h>
#include <objbase.h>
#include <wrl/client.h>
#include <propkey.h>
#include <propvarutil.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include "wsm/guest_drop.hpp"
#include "wsm/local_origin.hpp"
#include "wsm/sha256.hpp"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "propsys.lib")

namespace wsm::runtime {
bool png_to_ico(const std::string& png_path, const std::string& ico_path);   // app_installer.cpp

namespace fs = std::filesystem;
namespace lib = wsm::library;

namespace {

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
fs::path upath(const std::string& utf8_path) { return fs::path(wide(utf8_path)); }

fs::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = p;
    CoTaskMemFree(p);
    return out;
}

// ---------------------------------------------------------------- shortcuts

struct LinkInfo { std::wstring target, args, icon, description; };

bool read_link(const fs::path& lnk, LinkInfo& out) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    if (FAILED(link.As(&persist)) || FAILED(persist->Load(lnk.wstring().c_str(), STGM_READ))) return false;
    std::vector<wchar_t> target(32768), args(4096), icon(MAX_PATH * 2), desc(1024);
    int icon_index = 0;
    if (FAILED(link->GetPath(target.data(), static_cast<int>(target.size()), nullptr, SLGP_RAWPATH))) return false;
    if (FAILED(link->GetArguments(args.data(), static_cast<int>(args.size())))) return false;
    if (FAILED(link->GetIconLocation(icon.data(), static_cast<int>(icon.size()), &icon_index))) icon[0] = 0;
    if (FAILED(link->GetDescription(desc.data(), static_cast<int>(desc.size())))) desc[0] = 0;
    out = {target.data(), args.data(), icon.data(), desc.data()};
    return true;
}

// The same shortcut AppInstaller makes (shell_integration.cpp): wsmlaunch.exe "<bundle id>", the app's icon, and the
// app's own taskbar identity WSM.App.<bundle id>.
bool write_link(const fs::path& lnk, const std::wstring& launcher, const std::string& name, const std::string& id, const std::string& ico) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    link->SetPath(launcher.c_str());
    link->SetWorkingDirectory(fs::path(launcher).parent_path().wstring().c_str());
    link->SetArguments(wide("\"" + id + "\"").c_str());
    link->SetDescription(wide(name).c_str());
    std::error_code ec;
    if (!ico.empty() && fs::exists(upath(ico), ec)) link->SetIconLocation(wide(ico).c_str(), 0);
    Microsoft::WRL::ComPtr<IPropertyStore> props;
    if (SUCCEEDED(link.As(&props))) {
        PROPVARIANT pv;
        const std::wstring aumid = wide("WSM.App." + id);
        if (SUCCEEDED(InitPropVariantFromString(aumid.c_str(), &pv))) {
            props->SetValue(PKEY_AppUserModel_ID, pv);
            PropVariantClear(&pv);
            props->Commit();
        }
    }
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    return SUCCEEDED(link.As(&persist)) && SUCCEEDED(persist->Save(lnk.wstring().c_str(), TRUE));
}

// Our shortcuts in a folder: wsmlaunch.exe with one quoted bundle id. Anything else (other programs, WSM's own
// "macOS (full session)" with --full-session) is not listed, so it is never touched.
void list_ours(const fs::path& dir, const std::string& where, const std::wstring& launcher, std::vector<lib::OurLink>& out) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || _wcsicmp(it->path().extension().wstring().c_str(), L".lnk") != 0) continue;
        LinkInfo li;
        if (!read_link(it->path(), li) || _wcsicmp(li.target.c_str(), launcher.c_str()) != 0) continue;
        const std::string args = utf8(li.args);
        if (args.size() < 3 || args.front() != '"' || args.back() != '"') continue;
        const std::string id = args.substr(1, args.size() - 2);
        if (!lib::bundle_id_ok(id)) continue;
        out.push_back({where, utf8(it->path().filename().wstring()), id, utf8(li.icon), utf8(li.description)});
    }
}

// ---------------------------------------------------------------- registry (HKCU only)

bool reg_get(const std::string& key, std::wstring& value) {
    HKEY k{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, wide(key).c_str(), 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[1024]{}; DWORD type = 0, size = sizeof(buf) - sizeof(wchar_t);
    const bool ok = RegQueryValueExW(k, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(buf), &size) == ERROR_SUCCESS && type == REG_SZ;
    RegCloseKey(k);
    if (ok) value = buf;
    return ok;
}
bool reg_set(const std::string& key, const std::string& name, const std::string& value) {
    HKEY k{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, wide(key).c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    const std::wstring v = wide(value);
    const LONG r = RegSetValueExW(k, name.empty() ? nullptr : wide(name).c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()),
                                  static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

std::string response(int code, const std::string& body) {
    const char* status = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 403 ? "Forbidden" : code == 404 ? "Not Found"
                       : code == 405 ? "Method Not Allowed" : code == 409 ? "Conflict" : code == 503 ? "Service Unavailable" : code == 504 ? "Gateway Timeout" : "Error";
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << status << "\r\nContent-Type: application/json\r\n"
      << "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\nAccess-Control-Allow-Headers: Content-Type\r\n"
      << "Content-Length: " << body.size() << "\r\nConnection: close\r\n\r\n" << body;
    return o.str();
}
void send_all(SOCKET s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        const int n = send(s, data.data() + off, static_cast<int>(std::min<size_t>(data.size() - off, 1 << 20)), 0);
        if (n <= 0) return;
        off += static_cast<size_t>(n);
    }
}

bool ours(const std::string& path) {
    return path == "/api/library" || path.rfind("/api/library/", 0) == 0 || path == "/api/settings/integration" ||
           path == "/api/guest/config" || path == "/api/guest/config/job" || path == "/api/guest/settings";
}

}  // namespace

AppLibraryService::AppLibraryService(std::string root, LibraryDeps deps) : root_(std::move(root)), d_(std::move(deps)) {
    wchar_t me[MAX_PATH]{};
    GetModuleFileNameW(nullptr, me, MAX_PATH);
    launcher_ = utf8((fs::path(me).parent_path() / L"wsmlaunch.exe").wstring());   // beside wsmd.exe, like shell_integration.cpp
    lib_ = std::make_unique<lib::Library>(*this);
}

AppLibraryService::~AppLibraryService() {
    stop_ = true;
    { std::lock_guard<std::mutex> l(wake_mu_); }
    wake_cv_.notify_all();
    if (timer_.joinable()) timer_.join();
    lib_->wait_idle();
}

void AppLibraryService::start() {
    std::ifstream f(fs::path(root_ + "\\runtime\\config\\app-library.json"), std::ios::binary);
    if (f) { std::stringstream s; s << f.rdbuf(); lib_->load(s.str()); }
    { std::lock_guard<std::mutex> l(wake_mu_); want_reconcile_ = want_registry_ = true; }
    timer_ = std::thread([this] { timer_loop(); });
}

void AppLibraryService::apps_changed() {
    { std::lock_guard<std::mutex> l(wake_mu_); want_reconcile_ = true; }
    wake_cv_.notify_all();
}
void AppLibraryService::integration_changed() {
    { std::lock_guard<std::mutex> l(wake_mu_); want_reconcile_ = want_registry_ = true; }
    wake_cv_.notify_all();
}

// The Start menu and Explorer work happens here, on one STA thread. It also notices installs and removals made outside the
// library (Explorer double-click, `wsm remove`): the app list is compared every 20 s, and the folder is checked fully every 6 h.
void AppLibraryService::timer_loop() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::string last_apps;
    auto apps_key = [this] {
        std::string k;
        for (auto& a : d_.registry()) k += a.id + "\t" + a.name + "\t" + a.icon + "\n";
        return k;
    };
    auto last_tick = std::chrono::steady_clock::now() - std::chrono::minutes(10);
    auto last_full = std::chrono::steady_clock::now();
    while (!stop_) {
        bool reconcile = false, registry = false;
        {
            std::unique_lock<std::mutex> l(wake_mu_);
            wake_cv_.wait_for(l, std::chrono::seconds(20), [&] { return stop_ || want_reconcile_ || want_registry_; });
            if (stop_) break;
            reconcile = want_reconcile_; registry = want_registry_;
            want_reconcile_ = want_registry_ = false;
        }
        try {
            if (registry) { std::string err; if (!apply_registry(err)) std::fprintf(stderr, "[wsmd] Explorer integration: %s\n", err.c_str()); }
            const std::string key = apps_key();
            const auto now = std::chrono::steady_clock::now();
            if (reconcile || key != last_apps || now - last_full > std::chrono::hours(6)) {
                reconcile_shortcuts();
                last_apps = key; last_full = now;
            }
            if (now - last_tick > std::chrono::minutes(5)) { lib_->tick(); last_tick = now; }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[wsmd] app library: %s\n", e.what());
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

int AppLibraryService::reconcile_shortcuts() {
    const fs::path programs = known_folder(FOLDERID_Programs), desktop = known_folder(FOLDERID_Desktop);
    if (programs.empty()) return 0;
    const lib::Integration in = lib_->integration();
    const std::string made = lib_->store().shortcut_folder_made;
    const std::wstring launcher = wide(launcher_);
    std::vector<lib::OurLink> have;
    list_ours(programs, "top", launcher, have);
    if (!in.start_menu_folder.empty()) list_ours(programs / wide(in.start_menu_folder), "folder", launcher, have);
    for (const std::string& old : {made, std::string("WSM Apps")})
        if (!old.empty() && old != in.start_menu_folder) list_ours(programs / wide(old), "old:" + old, launcher, have);
    list_ours(desktop, "desktop", launcher, have);

    std::vector<lib::ShortcutApp> apps;
    for (auto& a : d_.registry()) apps.push_back({a.id, a.name.empty() ? a.id : a.name, a.icon});
    const auto plan = lib::plan_shortcuts(apps, in, have);

    auto dir_of = [&](const std::string& where) {
        if (where == "top") return programs;
        if (where == "desktop") return desktop;
        if (where == "folder") return programs / wide(in.start_menu_folder);
        return programs / wide(where.substr(4));   // old:<name>
    };
    int changed = 0;
    std::error_code ec;
    for (auto& a : plan) {
        const fs::path dir = dir_of(a.where);
        if (dir.empty()) continue;
        if (a.op == "remove") { if (fs::remove(dir / wide(a.file), ec)) ++changed; }
        else if (a.op == "remove-folder") { if (fs::is_empty(dir, ec) && fs::remove(dir, ec)) ++changed; }   // only when nothing else is left in it
        else {
            fs::create_directories(dir, ec);
            const fs::path lnk = dir / wide(a.file);
            if (a.op == "create" && fs::exists(lnk, ec)) {
                LinkInfo li;   // someone else's shortcut of the same name: leave it
                if (!read_link(lnk, li) || _wcsicmp(li.target.c_str(), launcher.c_str()) != 0) continue;
            }
            if (write_link(lnk, launcher, a.name, a.id, a.icon)) ++changed;
        }
    }
    if (made != in.start_menu_folder) lib_->set_shortcut_folder_made(in.start_menu_folder);
    if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return changed;
}

bool AppLibraryService::apply_registry(std::string& err) {
    bool ok = true;
    for (auto& op : lib::plan_registry(lib_->integration(), launcher_)) {
        if (op.op == "set") {
            // An extension's default belongs to whoever set it: WSM claims it only when it is free or already WSM's.
            if (op.name.empty() && op.key.rfind("Software\\Classes\\.", 0) == 0) {
                std::wstring cur;
                if (reg_get(op.key, cur) && !cur.empty() && cur.rfind(L"WSM.", 0) != 0) continue;
            }
            if (!reg_set(op.key, op.name, op.value)) { ok = false; err = "could not write HKCU\\" + op.key; }
        } else if (op.op == "delete-tree") {
            const LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, wide(op.key).c_str());
            if (r == ERROR_SUCCESS) RegDeleteKeyW(HKEY_CURRENT_USER, wide(op.key).c_str());
        } else if (op.op == "unclaim") {
            std::wstring cur;
            if (reg_get(op.key, cur) && cur == wide(op.value)) {
                HKEY k{};
                if (RegOpenKeyExW(HKEY_CURRENT_USER, wide(op.key).c_str(), 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
                    RegDeleteValueW(k, nullptr);
                    RegCloseKey(k);
                }
            }
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

// ---------------------------------------------------------------- library::Host

bool AppLibraryService::push_helpers(std::string& err) {
    std::lock_guard<std::mutex> l(push_mu_);
    const uint32_t pid = d_.runtime_pid ? d_.runtime_pid() : 0;
    if (pid != 0 && pid == pushed_pid_) return true;   // already there since macOS last started
    d_.guest_exec("mkdir -p ~/Library/Caches/WSM/lib ~/Library/Caches/WSM/icons/inspect", {}, 20000);
    const std::string agent = root_ + "\\src\\wsm-guest\\agent\\";
    for (const char* f : {"wsm-lib-common.sh", "wsm-lib-inspect.sh", "wsm-lib-meta.sh", "wsm-lib-pkg.sh", "wsm-lib-update.sh", "wsm-guest-config.sh"})
        if (!d_.copy_to_guest(agent + f, std::string("Library/Caches/WSM/lib/") + f)) { err = std::string("copying ") + f + " failed"; return false; }
    if (!d_.copy_to_guest(agent + "wsm-install.sh", "Library/Caches/WSM/wsm-install.sh")) { err = "copying wsm-install.sh failed"; return false; }
    pushed_pid_ = pid;
    return true;
}

int AppLibraryService::guest(const std::string& sh, const std::function<void(const std::string&)>& on_line, int timeout_ms) {
    // ssh gets an ANSI command line: the command travels base64-encoded, so names in any script arrive unchanged.
    return d_.guest_exec("printf %s " + guest_command_base64(sh) + " | base64 -D | sh", on_line, timeout_ms);
}

bool AppLibraryService::stage_file(const std::string& windows_path, std::string& guest_path, std::string& err) {
    const std::wstring w = wide(windows_path);
    if (d_.share_on && d_.share_on()) {
        guest_path = guestdrop::guest_path_of_windows(w);
        if (!guest_path.empty()) { if (d_.mount_share) d_.mount_share(); return true; }
    }
    // Not shared: copied into the inbox under an ASCII name (scp's command line is ANSI); the inspect deletes nothing, so
    // the copy is replaced by the next one of the same name.
    std::error_code ec;
    if (fs::is_directory(w, ec)) { err = "folders can only be opened while Windows drives are shared with macOS"; return false; }
    std::string safe = guestdrop::safe_name(utf8(fs::path(w).filename().wstring()));
    if (safe.empty()) safe = "file";
    std::string local = windows_path;
    bool ascii = true;
    for (unsigned char c : windows_path) if (c >= 0x80) ascii = false;
    fs::path staged;
    if (!ascii) {
        const fs::path dir = fs::path(root_ + "\\cache\\tmp\\wsm-import");
        fs::create_directories(dir, ec);
        staged = dir / (L"inspect-" + std::to_wstring(GetTickCount64()) + fs::path(w).extension().wstring());
        if (!CreateHardLinkW(staged.wstring().c_str(), w.c_str(), nullptr) && !CopyFileExW(w.c_str(), staged.wstring().c_str(), nullptr, nullptr, nullptr, 0)) {
            err = "the file couldn't be prepared for copying"; return false;
        }
        local = staged.string();
    }
    d_.guest_exec("mkdir -p ~/Library/Caches/WSM/inbox", {}, 20000);
    const bool ok = d_.copy_to_guest(local, "Library/Caches/WSM/inbox/" + safe);
    if (!staged.empty()) fs::remove(staged, ec);
    if (!ok) { err = "the copy into macOS failed"; return false; }
    guest_path = "$HOME/Library/Caches/WSM/inbox/" + safe;
    return true;
}

// The icon as an .ico (the confirmation dialog and the Manager show it), made from the PNG Finder renders in macOS.
bool AppLibraryService::fetch_icon(const std::string& guest_png, const std::string& local_ico) {
    std::error_code ec;
    fs::create_directories(fs::path(local_ico).parent_path(), ec);
    const std::string png = local_ico.substr(0, local_ico.size() - 4) + ".png";
    return d_.copy_from_guest(guest_png, png) && png_to_ico(png, local_ico);
}

std::string AppLibraryService::icon_cache_path(const std::string& sha, size_t index) {
    return root_ + "\\cache\\inspect\\" + sha.substr(0, 16) + "-" + std::to_string(index) + ".ico";
}

std::string AppLibraryService::sha256_file(const std::string& windows_path) {
    std::error_code ec;
    const fs::path p = upath(windows_path);
    if (!fs::is_regular_file(p, ec)) return "";   // an .app folder: no checksum, so it is inspected every time
    std::ifstream f(p, std::ios::binary);
    if (!f) return "";
    wsm::sha256::Hasher h;
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        if (f.gcount() > 0) h.update(buf.data(), static_cast<size_t>(f.gcount()));
    }
    return h.hex();
}

bool AppLibraryService::file_exists(const std::string& windows_path) {
    std::error_code ec;
    return !windows_path.empty() && fs::exists(upath(windows_path), ec);
}

uint64_t AppLibraryService::install_file(const std::string& windows_path, bool open_after, std::string& err) {
    const uint64_t job = d_.install_file(windows_path, open_after);
    if (!job) err = "another install is running";
    return job;
}
uint64_t AppLibraryService::install_builtin(const std::string& guest_app, std::string& err) {
    const uint64_t job = d_.install_builtin(guest_app);
    if (!job) err = "another install is running";
    return job;
}

bool AppLibraryService::save(const std::string& store_json) {
    std::lock_guard<std::mutex> l(save_mu_);
    const fs::path target = fs::path(root_ + "\\runtime\\config\\app-library.json");   // root: ANSI, as wsmd has it
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return false; f << store_json; if (!f.flush()) return false; }
    return MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

int64_t AppLibraryService::now_ms() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}
int AppLibraryService::local_minutes() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    return t.wHour * 60 + t.wMinute;
}
void AppLibraryService::sleep_ms(int ms) { Sleep(static_cast<DWORD>(ms)); }

// ---------------------------------------------------------------- HTTP

void AppLibraryService::serve(SOCKET client, std::string request, std::string method, std::string path) {
    const auto body_at = request.find("\r\n\r\n");
    const std::string body = body_at == std::string::npos ? std::string() : request.substr(body_at + 4);
    const auto q = path.find('?');
    const std::string query = q == std::string::npos ? "" : path.substr(q + 1);
    path = path.substr(0, q);
    int code = 404; std::string json = "{\"ok\":false,\"error\":\"not_found\"}";
    try {
        if (!lib_->handle(method, path, query, body, code, json)) { code = 404; json = "{\"ok\":false,\"error\":\"not_found\"}"; }
    } catch (const std::exception& e) {
        code = 500; json = "{\"ok\":false,\"error\":" + mj::quote(std::string("internal error: ") + e.what()) + "}";
    }
    send_all(client, response(code, json));
    shutdown(client, SD_SEND);
    closesocket(client);
}

bool AppLibraryService::take(SOCKET client, const std::string& request, const std::string& method, const std::string& path) {
    if (!ours(path.substr(0, path.find('?')))) return false;
    if (method == "OPTIONS") { send_all(client, response(200, "")); closesocket(client); return true; }
    // These install software and run scripts in macOS: never for a web page (wsmd answers any origin with CORS *).
    if (!wsm::http::origin_is_local(wsm::http::origin_of(request))) {
        send_all(client, response(403, "{\"ok\":false,\"error\":\"requests from web pages are refused\"}"));
        closesocket(client);
        return true;
    }
    if (threads_.load() >= 8) {
        send_all(client, response(503, "{\"ok\":false,\"error\":\"busy\"}"));
        closesocket(client);
        return true;
    }
    ++threads_;
    try {
        std::thread([=, this] { serve(client, request, method, path); --threads_; }).detach();
    } catch (...) {
        --threads_;
        send_all(client, response(503, "{\"ok\":false,\"error\":\"busy\"}"));
        closesocket(client);
    }
    return true;
}

}  // namespace wsm::runtime
