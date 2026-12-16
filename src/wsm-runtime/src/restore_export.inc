// Included at the end of restore_manager.cpp, inside namespace wsm::runtime: export and import of a restore point
// (docs/snapshots.md, "Backups outside the PC"). The rules and formats are in backup_export.hpp (unit tested).

namespace {

// SHA-256 of a whole file in 4 MB reads. `progress` gets 0..1; false if the file couldn't be read to the end.
bool hash_file(const std::string& path, std::string& hex, const std::function<void(double)>& progress) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::error_code ec;
    const double total = static_cast<double>(std::max<uintmax_t>(1, fs::file_size(path, ec)));
    std::vector<char> buf(4u << 20);
    bk::Sha256 h;
    uint64_t done = 0;
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = f.gcount();
        if (n <= 0) break;
        h.update(buf.data(), static_cast<size_t>(n));
        done += static_cast<uint64_t>(n);
        if (progress) progress(static_cast<double>(done) / total);
    }
    if (!f.eof()) return false;
    hex = h.hex();
    return true;
}

// Copies `from` to `to`, continuing a partial `to` (resume_offset). The caller verifies the checksum afterwards,
// so a damaged partial is caught and redone.
bool copy_resumable(const std::string& from, const std::string& to, const std::function<void(double)>& progress, std::string& err) {
    std::error_code ec;
    const uint64_t total = file_bytes(from);
    uint64_t offset = bk::resume_offset(file_bytes(to), total);
    std::ifstream in(from, std::ios::binary);
    if (!in) { err = "Couldn't read " + from; return false; }
    std::ofstream out;
    if (offset) { out.open(to, std::ios::binary | std::ios::in | std::ios::out); out.seekp(static_cast<std::streamoff>(offset)); in.seekg(static_cast<std::streamoff>(offset)); }
    else out.open(to, std::ios::binary | std::ios::trunc);
    if (!out) { err = "Couldn't write " + to; return false; }
    std::vector<char> buf(4u << 20);
    uint64_t done = offset;
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n <= 0) break;
        out.write(buf.data(), n);
        if (!out) { err = "Writing to the disk failed (is it full or disconnected?)."; return false; }
        done += static_cast<uint64_t>(n);
        if (progress && total) progress(static_cast<double>(done) / static_cast<double>(total));
    }
    out.flush();
    if (!out || !in.eof()) { err = "Copying was interrupted."; return false; }
    return true;
}

} // namespace

