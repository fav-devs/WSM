#pragma once
// MacVolume: the WinFsp file system that shows the Mac's exports as a Windows drive, on top of FuseClient. Windows
// only (needs WinFsp's headers and DLL). Design notes: docs/mac-in-windows.md, "Stage 4".
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "wsm/macfs/fs_mapping.hpp"
#include "wsm/macfs/fuse_client.hpp"

namespace wsm::macfs {

struct VolumeOptions {
    std::wstring mount = L"M:";      // "X:" or a folder that does not exist yet (WinFsp creates it)
    bool read_only = false;
    bool hide_dotfiles = true;       // FILE_ATTRIBUTE_HIDDEN on ".name"
    bool change_feed = true;         // the Mac sends change events (false in loopback mode)
    bool root_is_exports = true;     // the root holds only the exports (fixed names); false in loopback mode
    std::wstring label = L"Mac";
    uint32_t file_info_timeout_ms = 1000;   // how long the Windows kernel may cache attributes and listings
};

struct VolumeStats {
    uint64_t opens = 0, reads = 0, writes = 0, bytes_read = 0, bytes_written = 0, notifications = 0, rescans = 0;
};

class MacVolume {
public:
    MacVolume(FuseClient& c, VolumeOptions o);
    ~MacVolume();
    MacVolume(const MacVolume&) = delete;
    MacVolume& operator=(const MacVolume&) = delete;

    // Creates the WinFsp volume, mounts it and starts the dispatcher. Returns an NTSTATUS (0 = mounted); err says what
    // failed in words.
    uint32_t start(std::string& err);
    void stop();
    bool mounted() const { return fs_ != nullptr; }

    // The Mac's change feed (called on the reverse channel's pump thread: only invalidates and queues).
    // kind: 1 = the object at path changed, 2 = anything under path, 3 = everything.
    void on_change(const std::string& mac_path, uint32_t kind);
    // Absolute Mac paths of the exports, for symlinks with absolute targets ("Home" -> "/Users/x").
    void set_export_roots(std::vector<ExportRoot> roots);

    VolumeStats stats() const;

    struct Impl;   // the WinFsp callbacks (winfsp_fs.cpp)

private:
    friend struct Impl;
    struct PresentedDir {
        std::string mac_path;                       // Mac spelling
        std::unordered_map<std::string, bool> names;   // Mac names shown -> is a directory
        uint64_t used_ms = 0;
    };
    struct Change { std::string path; uint32_t kind; };

    void notifier();
    void process(std::vector<Change>& batch);
    void rescan(const std::string& folded_dir, std::vector<std::pair<std::u16string, uint32_t>>& out_actions,
                std::vector<uint32_t>& out_filters);
    void remember_listing(const std::string& dir, const std::vector<Entry>& entries);
    bool link_is_dir(const std::string& link_path);
    bool link_target(const std::string& link_path, std::u16string& win_target, bool& absolute);
    std::string normalized(const std::string& mac_path);   // Mac spelling of each component, where known
    bool fixed(const std::string& p) const {   // the root or an export: never created, deleted or renamed here
        return p.empty() || (o_.root_is_exports && parent_of(p).empty());
    }

    FuseClient& c_;
    VolumeOptions o_;
    AttrPolicy policy_;
    void* fs_ = nullptr;             // FSP_FILE_SYSTEM*
    std::vector<uint8_t> sd_;        // the one security descriptor every object has (self-relative)

    std::mutex roots_mu_;
    std::vector<ExportRoot> roots_;

    std::mutex link_mu_;
    struct LinkInfo { bool is_dir; uint64_t exp; };
    std::unordered_map<std::string, LinkInfo> links_;

    std::mutex pres_mu_;
    std::unordered_map<std::string, PresentedDir> presented_;   // key: folded Mac dir path

    std::mutex q_mu_;
    std::condition_variable q_cv_;
    std::deque<Change> queue_;
    bool q_all_ = false;
    bool quit_ = false;
    std::thread notifier_;

    mutable std::mutex st_mu_;
    VolumeStats st_;
};

}  // namespace wsm::macfs
