#include "wsm/restore_manager.hpp"
#include "wsm/backup_export.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/ssh_port.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <thread>

namespace fs = std::filesystem;
namespace bk = wsm::runtime::bk;

namespace wsm::runtime {

namespace {
const char* kDefaultDir = "wsm-default";

std::string read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}
std::string fwd(std::string s) { for (auto& c : s) if (c == '\\') c = '/'; return s; }
std::string tail(const std::string& s, size_t n = 300) { return s.size() > n ? s.substr(s.size() - n) : s; }
int64_t now_unix() { return static_cast<int64_t>(std::time(nullptr)); }
uint64_t file_bytes(const std::string& p) { std::error_code ec; auto n = fs::file_size(p, ec); return ec ? 0 : static_cast<uint64_t>(n); }
bool flag(const std::string& json, const std::string& key, bool dflt) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return dflt;
    p = json.find(':', p);
    if (p == std::string::npos) return dflt;
    while (++p < json.size() && json[p] == ' ') {}
    if (json.compare(p, 4, "true") == 0) return true;
    if (json.compare(p, 5, "false") == 0) return false;
    return dflt;
}
long long int_or(const std::string& json, const std::string& key, long long dflt) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return dflt;
    p = json.find(':', p);
    if (p == std::string::npos) return dflt;
    return std::atoll(json.c_str() + p + 1);
}
} // namespace

SnapshotManager::SnapshotManager(std::string root, std::string qemu_img) : root_(std::move(root)), qemu_img_(std::move(qemu_img)) {
    vms_ = root_ + "\\runtime\\reims-ctl\\vms";
    cfg_dir_ = root_ + "\\runtime\\config";
    journal_path_ = cfg_dir_ + "\\restore-journal.json";
    settings_path_ = cfg_dir_ + "\\snapshots.json";
    if (qemu_img_.empty()) qemu_img_ = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
}

// ------------------------------------------------------------------ plumbing

int SnapshotManager::run(const std::string& args, std::string* out, uint32_t, const std::function<void(const std::string&)>& chunk_cb) const {
    std::string cmd = "\"" + qemu_img_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_with_handles_a(nullptr, buf.data(), CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                                                                     nullptr, nullptr, &si, &pi, {wr, nul, wr});
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) { CloseHandle(rd); CloseHandle(wr); return -1; }
    CloseHandle(wr);
    std::string acc; char chunk[4096]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) {
        if (chunk_cb) chunk_cb(std::string(chunk, n));
        if (acc.size() < (1u << 20)) acc.append(chunk, n);
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (out) *out = acc;
    return static_cast<int>(code);
}