bool SnapshotManager::export_point(uint32_t seq, const std::string& dest_in, bool compress, std::string& err, std::string* folder_out) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    std::string dest = dest_in;
    while (dest.size() > 3 && (dest.back() == '\\' || dest.back() == '/')) dest.pop_back();
    if (!bk::valid_destination(dest, &err)) return false;
    if (bk::inside(dest, vms_) || bk::inside(dest, root_)) { err = "Choose a folder outside WSM's own folder, such as a USB drive or a network share."; return false; }
    std::error_code ec;
    if (!fs::is_directory(dest, ec)) { err = "That folder isn't reachable. Check that the drive or share is connected."; return false; }

    const std::string disk = vm_path(kDefaultDir) + "\\disk.qcow2", tag = rp::qcow2_tag(seq);
    if (!fs::exists(disk, ec)) { err = "The Mac isn't installed yet."; return false; }
    std::vector<rp::QemuSnapshot> img;
    if (!image_snapshots(disk, img, err)) return false;
    if (!std::any_of(img.begin(), img.end(), [&](const rp::QemuSnapshot& s) { return s.tag == tag; })) { err = "That restore point isn't in the disk image."; return false; }
    std::vector<rp::Point> idx; uint32_t next = 1;
    read_index(kDefaultDir, idx, next);
    rp::Point pt; pt.seq = seq; pt.name = "Restore point " + std::to_string(seq);
    for (auto& q : idx) if (q.seq == seq) pt = q;

    const std::string folder = dest + "\\" + bk::export_folder_name(seq, rp::slugify(pt.name));
    fs::create_directories(folder, ec);
    if (ec) { err = "Couldn't create the backup folder: " + ec.message(); return false; }

    // Resume: a finished manifest means there is nothing to do; a state file lets finished files be reused.
    if (fs::exists(folder + "\\" + bk::kManifestName, ec)) { err = "This restore point is already exported to " + folder + "."; return false; }
    bk::State st;
    const bool had_state = bk::state_from_json(read_all(folder + "\\" + bk::kStateName), st);
    const bool disk_ok = had_state && file_bytes(folder + "\\" + bk::kDiskName) == st.disk.bytes && st.disk.bytes > 0;
    bk::Stage stage = bk::resume_stage(had_state ? st : bk::State{}, seq, disk_ok);
    if (stage == bk::Stage::Disk) st = bk::State{};
    st.seq = seq;

    std::string info;
    uint64_t allocated = 0, virtual_bytes = 0;
    if (run("info -U --output=json \"" + disk + "\"", &info, 0) == 0) { allocated = rp::json_uint_last(info, "actual-size"); virtual_bytes = rp::json_uint_last(info, "virtual-size"); }
    if (!allocated) allocated = file_bytes(disk);
    const std::string sidecar_src = rp_dir(kDefaultDir) + "\\" + tag;
    const uint64_t estimate = bk::export_estimate(allocated, 8 * bk::kMiB);
    if (stage == bk::Stage::Disk) {
        const auto sp = fs::space(dest, ec);
        const uint64_t partial_have = file_bytes(folder + "\\" + bk::kDiskName + ".partial");
        if (ec || !bk::can_export(sp.available + partial_have, estimate, &err)) { if (ec) err = "Couldn't read the free space of that drive."; return false; }
    }

    auto set_progress = [&](double lo, double hi, double f, const char* msg) {
        std::lock_guard<std::mutex> l(mu_);
        job_.percent = lo + (hi - lo) * std::clamp(f, 0.0, 1.0);
        job_.message = msg;
    };
    auto save_state = [&] { return write_text_atomic(folder + "\\" + bk::kStateName, bk::state_to_json(st), err); };

    if (stage == bk::Stage::Disk) {
        const std::string partial = folder + "\\" + bk::kDiskName + ".partial", final_disk = folder + "\\" + bk::kDiskName;
        fs::remove(partial, ec); fs::remove(final_disk, ec);
        std::string args = "convert -p -m 4 -O qcow2 ";
        if (compress) args += "-c -o compression_type=zstd ";
        std::string out; double last = -1;
        const int rc = run(args + "-l snapshot.name=" + tag + " \"" + disk + "\" \"" + partial + "\"", &out, 0, [&](const std::string& c) {
            const double p = rp::parse_progress(c);
            if (p >= 0 && p != last) { last = p; set_progress(0, 55, p / 100.0, "Writing the backup"); }
        });
        if (rc != 0) { fs::remove(partial, ec); err = "qemu-img couldn't write the backup: " + tail(out); return false; }
        set_progress(55, 60, 0, "Checking the backup");
        if (run("check -q \"" + partial + "\"", &out, 0) != 0) { fs::remove(partial, ec); err = "The backup disk failed its check."; return false; }
        fs::rename(partial, final_disk, ec);
        if (ec) { err = "Couldn't finish the backup disk: " + ec.message(); return false; }
        std::string hex;
        if (!hash_file(final_disk, hex, [&](double f) { set_progress(60, 90, f, "Calculating the checksum"); })) { err = "Couldn't read the backup back to checksum it."; return false; }
        st.disk = {bk::kDiskName, file_bytes(final_disk), hex};
        st.next = bk::Stage::Sidecars;
        if (!save_state()) return false;
    }
    if (st.next == bk::Stage::Sidecars) {
        st.sidecars.clear();
        for (const char* f : {"OVMF_VARS.fd", "opencore.qcow2"}) {
            std::string from = sidecar_src + "\\" + f;
            if (!fs::exists(from, ec)) from = vm_path(kDefaultDir) + "\\" + f;
            if (!fs::exists(from, ec)) continue;
            const std::string to = folder + "\\" + f;
            std::string cerr_;
            if (!copy_resumable(from, to, nullptr, cerr_)) { err = cerr_; return false; }
            std::string hex;
            if (!hash_file(to, hex, nullptr)) { err = std::string("Couldn't checksum ") + f + "."; return false; }
            st.sidecars.push_back({f, file_bytes(to), hex});
        }
        st.next = bk::Stage::Manifest;
        if (!save_state()) return false;
    }
    set_progress(95, 99, 0, "Writing the manifest");
    bk::Manifest m;
    m.seq = seq; m.name = pt.name; m.notes = pt.notes; m.kind = rp::kind_name(pt.kind); m.wsm_version = "wsm";
    m.created = pt.created; m.exported = now_unix(); m.disk_virtual_bytes = virtual_bytes;
    m.files.push_back(st.disk);
    for (auto& s : st.sidecars) m.files.push_back(s);
    if (!write_text_atomic(folder + "\\" + bk::kManifestName, bk::manifest_to_json(m) + "\n", err)) return false;   // last: this is the "complete" marker
    fs::remove(folder + "\\" + bk::kStateName, ec);
    if (folder_out) *folder_out = folder;
    return true;
}

