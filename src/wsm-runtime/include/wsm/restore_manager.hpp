#pragma once
// SnapshotManager: restore points, clones and the active-VM switch (docs/snapshots.md).
// The decisions and the arithmetic are in restore_points.hpp (unit tested); this class does the files and
// qemu-img. Every operation needs the Mac shut down (qemu-img can't write a disk QEMU has open, and a
// consistent restore point needs a clean shutdown), is journaled first and is safe to run again.
#include "wsm/restore_points.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace wsm::runtime {

class SnapshotManager {
public:
    struct Settings {
        int max_auto = 3;               // auto restore points kept (oldest removed); -1 = keep all
        int reserve_gb = 8;             // free space that must remain after creating one
        bool auto_update = true;        // restore point before a WSM update
        bool auto_repair = true;        // restore point before the repair action
        bool safety_before_restore = true;
    };
    struct PointView { rp::Point p; uint64_t grown_bytes = 0; };
    struct Space {
        uint64_t disk_file_bytes = 0, disk_virtual_bytes = 0, free_bytes = 0, reserve_bytes = 0, sidecar_bytes = 0;
        uint64_t clone_need_bytes = 0;          // allocated size of the disk (a clone is a full copy)
        uint64_t points_estimate_bytes = 0;     // sum of growth since each point (upper-bound estimate)
        bool can_create = false, can_clone = false;
        std::string create_blocked_reason, clone_blocked_reason;
    };
    struct VmInfo { std::string dir, label; bool active = false; uint64_t disk_bytes = 0; int ssh_port = 0; std::string mac; int64_t created = 0; std::string source; };
    struct Job {
        std::string op, state = "idle", message, error;   // state: idle | running | done | error
        double percent = -1;
        int64_t started = 0, finished = 0;
    };

    // qemu_img empty: <root>\runtime\reims-ctl\qemu\current\bin\qemu-img.exe
    explicit SnapshotManager(std::string root, std::string qemu_img = "");

    // true while the Mac (or its setup) is using the disk: every mutating operation refuses then.
    void set_busy_probe(std::function<bool()> f) { busy_ = std::move(f); }
    // Optional: shut the Mac down cleanly ("shutdown_first" requests). Returns false + error on failure.
    void set_shutdown_hook(std::function<bool(std::string&)> f) { shutdown_ = std::move(f); }

    Settings settings() const;
    bool set_settings(const Settings& s, std::string& err);

    // Finishes or rolls back an operation a crash interrupted. Call once at daemon start. `note` is logged.
    void recover(std::string& note);
    bool journal_pending() const;

    // ---- synchronous (used by the daemon's own hooks and by the async wrappers)
    bool list(std::vector<PointView>& out, std::string& err);
    Space space();
    bool create(const std::string& name, const std::string& notes, rp::Kind kind, const std::string& reason,
                std::string& err, uint32_t* seq_out = nullptr);
    bool restore(uint32_t seq, bool skip_safety, std::string& err);
    bool remove(uint32_t seq, std::string& err);
    bool rename(uint32_t seq, const std::string& name, const std::string& notes, std::string& err);
    // from_seq 0: the Mac as it is now; else the state of that restore point.
    bool clone(const std::string& label, uint32_t from_seq, bool compress, std::string& err, std::string* dir_out = nullptr);
    bool activate(const std::string& dir, std::string& err);
    // Backups outside the PC (docs/snapshots.md): one restore point as a stand-alone compressed qcow2 + sidecars + a
    // checksum manifest in `dest\wsm-backup-<seq>-<name>`; resumable by stage (a stopped copy of the disk starts that file
    // again, finished files are kept and not recopied). import_backup verifies the checksums and makes a NEW Mac
    // (like a clone, switch to it with activate); it never touches the active disk.
    bool export_point(uint32_t seq, const std::string& dest, bool compress, std::string& err, std::string* folder_out = nullptr);
    bool import_backup(const std::string& folder, const std::string& label, std::string& err, std::string* vm_dir_out = nullptr);
    std::vector<VmInfo> vms();

    // ---- asynchronous: one job at a time; poll job()
    bool start_job(const std::string& op, bool shutdown_first, std::function<bool(std::string&)> fn, std::string& err);
    Job job() const;
    bool job_running() const { return running_.load(); }

    // Convenience for the daemon's hooks: a point only when the Mac is off; never blocks the action.
    // Returns "created" | "skipped_running" | "skipped_disabled" | "skipped_error:<text>".
    std::string auto_point(const std::string& reason, const std::string& name);

    // True when disk.qcow2 of the active VM carries any WSM restore point (compact would drop them).
    bool image_has_points();

    std::string vms_dir() const { return vms_; }

private:
    std::string vm_path(const std::string& dir) const { return vms_ + "\\" + dir; }
    std::string rp_dir(const std::string& dir = "wsm-default") const { return vm_path(dir) + "\\restore-points"; }
    bool refuse_if_busy(std::string& err);
    int run(const std::string& args, std::string* out, uint32_t timeout_ms, const std::function<void(const std::string&)>& chunk = nullptr) const;
    bool image_snapshots(const std::string& disk, std::vector<rp::QemuSnapshot>& out, std::string& err) const;
    bool read_index(const std::string& dir, std::vector<rp::Point>& pts, uint32_t& next_seq) const;
    bool write_index(const std::string& dir, const std::vector<rp::Point>& pts, uint32_t next_seq, std::string& err) const;
    void write_journal(const rp::Journal& j) const;
    void clear_journal() const;
    bool read_journal(rp::Journal& j) const;
    bool copy_sidecars_in(const std::string& dir, uint32_t seq, std::string& err) const;
    bool copy_sidecars_out(const std::string& dir, uint32_t seq, std::string& err) const;
    uint64_t sidecar_bytes(const std::string& dir) const;
    bool do_create(const std::string& name, const std::string& notes, rp::Kind kind, const std::string& reason,
                   uint32_t seq, bool redo, std::string& err);
    bool do_delete(uint32_t seq, std::string& err);
    bool do_restore(uint32_t seq, std::string& err);
    bool do_activate(const std::string& from, const std::string& to, const std::string& parked, int step, std::string& err);
    void apply_retention();
    void set_job(const Job& j);
    std::string vm_label(const std::string& dir) const;
    void write_vm_meta(const std::string& dir, const std::string& label, const std::string& source, int64_t created) const;
    std::string read_toml(const std::string& dir) const;
    bool write_text_atomic(const std::string& path, const std::string& text, std::string& err) const;

    std::string root_, qemu_img_, vms_, cfg_dir_, journal_path_, settings_path_;
    std::function<bool()> busy_;
    std::function<bool(std::string&)> shutdown_;
    mutable std::mutex mu_, op_mu_;
    Job job_;
    std::atomic<bool> running_{false};
};

} // namespace wsm::runtime