bool SnapshotManager::write_text_atomic(const std::string& path, const std::string& text, std::string& err) const {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << text;
        f.flush();
        if (!f) { err = "Couldn't write " + tmp; return false; }
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = "Couldn't replace " + path;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool SnapshotManager::refuse_if_busy(std::string& err) {
    if (busy_ && busy_()) { err = "Shut the Mac down first: restore points and clones are made while it is off."; return true; }
    return false;
}

void SnapshotManager::write_journal(const rp::Journal& j) const { std::string e; write_text_atomic(journal_path_, rp::journal_to_json(j) + "\n", e); }
void SnapshotManager::clear_journal() const { std::error_code ec; fs::remove(journal_path_, ec); }
bool SnapshotManager::journal_pending() const { std::error_code ec; return fs::exists(journal_path_, ec); }
bool SnapshotManager::read_journal(rp::Journal& j) const { return rp::journal_from_json(read_all(journal_path_), j); }

std::string SnapshotManager::read_toml(const std::string& dir) const { return read_all(vm_path(dir) + "\\vm.toml"); }

// ------------------------------------------------------------------ settings

SnapshotManager::Settings SnapshotManager::settings() const {
    Settings s;
    const std::string j = read_all(settings_path_);
    if (j.empty()) return s;
    s.max_auto = static_cast<int>(std::clamp<long long>(int_or(j, "max_auto", s.max_auto), -1, 50));
    s.reserve_gb = static_cast<int>(std::clamp<long long>(int_or(j, "reserve_gb", s.reserve_gb), 1, 500));
    s.auto_update = flag(j, "auto_update", s.auto_update);
    s.auto_repair = flag(j, "auto_repair", s.auto_repair);
    s.safety_before_restore = flag(j, "safety_before_restore", s.safety_before_restore);
    return s;
}

bool SnapshotManager::set_settings(const Settings& in, std::string& err) {
    Settings s = in;
    s.max_auto = std::clamp(s.max_auto, -1, 50);
    s.reserve_gb = std::clamp(s.reserve_gb, 1, 500);
    char b[256];
    std::snprintf(b, sizeof(b), "{\"max_auto\":%d,\"reserve_gb\":%d,\"auto_update\":%s,\"auto_repair\":%s,\"safety_before_restore\":%s}\n",
                  s.max_auto, s.reserve_gb, s.auto_update ? "true" : "false", s.auto_repair ? "true" : "false",
                  s.safety_before_restore ? "true" : "false");
    return write_text_atomic(settings_path_, b, err);
}

// ------------------------------------------------------------------ index and image

bool SnapshotManager::image_snapshots(const std::string& disk, std::vector<rp::QemuSnapshot>& out, std::string& err) const {
    std::string text;
    // -U: read-only, works while QEMU has the image open (list/info never write).
    if (run("snapshot -l -U \"" + disk + "\"", &text, 0) != 0) { err = "qemu-img couldn't read the disk image: " + text.substr(0, 300); return false; }
    out = rp::parse_snapshot_list(text);
    return true;
}

bool SnapshotManager::read_index(const std::string& dir, std::vector<rp::Point>& pts, uint32_t& next_seq) const {
    pts.clear();
    next_seq = 1;
    const std::string text = read_all(rp_dir(dir) + "\\index.json");
    if (text.empty()) return false;
    next_seq = std::max<uint32_t>(1, static_cast<uint32_t>(rp::json_uint(text.substr(0, text.find('\n')), "next_seq")));
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        const std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        if (line.rfind("{\"seq\"", 0) == 0) {
            rp::Point p;
            p.seq = static_cast<uint32_t>(rp::json_uint(line, "seq"));
            p.name = rp::json_string(line, "name");
            p.notes = rp::json_string(line, "notes");
            p.kind = rp::parse_kind(rp::json_string(line, "kind"));
            p.reason = rp::json_string(line, "reason");
            p.created = static_cast<int64_t>(rp::json_uint(line, "created"));
            p.disk_bytes = rp::json_uint(line, "disk_bytes");
            if (p.seq) pts.push_back(p);
        }
        if (e == std::string::npos) break;
        pos = e + 1;
    }
    return true;
}

bool SnapshotManager::write_index(const std::string& dir, const std::vector<rp::Point>& pts, uint32_t next_seq, std::string& err) const {
    std::string t = "{\"next_seq\":" + std::to_string(next_seq) + ",\"points\":[\n";
    for (size_t i = 0; i < pts.size(); ++i) {
        const auto& p = pts[i];
        t += "{\"seq\":" + std::to_string(p.seq) + ",\"name\":\"" + rp::journal_escape(p.name) + "\",\"notes\":\"" + rp::journal_escape(p.notes) +
             "\",\"kind\":\"" + rp::kind_name(p.kind) + "\",\"reason\":\"" + rp::journal_escape(p.reason) + "\",\"created\":" + std::to_string(p.created) +
             ",\"disk_bytes\":" + std::to_string(p.disk_bytes) + "}" + (i + 1 < pts.size() ? "," : "") + "\n";
    }
    t += "]}\n";
    return write_text_atomic(rp_dir(dir) + "\\index.json", t, err);
}

uint64_t SnapshotManager::sidecar_bytes(const std::string& dir) const {
    return file_bytes(vm_path(dir) + "\\OVMF_VARS.fd") + file_bytes(vm_path(dir) + "\\opencore.qcow2");
}

bool SnapshotManager::copy_sidecars_in(const std::string& dir, uint32_t seq, std::string& err) const {
    std::error_code ec;
    const std::string final_dir = rp_dir(dir) + "\\" + rp::qcow2_tag(seq), tmp = final_dir + ".tmp";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    for (const char* f : {"OVMF_VARS.fd", "opencore.qcow2"}) {
        const std::string src = vm_path(dir) + "\\" + f;
        if (!fs::exists(src, ec)) continue;
        fs::copy_file(src, tmp + "\\" + f, fs::copy_options::overwrite_existing, ec);
        if (ec) { err = std::string("Couldn't copy ") + f + ": " + ec.message(); fs::remove_all(tmp, ec); return false; }
    }
    fs::remove_all(final_dir, ec);
    fs::rename(tmp, final_dir, ec);
    if (ec) { err = "Couldn't store the restore point's firmware files."; return false; }
    return true;
}