bool SnapshotManager::import_backup(const std::string& folder_in, const std::string& label_in, std::string& err, std::string* vm_dir_out) {
    std::lock_guard<std::mutex> op(op_mu_);
    if (refuse_if_busy(err)) return false;
    if (journal_pending()) { err = "A previous restore point operation was interrupted; WSM is finishing it."; return false; }
    std::string folder = folder_in;
    while (folder.size() > 3 && (folder.back() == '\\' || folder.back() == '/')) folder.pop_back();
    if (!bk::valid_destination(folder, &err)) return false;
    std::error_code ec;
    bk::Manifest m;
    { std::string text = read_all(folder + "\\" + bk::kManifestName);
      if (text.empty()) { err = fs::exists(folder + "\\" + bk::kStateName, ec) ? "That backup was never finished (no manifest). Run the export again to finish it." : "That folder has no WSM backup (manifest.json is missing)."; return false; }
      if (!bk::manifest_from_json(text, m, err)) return false; }
    uint64_t total = 0;
    for (auto& f : m.files) {
        if (!fs::exists(folder + "\\" + f.name, ec)) { err = "The backup is incomplete: " + f.name + " is missing."; return false; }
        if (file_bytes(folder + "\\" + f.name) != f.bytes) { err = "The backup is damaged: " + f.name + " has the wrong size."; return false; }
        total += f.bytes;
    }
    if (!fs::exists(vm_path(kDefaultDir) + "\\vm.toml", ec)) { err = "Set up the Mac on this PC first; importing borrows its configuration."; return false; }
    const auto sp = fs::space(vms_, ec);
    if (ec || !bk::can_import(total, sp.available, static_cast<uint64_t>(settings().reserve_gb) * rp::kGiB, &err)) { if (ec) err = "Couldn't read the free space of this PC's drive."; return false; }

    const std::string label = rp::clean_label(label_in.empty() ? m.name : label_in, "Imported backup");
    std::vector<std::string> existing;
    for (const auto& de : fs::directory_iterator(vms_, ec)) existing.push_back(de.path().filename().string());
    const std::string dest = rp::clone_dir_name(label, existing), partial = vm_path(dest) + ".partial";
    fs::create_directories(partial, ec);              // an earlier interrupted import's partial folder is reused: files resume
    if (ec) { err = "Couldn't create the folder for the imported Mac."; return false; }

    auto set_progress = [&](double lo, double hi, double f, const std::string& msg) {
        std::lock_guard<std::mutex> l(mu_);
        job_.percent = lo + (hi - lo) * std::clamp(f, 0.0, 1.0);
        job_.message = msg;
    };
    double done_bytes = 0;
    for (auto& f : m.files) {
        const std::string from = folder + "\\" + f.name, to = partial + "\\" + f.name;
        const double base = done_bytes / static_cast<double>(std::max<uint64_t>(1, total));
        const double span = static_cast<double>(f.bytes) / static_cast<double>(std::max<uint64_t>(1, total));
        std::string cerr_;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!copy_resumable(from, to, [&](double p) { set_progress(0, 85, base + span * p, "Copying the backup"); }, cerr_)) { err = cerr_; return false; }   // keep the partial: the next run resumes
            std::string hex;
            if (!hash_file(to, hex, [&](double p) { set_progress(85, 95, p, "Checking the copy"); })) { err = "Couldn't read the copied file."; return false; }
            const auto c = bk::check_file(true, file_bytes(to), hex, f);
            if (c == bk::Check::Ok) break;
            fs::remove(to, ec);                       // a damaged partial or a damaged source: redo once, then give up
            if (attempt == 1) { fs::remove_all(partial, ec); err = "The backup file " + f.name + " is damaged (checksum mismatch). Nothing was imported."; return false; }
        }
        done_bytes += static_cast<double>(f.bytes);
    }
    std::string out;
    // The manifest's checksums only say the files arrived as written, not who wrote them. A qcow2 header can name a backing
    // file (the Mac reads that host file) or an external data file (the Mac's writes land in it): a WSM export never has either.
    if (run("info --output=json \"" + partial + "\\" + bk::kDiskName + "\"", &out, 0) != 0 ||
        out.find("\"backing-filename\"") != std::string::npos || out.find("\"full-backing-filename\"") != std::string::npos ||
        out.find("\"data-file\"") != std::string::npos) {
        fs::remove_all(partial, ec); err = "The imported disk refers to other files on this PC (a backing or data file). Nothing was imported."; return false;
    }
    out.clear();
    if (run("check -q \"" + partial + "\\" + bk::kDiskName + "\"", &out, 0) != 0) { fs::remove_all(partial, ec); err = "The imported disk failed its check."; return false; }

    std::set<int> used;
    for (const auto& v : vms()) used.insert(v.ssh_port);
    int port = 0;
    for (int p = 2223; p < 2323 && !port; ++p) if (!used.count(p) && tcp_port_free(p)) port = p;
    if (!port) port = pick_free_ssh_port(2223);
    std::random_device rd;
    const std::string mac = rp::mac_from_bytes(static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()), static_cast<uint8_t>(rd()));
    const std::string toml = rp::retarget_vm_toml(read_toml(kDefaultDir), fwd(vm_path(kDefaultDir)), fwd(vm_path(dest)), dest, mac, port);
    if (toml.empty()) { err = "The Mac's configuration couldn't be read."; return false; }
    for (const char* f : {"OVMF_CODE.fd", "OVMF-License.txt", "OVMF-OvmfPkg-License.txt"}) {        // read-only firmware: from the active Mac
        if (fs::exists(vm_path(kDefaultDir) + "\\" + f, ec)) fs::copy_file(vm_path(kDefaultDir) + "\\" + f, partial + "\\" + f, fs::copy_options::overwrite_existing, ec);
    }
    std::string e2;
    if (!write_text_atomic(partial + "\\vm.toml", toml, e2)) { err = e2; return false; }
    const std::string meta = "{\"label\":\"" + rp::journal_escape(label) + "\",\"source\":\"" + rp::journal_escape("imported backup of restore point " + std::to_string(m.seq)) +
                             "\",\"created\":" + std::to_string(now_unix()) + "}\n";
    if (!write_text_atomic(partial + "\\wsm-vm.json", meta, e2)) { err = e2; return false; }
    fs::create_directories(partial + "\\logs", ec);
    fs::rename(partial, vm_path(dest), ec);
    if (ec) { err = "Couldn't put the imported Mac in place: " + ec.message(); return false; }
    if (vm_dir_out) *vm_dir_out = dest;
    return true;
}
