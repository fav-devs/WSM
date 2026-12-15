#pragma once
// The app library on Windows (docs/app-library.md): the "Mac Apps" Start menu folder kept in step with the installed apps,
// Explorer's "Add to WSM" and file types (HKCU only), the updater's timer, and the /api/library/*, /api/settings/integration
// and /api/guest/config endpoints, each request on a thread of its own (a check or an install waits on macOS).
// The logic is in wsm/app_library_api.hpp; this file is the Windows half. wsmd wires it to its objects with
// app_library_wiring.hpp, so this file needs none of their headers.
#include <winsock2.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wsm/app_library_api.hpp"

namespace wsm::runtime {

struct LibraryDeps {
    std::function<std::vector<library::RegApp>()> registry;                      // installed apps (icon: the .ico on Windows, UTF-8)
    std::function<void(const std::string& id, const std::string& version)> set_version;
    std::function<bool()> mac_running;
    std::function<bool(std::string& err)> start_mac;                             // boots or resumes, waits until it answers
    std::function<uint32_t()> runtime_pid;                                       // changes when macOS restarts
    std::function<int(const std::string& cmd, const std::function<void(const std::string&)>& on_line, int timeout_ms)> guest_exec;
    std::function<bool(const std::string& local, const std::string& remote_rel)> copy_to_guest;
    std::function<bool(const std::string& remote, const std::string& local)> copy_from_guest;
    std::function<bool()> share_on;                                              // Windows drives at ~/Windows in macOS
    std::function<void()> mount_share;
    std::function<uint64_t(const std::string& path, bool open_after)> install_file;
    std::function<uint64_t(const std::string& guest_app)> install_builtin;
    std::function<library::InstallJob()> install_status;
    std::function<void(const std::string& title, const std::string& body)> toast;
};

class AppLibraryService : public library::Host {
public:
    // root: the WSM folder (ANSI, as wsmd has it). Shortcuts and Explorer's commands run wsmlaunch.exe beside wsmd.exe.
    AppLibraryService(std::string root, LibraryDeps deps);
    ~AppLibraryService() override;

    // Loads the library, applies Explorer's entries, fills the Start menu folder and starts the timer.
    void start();
    // Takes the request (and the socket) when the path is one of the library's; false otherwise. `path` may hold a query.
    bool take(SOCKET client, const std::string& request, const std::string& method, const std::string& path);
    // Reconcile the Start menu soon (after an install or a removal outside the library).
    void apps_changed() override;

    // library::Host
    std::vector<library::RegApp> registry() override { return d_.registry(); }
    void set_registry_version(const std::string& id, const std::string& version) override { d_.set_version(id, version); }
    bool mac_running() override { return d_.mac_running(); }
    bool start_mac(std::string& err) override { return d_.start_mac(err); }
    bool push_helpers(std::string& err) override;
    int guest(const std::string& sh, const std::function<void(const std::string&)>& on_line, int timeout_ms) override;
    bool stage_file(const std::string& windows_path, std::string& guest_path, std::string& err) override;
    bool fetch_icon(const std::string& guest_png, const std::string& local_png) override;
    std::string icon_cache_path(const std::string& sha, size_t index) override;
    std::string sha256_file(const std::string& windows_path) override;
    bool file_exists(const std::string& windows_path) override;
    uint64_t install_file(const std::string& windows_path, bool open_after, std::string& err) override;
    uint64_t install_builtin(const std::string& guest_app, std::string& err) override;
    library::InstallJob install_status() override { return d_.install_status(); }
    void integration_changed() override;
    void notify(const std::string& title, const std::string& body) override { if (d_.toast) d_.toast(title, body); }
    bool save(const std::string& store_json) override;
    int64_t now_ms() override;
    int local_minutes() override;
    void sleep_ms(int ms) override;

    // The Start menu and Explorer work, on the timer thread (COM, STA). Public for `wsm` diagnostics.
    int reconcile_shortcuts();          // number of shortcuts changed
    bool apply_registry(std::string& err);

private:
    void timer_loop();
    void serve(SOCKET client, std::string request, std::string method, std::string path);

    std::string root_, launcher_;   // launcher_: UTF-8
    LibraryDeps d_;
    std::unique_ptr<library::Library> lib_;
    std::mutex save_mu_;
    std::mutex push_mu_;
    uint32_t pushed_pid_ = 0;
    std::atomic<bool> stop_{false};
    std::mutex wake_mu_;
    std::condition_variable wake_cv_;
    bool want_reconcile_ = false, want_registry_ = false;
    std::thread timer_;
    std::atomic<int> threads_{0};
};

}  // namespace wsm::runtime