// Firmware/OpenCore files go back through a temp file + rename, so a crash leaves either the old or the new one.
bool SnapshotManager::copy_sidecars_out(const std::string& dir, uint32_t seq, std::string& err) const {
    std::error_code ec;
    const std::string from = rp_dir(dir) + "\\" + rp::qcow2_tag(seq);
    for (const char* f : {"OVMF_VARS.fd", "opencore.qcow2"}) {
        const std::string src = from + "\\" + f, dst = vm_path(dir) + "\\" + f, tmp = dst + ".restoring";
        if (!fs::exists(src, ec)) continue;
        fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
        if (ec) { err = std::string("Couldn't restore ") + f + ": " + ec.message(); fs::remove(tmp, ec); return false; }
        if (!MoveFileExA(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            err = std::string("Couldn't put ") + f + " back."; fs::remove(tmp, ec); return false;
        }
    }
    return true;
}

// ------------------------------------------------------------------ list / space

bool SnapshotManager::list(std::vector<PointView>& out, std::string& err) {
    out.clear();
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2";
    if (!fs::exists(disk)) { err = "The Mac isn't installed yet."; return false; }
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    std::vector<rp::QemuSnapshot> img;
    const bool have_image = image_snapshots(disk, img, err);
    if (!have_image) {
        // The image can't be read right now: show what the index says, flagged as unverified.
        for (auto& p : idx) out.push_back({p, 0});
        return !out.empty();
    }
    err.clear();
    std::set<uint32_t> seen;
    const uint64_t disk_now = file_bytes(disk);
    for (const auto& s : img) {
        uint32_t seq = 0;
        if (!rp::parse_qcow2_tag(s.tag, seq)) continue;      // not ours: never shown, never touched
        seen.insert(seq);
        rp::Point p;
        auto it = std::find_if(idx.begin(), idx.end(), [&](const rp::Point& q) { return q.seq == seq; });
        if (it != idx.end()) p = *it;
        else { p.seq = seq; p.name = "Restore point " + std::to_string(seq); p.notes = "Found in the disk image without details."; p.created = s.unix_time; }
        p.in_image = true;
        out.push_back({p, rp::grown_since(disk_now, p.disk_bytes ? p.disk_bytes : disk_now)});
    }
    for (auto& p : idx) if (!seen.count(p.seq)) { p.in_image = false; out.push_back({p, 0}); }
    std::sort(out.begin(), out.end(), [](const PointView& a, const PointView& b) { return a.p.created != b.p.created ? a.p.created > b.p.created : a.p.seq > b.p.seq; });
    return true;
}

SnapshotManager::Space SnapshotManager::space() {
    Space s;
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2";
    std::error_code ec;
    s.disk_file_bytes = file_bytes(disk);
    auto sp = fs::space(vm_path(kDefaultDir), ec);
    s.free_bytes = ec ? 0 : static_cast<uint64_t>(sp.available);
    s.reserve_bytes = static_cast<uint64_t>(settings().reserve_gb) * rp::kGiB;
    s.sidecar_bytes = sidecar_bytes(kDefaultDir);
    std::string info;
    if (fs::exists(disk, ec) && run("info -U --output=json \"" + disk + "\"", &info, 0) == 0) {
        s.disk_virtual_bytes = rp::json_uint_last(info, "virtual-size");
        s.clone_need_bytes = rp::json_uint_last(info, "actual-size");
    }
    if (!s.clone_need_bytes) s.clone_need_bytes = s.disk_file_bytes;
    std::vector<PointView> pts; std::string e;
    if (list(pts, e)) for (const auto& p : pts) s.points_estimate_bytes += p.grown_bytes;
    s.can_create = rp::can_create(s.free_bytes, s.sidecar_bytes, s.reserve_bytes, &s.create_blocked_reason);
    s.can_clone = rp::can_clone(s.clone_need_bytes, s.free_bytes, s.reserve_bytes, &s.clone_blocked_reason);
    return s;
}

bool SnapshotManager::image_has_points() {
    std::vector<rp::QemuSnapshot> img; std::string e;
    if (!image_snapshots(vm_path(kDefaultDir) + "\\disk.qcow2", img, e)) return false;
    for (const auto& s : img) { uint32_t q; if (rp::parse_qcow2_tag(s.tag, q)) return true; }
    return false;
}

// ------------------------------------------------------------------ create / delete / restore

bool SnapshotManager::do_create(const std::string& name, const std::string& notes, rp::Kind kind, const std::string& reason,
                                uint32_t seq, bool, std::string& err) {
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2", tag = rp::qcow2_tag(seq);
    rp::Journal j; j.op = "create"; j.seq = seq; j.a = name; j.b = notes; j.c = std::string(rp::kind_name(kind)) + "|" + reason; j.step = "started";
    write_journal(j);
    std::vector<rp::QemuSnapshot> img;
    if (!image_snapshots(disk, img, err)) { clear_journal(); return false; }
    const bool have = std::any_of(img.begin(), img.end(), [&](const rp::QemuSnapshot& s) { return s.tag == tag; });
    if (!have) {          // qemu-img accepts duplicate tags, so never run -c twice for the same one
        std::string out;
        if (run("snapshot -c " + tag + " \"" + disk + "\"", &out, 0) != 0) {
            err = "qemu-img couldn't create the restore point: " + tail(out);
            clear_journal();
            return false;
        }
    }
    if (!copy_sidecars_in(kDefaultDir, seq, err)) return false;      // journal stays: recovery repeats the copy
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    idx.erase(std::remove_if(idx.begin(), idx.end(), [&](const rp::Point& p) { return p.seq == seq; }), idx.end());
    rp::Point p; p.seq = seq; p.name = name; p.notes = notes; p.kind = kind; p.reason = reason; p.created = now_unix(); p.disk_bytes = file_bytes(disk);
    idx.push_back(p);
    if (!write_index(kDefaultDir, idx, std::max(next, seq + 1), err)) return false;
    clear_journal();
    return true;
}

void SnapshotManager::apply_retention() {
    std::vector<PointView> pts; std::string e;
    if (!list(pts, e)) return;
    std::vector<rp::Point> v;
    for (auto& p : pts) v.push_back(p.p);
    for (uint32_t seq : rp::select_for_retention(v, settings().max_auto)) do_delete(seq, e);
}

bool SnapshotManager::create(const std::string& name, const std::string& notes, rp::Kind kind, const std::string& reason,
                             std::string& err, uint32_t* seq_out) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2";
    if (!fs::exists(disk)) { err = "The Mac isn't installed yet."; return false; }
    std::error_code ec;
    auto sp = fs::space(vm_path(kDefaultDir), ec);
    if (!rp::can_create(ec ? 0 : sp.available, sidecar_bytes(kDefaultDir), static_cast<uint64_t>(settings().reserve_gb) * rp::kGiB, &err)) return false;
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    std::vector<rp::QemuSnapshot> img;
    if (!image_snapshots(disk, img, err)) return false;
    for (const auto& s : img) { uint32_t q; if (rp::parse_qcow2_tag(s.tag, q)) next = std::max(next, q + 1); }
    const std::string label = rp::clean_label(name, kind == rp::Kind::Auto ? "Automatic restore point" : "Restore point");
    if (!do_create(label, rp::clean_label(notes, "", 500), kind, reason, next, false, err)) return false;
    if (seq_out) *seq_out = next;
    apply_retention();
    return true;
}

