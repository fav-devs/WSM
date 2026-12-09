#pragma once
#include <windows.h>
#include <winternl.h>
#include "wsmfs/ssh_transport.hpp"
#include "wsmfs/sftp.hpp"
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

namespace wsmfs {

struct Entry {
    std::string remote;      // exact guest name
    std::wstring local;      // Windows component
    Attrs a;                 // attributes (of the target for symlinks)
    bool symlink = false;
};

struct Config {
    std::filesystem::path root;             // %USERPROFILE%\WSM-Mac
    std::filesystem::path icon;
    std::string guest_root = "/Users/wsm";
    SshOptions ssh;
    int poll_ms = 5000;                     // remote change polling period (only populated folders)
    int relist_s = 30;                      // periodic full relist of hot folders (file edits don't touch dir mtime)
    int upload_debounce_ms = 1500;
    // Top-level guest names that are network mounts (WSM's WebDAV share "Windows"). stat() on a wedged mount blocks
    // 90 s and sftp-server's READDIR stats every entry, so these are hidden and the guest root is listed without READDIR.
    std::vector<std::string> guest_skip_names = {"Windows"};
    int window = 48;                        // outstanding SFTP read/write requests per transfer
};

void logf(const char* fmt, ...);
void set_log_file(const std::filesystem::path& p, bool echo);

// Hook for a future guest-side fsevents helper: push "this guest directory changed" to the provider.
struct RemoteChangeSink { virtual ~RemoteChangeSink() = default; virtual void remote_dir_changed(const std::string& guest_dir) = 0; };

class Provider : public RemoteChangeSink {
public:
    explicit Provider(Config c);
    ~Provider();
    bool start(std::wstring& err);
    void stop();
    bool running() const { return running_.load(); }
    void remote_dir_changed(const std::string& guest_dir) override;   // thread-safe
    Session& session() { return *session_; }
    std::string status_json();

    // Cloud Files callbacks (public so the C callbacks can reach them).
    struct Cb;
private:
    friend struct Cb;
    struct DirState { std::chrono::steady_clock::time_point last_relist, last_activity; std::chrono::steady_clock::time_point last_check; uint32_t mtime = 0; uint64_t size = 0; bool known = false, recheck = false; };

    // path helpers
    std::wstring rel_from_normalized(const wchar_t* normalized) const;
    std::filesystem::path local_path(const std::wstring& rel) const { return rel.empty() ? cfg_.root : cfg_.root / rel; }
    int resolve_remote(Client& c, const std::wstring& rel, bool final_may_be_missing, bool allow_final_symlink, std::string& out, Attrs* attrs);
    int list_guest(Client& c, const std::string& dir, std::vector<DirEntry>& out);
    int list_mapped(Client& c, const std::string& remote_dir, size_t local_dir_len, std::vector<Entry>& out);

    // callbacks
    void on_fetch_placeholders(const void* info, const void* params);
    void on_fetch_data(const void* info, const void* params);
    void on_cancel_fetch(const void* info, const void* params);
    void on_delete(const void* info, const void* params);
    void on_rename(const void* info, const void* params);

    // local -> remote
    void watcher_loop();
    void uploader_loop();
    void process_local_change(const std::wstring& rel, int& retry);
    int upload_file(Client& c, const std::wstring& rel, const std::string& remote_parent, const std::string& remote_name,
                    bool have_base, uint64_t base_size, uint32_t base_mtime, uint64_t& out_size, uint32_t& out_mtime, bool& conflicted, std::string& final_name);
    // remote -> local
    void poller_loop();
    bool refresh_dir(Client& c, const std::wstring& rel);
    void touch_dir(const std::wstring& rel);
    void suppress(const std::wstring& rel);
    bool suppressed(const std::wstring& rel);
    void queue_local(const std::wstring& rel, int delay_ms);

    Config cfg_;
    std::unique_ptr<Session> session_;
    std::wstring root_norm_, sync_id_;
    std::atomic<bool> running_{false};
    long long conn_key_ = 0;       // CF_CONNECTION_KEY.Internal
    HANDLE stop_ev_ = nullptr;
    std::thread watcher_, uploader_, poller_;
    HANDLE dir_handle_ = INVALID_HANDLE_VALUE;
    std::mutex mu_;                                          // guards the maps below
    std::map<std::wstring, std::chrono::steady_clock::time_point> pending_;  // rel -> due time
    std::map<std::wstring, std::chrono::steady_clock::time_point> suppressed_;
    std::map<std::wstring, DirState> dirs_;                  // populated dirs by rel
    std::set<std::wstring> busy_;                            // lower-case rels being uploaded right now
    std::map<std::wstring, int> retries_;
    std::map<std::wstring, std::pair<uint64_t, uint32_t>> last_upload_;   // rel -> remote (size, mtime) after an upload not yet marked in-sync
    struct Job { std::wstring rel; uint64_t off, end; std::shared_ptr<std::atomic<bool>> cancel; };
    std::vector<Job> jobs_;
    std::set<std::string> logged_skips_;
    std::atomic<uint64_t> n_hydrated_{0}, n_uploaded_{0}, n_conflicts_{0}, n_listed_{0};
    std::string last_error_;
};

}  // namespace wsmfs
