#pragma once
// Connects AppLibraryService to wsmd's objects (included by wsmd.cpp only). Everything here is a call into code that
// already exists: the installer, the app registry, the runtime, the SSH session and the toast service.
#include <filesystem>
#include <mutex>
#include <string>

#include "app_library_service.hpp"
#include "wsm/app_installer.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/notify_service.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"

namespace wsm::runtime {

inline LibraryDeps library_deps(const std::string& wsm_root, RuntimeHost& runtime, WindowStreamer& streamer, AppRegistry& apps,
                                std::mutex& apps_mu, AppInstaller& installer, NotifyService& notify, std::string share_off_file) {
    LibraryDeps d;
    d.registry = [&apps, &apps_mu, wsm_root] {
        std::vector<library::RegApp> out;
        std::lock_guard<std::mutex> l(apps_mu);
        for (auto& a : apps.list()) {
            std::error_code ec;
            const std::string ico = wsm_root + "\\runtime\\apps\\icons\\" + a.id + ".ico";
            const std::filesystem::path p(ico);   // ANSI, as wsmd builds paths; the service takes UTF-8
            const auto u8 = p.u8string();
            out.push_back({a.id, a.name, a.version, a.bundle_path,
                           std::filesystem::exists(p, ec) ? std::string(reinterpret_cast<const char*>(u8.c_str()), u8.size()) : std::string()});
        }
        return out;
    };
    d.set_version = [&apps, &apps_mu](const std::string& id, const std::string& version) {
        std::lock_guard<std::mutex> l(apps_mu);
        AppBundleInfo info;
        if (!apps.find(id, info) || info.version == version) return;
        info.version = version;
        apps.upsert(info);
        apps.save();
    };
    d.mac_running = [&runtime] { return runtime.status().state == RtState::Running; };
    d.start_mac = [&runtime, &streamer](std::string& err) {
        const bool was_running = runtime.status().state == RtState::Running;
        if (!runtime.ensure_running(err)) return false;
        if (!was_running || !streamer.watching()) streamer.kick();
        for (int i = 0; i < 120; ++i) {   // as AppInstaller waits: up to about five minutes for a cold boot
            if (streamer.guest_exec("true", nullptr, 15000) == 0) return true;
            Sleep(2000);
        }
        err = "macOS did not respond";
        return false;
    };
    d.runtime_pid = [&runtime] { return runtime.status().pid; };
    d.guest_exec = [&streamer](const std::string& cmd, const std::function<void(const std::string&)>& on_line, int timeout_ms) {
        return streamer.guest_exec(cmd, nullptr, static_cast<uint32_t>(timeout_ms), on_line);
    };
    d.copy_to_guest = [&streamer](const std::string& local, const std::string& remote) { return streamer.copy_to_guest(local, remote); };
    d.copy_from_guest = [&streamer](const std::string& remote, const std::string& local) { return streamer.copy_from_guest(remote, local); };
    d.share_on = [share_off_file] { std::error_code ec; return !std::filesystem::exists(share_off_file, ec); };
    d.mount_share = [&streamer] { streamer.mount_share(); };
    d.install_file = [&installer](const std::string& path, bool open_after) { return installer.start(path, open_after); };
    d.install_builtin = [&installer](const std::string& app) { return installer.start_builtin(app, false); };
    d.install_status = [&installer] {
        const InstallStatus s = installer.status();
        library::InstallJob j;
        j.job = s.job; j.done = s.done; j.ok = s.ok; j.error = s.error; j.stage = s.stage; j.percent = s.percent; j.ids = s.app_ids;
        return j;
    };
    d.toast = [&notify](const std::string& title, const std::string& body) { std::string err; notify.test_toast(title, body, "", err); };
    return d;
}

}  // namespace wsm::runtime