bool SnapshotManager::do_delete(uint32_t seq, std::string& err) {
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2", tag = rp::qcow2_tag(seq);
    rp::Journal j; j.op = "delete"; j.seq = seq; j.step = "started";
    write_journal(j);
    std::vector<rp::QemuSnapshot> img;
    if (!image_snapshots(disk, img, err)) { clear_journal(); return false; }
    if (std::any_of(img.begin(), img.end(), [&](const rp::QemuSnapshot& s) { return s.tag == tag; })) {
        std::string out;
        if (run("snapshot -d " + tag + " \"" + disk + "\"", &out, 0) != 0) {
            err = "qemu-img couldn't delete the restore point: " + tail(out);
            clear_journal();
            return false;
        }
    }
    std::error_code ec;
    fs::remove_all(rp_dir(kDefaultDir) + "\\" + tag, ec);
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    idx.erase(std::remove_if(idx.begin(), idx.end(), [&](const rp::Point& p) { return p.seq == seq; }), idx.end());
    if (!write_index(kDefaultDir, idx, next, err)) return false;
    clear_journal();
    return true;
}

bool SnapshotManager::remove(uint32_t seq, std::string& err) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    return do_delete(seq, err);
}

bool SnapshotManager::do_restore(uint32_t seq, std::string& err) {
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2", tag = rp::qcow2_tag(seq);
    rp::Journal j; j.op = "restore"; j.seq = seq; j.step = "started";
    write_journal(j);
    std::string out;
    if (run("snapshot -a " + tag + " \"" + disk + "\"", &out, 0) != 0) {
        err = "qemu-img couldn't restore the restore point: " + tail(out);
        return false;                  // journal stays: nothing changed or the apply can simply be repeated
    }
    if (!copy_sidecars_out(kDefaultDir, seq, err)) return false;
    // Leaked clusters (from a crash) are harmless but wasted space; real corruption (exit 2) is reported.
    const int rc = run("check -r leaks -q \"" + disk + "\"", &out, 0);
    // The point was applied, so there is nothing left to redo: a journal kept here would refuse the Mac at every start.
    clear_journal();
    if (rc == 2) { err = "The disk image check found errors after the restore. Restore the \"Before restore\" point or another one. " + tail(out); return false; }
    return true;
}

bool SnapshotManager::restore(uint32_t seq, bool skip_safety, std::string& err) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2", tag = rp::qcow2_tag(seq);
    std::vector<rp::QemuSnapshot> img;
    if (!image_snapshots(disk, img, err)) return false;
    if (!std::any_of(img.begin(), img.end(), [&](const rp::QemuSnapshot& s) { return s.tag == tag; })) { err = "That restore point is no longer in the disk image."; return false; }
    std::error_code ec;
    auto sp = fs::space(vm_path(kDefaultDir), ec);
    if (!rp::can_restore(ec ? 0 : sp.available, &err)) return false;
    const Settings st = settings();
    uint32_t safety_seq = 0;                                  // the "Before restore" point made below, if any
    if (st.safety_before_restore && !skip_safety) {
        // Today's state, kept so the restore can be undone. Without room for it the restore is not started.
        if (!rp::can_create(sp.available, sidecar_bytes(kDefaultDir), static_cast<uint64_t>(st.reserve_gb) * rp::kGiB, &err)) {
            err = "No room for a safety restore point (\"Before restore\"). " + err;
            return false;
        }
        std::vector<rp::Point> idx; uint32_t next = 1;
        read_index(kDefaultDir, idx, next);
        for (const auto& s : img) { uint32_t q; if (rp::parse_qcow2_tag(s.tag, q)) next = std::max(next, q + 1); }
        if (!do_create("Before restore", "Taken automatically before restoring an earlier restore point.", rp::Kind::Auto, "restore", next, false, err)) return false;
        safety_seq = next;
    }
    if (!do_restore(seq, err)) return false;
    // Retention may now trim old automatic points, but never the one just restored nor the safety point just made (with
    // max_auto 0 it was deleted at once, so the restore could not be undone).
    std::vector<PointView> pts; std::string e;
    if (list(pts, e)) {
        std::vector<rp::Point> v;
        for (auto& p : pts) if (p.p.seq != seq && (safety_seq == 0 || p.p.seq != safety_seq)) v.push_back(p.p);
        for (uint32_t s : rp::select_for_retention(v, st.max_auto)) do_delete(s, e);
    }
    return true;
}

bool SnapshotManager::rename(uint32_t seq, const std::string& name, const std::string& notes, std::string& err) {
    std::lock_guard<std::mutex> op(op_mu_);
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    auto it = std::find_if(idx.begin(), idx.end(), [&](const rp::Point& p) { return p.seq == seq; });
    if (it == idx.end()) {
        // Found only in the image: adopt it so it can have a name.
        rp::Point p; p.seq = seq; p.created = now_unix();
        idx.push_back(p);
        it = idx.end() - 1;
    }
    it->name = rp::clean_label(name, it->name.empty() ? "Restore point" : it->name);
    it->notes = rp::clean_label(notes, "", 500);
    return write_index(kDefaultDir, idx, std::max(next, seq + 1), err);
}

std::string SnapshotManager::auto_point(const std::string& reason, const std::string& name) {
    const Settings s = settings();
    if ((reason == "update" && !s.auto_update) || (reason == "repair" && !s.auto_repair)) return "skipped_disabled";
    if (busy_ && busy_()) return "skipped_running";
    std::string err;
    if (create(name, "", rp::Kind::Auto, reason, err)) return "created";
    return "skipped_error:" + err;
}

// ------------------------------------------------------------------ labels, VM list

std::string SnapshotManager::vm_label(const std::string& dir) const {
    const std::string j = read_all(vm_path(dir) + "\\wsm-vm.json");
    std::string l = rp::json_string(j, "label");
    if (!l.empty()) return l;
    return dir == kDefaultDir ? "Original Mac" : dir.substr(std::string("wsm-clone-").size());
}

void SnapshotManager::write_vm_meta(const std::string& dir, const std::string& label, const std::string& source, int64_t created) const {
    std::string e;
    write_text_atomic(vm_path(dir) + "\\wsm-vm.json", "{\"label\":\"" + rp::journal_escape(label) + "\",\"source\":\"" + rp::journal_escape(source) +
                                                       "\",\"created\":" + std::to_string(created) + "}\n", e);
}

std::vector<SnapshotManager::VmInfo> SnapshotManager::vms() {
    std::vector<VmInfo> out;
    std::error_code ec;
    for (const auto& de : fs::directory_iterator(vms_, ec)) {
        const std::string n = de.path().filename().string();
        if (!rp::valid_vm_dir_name(n) || !fs::exists(de.path() / "vm.toml", ec)) continue;
        VmInfo v;
        v.dir = n; v.active = n == kDefaultDir; v.label = vm_label(n);
        v.disk_bytes = file_bytes((de.path() / "disk.qcow2").string());
        v.ssh_port = runtime_ssh_port(root_, n);
        const std::string toml = read_toml(n);
        size_t p = toml.find("mac = \"");
        if (p != std::string::npos) v.mac = toml.substr(p + 7, 17);
        const std::string meta = read_all(de.path().string() + "\\wsm-vm.json");
        v.created = static_cast<int64_t>(rp::json_uint(meta, "created"));
        v.source = rp::json_string(meta, "source");
        out.push_back(v);
    }
    std::sort(out.begin(), out.end(), [](const VmInfo& a, const VmInfo& b) { return a.active != b.active ? a.active : a.dir < b.dir; });
    return out;
}

// ------------------------------------------------------------------ clone

bool SnapshotManager::clone(const std::string& label_in, uint32_t from_seq, bool compress, std::string& err, std::string* dir_out) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    const std::string src = vm_path(kDefaultDir), disk = src + "\\disk.qcow2";
    if (!fs::exists(disk)) { err = "The Mac isn't installed yet."; return false; }
    const std::string label = rp::clean_label(label_in, "Clone");
    std::string tag;
    if (from_seq) {
        tag = rp::qcow2_tag(from_seq);
        std::vector<rp::QemuSnapshot> img;
        if (!image_snapshots(disk, img, err)) return false;
        if (!std::any_of(img.begin(), img.end(), [&](const rp::QemuSnapshot& s) { return s.tag == tag; })) { err = "That restore point is no longer in the disk image."; return false; }
    }
    std::vector<std::string> existing;
    std::error_code ec;
    for (const auto& de : fs::directory_iterator(vms_, ec)) existing.push_back(de.path().filename().string());
    const std::string dest = rp::clone_dir_name(label, existing), partial = vm_path(dest) + ".partial";

    std::string info;
    uint64_t need = 0;
    if (run("info -U --output=json \"" + disk + "\"", &info, 0) == 0) need = rp::json_uint_last(info, "actual-size");
    if (!need) need = file_bytes(disk);
    auto sp = fs::space(vms_, ec);
    if (!rp::can_clone(need, ec ? 0 : sp.available, static_cast<uint64_t>(settings().reserve_gb) * rp::kGiB, &err)) return false;

    rp::Journal j; j.op = "clone"; j.a = kDefaultDir; j.b = dest; j.step = "started";
    write_journal(j);
    auto fail = [&](const std::string& msg) {
        std::error_code e2;
        fs::remove_all(partial, e2);
        clear_journal();
        err = msg;
        return false;
    };
    fs::remove_all(partial, ec);
    fs::create_directories(partial, ec);
    if (ec) return fail("Couldn't create the clone's folder.");

    std::string args = "convert -p -m 4 -W -O qcow2 ";
    if (compress) args += "-c -o compression_type=zstd ";
    if (!tag.empty()) args += "-l snapshot.name=" + tag + " ";
    std::string out;
    double last = -1;
    const int rc = run(args + "\"" + disk + "\" \"" + partial + "\\disk.qcow2\"", &out, 0, [&](const std::string& c) {
        const double p = rp::parse_progress(c);
        if (p >= 0 && p != last) {
            last = p;
            std::lock_guard<std::mutex> l(mu_);
            job_.percent = p;
            job_.message = "Copying the Mac's disk";
        }
    });
    if (rc != 0) return fail("qemu-img couldn't copy the disk: " + tail(out));
    if (run("check -q \"" + partial + "\\disk.qcow2\"", &out, 0) != 0) return fail("The copied disk failed its check.");

    // Firmware, OpenCore (from the restore point when cloning one: they belong to that state).
    const std::string pdir = tag.empty() ? "" : rp_dir(kDefaultDir) + "\\" + tag;
    for (const char* f : {"OVMF_CODE.fd", "OVMF_VARS.fd", "opencore.qcow2", "OVMF-License.txt", "OVMF-OvmfPkg-License.txt"}) {
        std::string from = src + "\\" + f;
        if (!pdir.empty() && fs::exists(pdir + "\\" + f, ec)) from = pdir + "\\" + f;
        if (!fs::exists(from, ec)) continue;
        fs::copy_file(from, partial + "\\" + f, fs::copy_options::overwrite_existing, ec);
        if (ec) return fail(std::string("Couldn't copy ") + f + ".");
    }

    // A free SSH port that no other VM of WSM uses, and a new MAC address.
    std::set<int> used;
    for (const auto& v : vms()) used.insert(v.ssh_port);
    int port = 0;
    for (int p = 2223; p < 2323 && !port; ++p) if (!used.count(p) && tcp_port_free(p)) port = p;
    if (!port) port = pick_free_ssh_port(2223);
    std::random_device rd;
    const std::string mac = rp::mac_from_bytes(static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()));
    const std::string toml = rp::retarget_vm_toml(read_toml(kDefaultDir), fwd(src), fwd(vm_path(dest)), dest, mac, port);
    if (toml.empty()) return fail("The Mac's configuration couldn't be read.");
    std::string e2;
    if (!write_text_atomic(partial + "\\vm.toml", toml, e2)) return fail(e2);
    {
        std::string meta = "{\"label\":\"" + rp::journal_escape(label) + "\",\"source\":\"" +
                           rp::journal_escape(tag.empty() ? "the Mac as it was" : "restore point " + std::to_string(from_seq)) +
                           "\",\"created\":" + std::to_string(now_unix()) + "}\n";
        if (!write_text_atomic(partial + "\\wsm-vm.json", meta, e2)) return fail(e2);
    }
    fs::create_directories(partial + "\\logs", ec);
    fs::rename(partial, vm_path(dest), ec);
    if (ec) return fail("Couldn't put the clone in place: " + ec.message());
    clear_journal();
    if (dir_out) *dir_out = dest;
    return true;
}

// ------------------------------------------------------------------ activate (directory swap)

bool SnapshotManager::do_activate(const std::string& from, const std::string& to, const std::string& parked, int step, std::string& err) {
    std::error_code ec;
    if (step <= 1) {
        if (!fs::exists(vm_path(from) + "\\wsm-vm.json", ec)) write_vm_meta(from, vm_label(from), "", now_unix());   // keep its name through the swap
        fs::rename(vm_path(from), vm_path(parked), ec);
        if (ec) { err = "Couldn't move the current Mac aside: " + ec.message(); return false; }
    }
    // Step 2 (also re-run on recovery: both rewrites are no-ops once done).
    auto retarget = [&](const std::string& dir, const std::string& old_name) {
        const std::string toml = read_toml(dir);
        if (toml.empty()) return;
        std::string e;
        write_text_atomic(vm_path(dir) + "\\vm.toml", rp::retarget_vm_toml(toml, fwd(vm_path(old_name)), fwd(vm_path(dir)), dir, "", 0), e);
    };
    retarget(parked, from);
    if (step <= 2) {
        fs::rename(vm_path(to), vm_path(kDefaultDir), ec);
        if (ec) { err = "Couldn't make the clone the active Mac: " + ec.message(); return false; }
    }
    retarget(kDefaultDir, to);
    return true;
}

bool SnapshotManager::activate(const std::string& dir, std::string& err) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    if (!rp::valid_vm_dir_name(dir) || dir == kDefaultDir) { err = "Pick one of the clones."; return false; }
    std::error_code ec;
    if (!fs::exists(vm_path(dir) + "\\vm.toml", ec)) { err = "That clone doesn't exist."; return false; }
    std::vector<std::string> existing;
    for (const auto& de : fs::directory_iterator(vms_, ec)) existing.push_back(de.path().filename().string());
    // The Mac that is active now is parked under its own name; the chosen clone's folder name is reused for nothing.
    const std::string parked = rp::clone_dir_name(vm_label(kDefaultDir), existing);
    rp::Journal j; j.op = "activate"; j.a = kDefaultDir; j.b = dir; j.c = parked; j.step = "started";
    write_journal(j);
    if (!do_activate(kDefaultDir, dir, parked, 1, err)) return false;      // journal stays: recovery decides
    clear_journal();
    return true;
}

// ------------------------------------------------------------------ recovery

void SnapshotManager::recover(std::string& note) {
    std::lock_guard<std::mutex> op(op_mu_);
    rp::Journal j;
    if (!journal_pending()) {
        std::error_code ec;   // stale temp files of an interrupted write
        fs::remove(journal_path_ + ".tmp", ec);
        return;
    }
    if (!read_journal(j)) { clear_journal(); note = "Removed an unreadable restore point journal."; return; }
    std::string err;
    bool ok = true;
    switch (rp::plan_recovery(j)) {
        case rp::Recovery::RedoCreate: {
            const auto bar = j.c.find('|');
            ok = do_create(j.a, j.b, rp::parse_kind(j.c.substr(0, bar)), bar == std::string::npos ? "" : j.c.substr(bar + 1), j.seq, true, err);
            note = "Finished an interrupted restore point.";
            break;
        }
        case rp::Recovery::RedoRestore: ok = do_restore(j.seq, err); note = "Finished an interrupted restore."; break;
        case rp::Recovery::RedoDelete: ok = do_delete(j.seq, err); note = "Finished an interrupted restore point deletion."; break;
        case rp::Recovery::RedoActivate: {
            std::error_code ec;
            const int step = rp::activate_resume_step(fs::exists(vm_path(j.a), ec), fs::exists(vm_path(j.b), ec), fs::exists(vm_path(j.c), ec));
            if (step < 0) { note = "An interrupted Mac switch looked inconsistent and was left as it is."; clear_journal(); return; }
            // Both renames are done, but the crash may have come before vm.toml was pointed at the new folder.
            if (step == 0) { if (do_activate(j.a, j.b, j.c, 3, err)) { clear_journal(); note = "A Mac switch had finished."; } return; }
            ok = do_activate(j.a, j.b, j.c, step, err);
            note = "Finished an interrupted Mac switch.";
            if (ok) { clear_journal(); return; }
            break;
        }
        case rp::Recovery::DropPartialClone: {
            std::error_code ec;
            fs::remove_all(vm_path(j.b) + ".partial", ec);
            clear_journal();
            note = "Removed an unfinished clone.";
            return;
        }
        default: clear_journal(); note = "Removed an unknown restore point journal."; return;
    }
    if (!ok) note += " It could not be finished: " + err + " (the Mac stays stopped until this is resolved; see docs/snapshots.md)";
}

// ------------------------------------------------------------------ jobs

void SnapshotManager::set_job(const Job& j) { std::lock_guard<std::mutex> l(mu_); job_ = j; }
SnapshotManager::Job SnapshotManager::job() const { std::lock_guard<std::mutex> l(mu_); return job_; }

bool SnapshotManager::start_job(const std::string& op, bool shutdown_first, std::function<bool(std::string&)> fn, std::string& err) {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) { err = "Another restore point operation is still running."; return false; }
    Job j; j.op = op; j.state = "running"; j.message = "Starting"; j.started = now_unix();
    set_job(j);
    std::thread([this, op, shutdown_first, fn = std::move(fn)]() mutable {
        std::string e;
        bool ok = true;
        if (shutdown_first && busy_ && busy_()) {
            { std::lock_guard<std::mutex> l(mu_); job_.message = "Shutting the Mac down"; }
            if (!shutdown_ || !shutdown_(e)) { ok = false; if (e.empty()) e = "The Mac didn't shut down."; }
        }
        if (ok) {
            { std::lock_guard<std::mutex> l(mu_); job_.message = op == "restore" ? "Restoring" : op == "clone" ? "Cloning" : op == "delete" ? "Deleting" : op == "activate" ? "Switching" : op == "export" ? "Exporting" : op == "import" ? "Importing" : "Working"; }
            ok = fn(e);
        }
        {
            std::lock_guard<std::mutex> l(mu_);
            job_.state = ok ? "done" : "error";
            job_.error = ok ? "" : e;
            job_.message = ok ? "Done" : "Failed";
            job_.percent = ok ? 100 : job_.percent;
            job_.finished = now_unix();
        }
        running_.store(false);
    }).detach();
    return true;
}

#include "restore_export.inc"

} // namespace wsm::runtime
