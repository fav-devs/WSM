#pragma once
// The WSM guest payload, host side (docs/guest-bundle.md).
//
// The Windows host ships one deterministic bundle, built by scripts/build-guest-bundle.py:
//     <install>\guest\wsm-guest.json        index: {"version","content_id","min_host_version","zip","zip_sha256","zip_size"}
//     <install>\guest\wsm-guest-<v>.zip     top directory wsm-guest-<v>/ with wsmg, guest-manifest.json, shims/, src/, bin/?
// wsmd asks the guest what is installed (`wsmg status --json` over ssh). When the content differs, it
// copies the zip to ~/Library/Caches/WSM/inbox/, and the install script unpacks it and runs
// `wsmg install --from ... --host-version <this host> --expect-content-id <id>`. wsmg checks every file
// against the manifest, builds, publishes and self-checks. If anything fails, it rolls back. Nothing
// changes when the guest already has the same content.
//
// Everything in this file except the Io callbacks is pure and portable: std::filesystem, no Windows or
// ssh calls. tests/wsm_guest_bundle_tests.cpp runs it on Linux and on Windows.
//
// Daemon endpoints: AsyncUpdater::handle_api (wsmd; an install can compile for minutes, so it runs on
// a worker thread and the HTTP loop only reads the last result):
//   GET  /api/guest/status   {"host_version","bundle":{...}|null,"guest":{...},"action","reason","last":{...}|null,
//                             "busy":bool,"checked_ms":<ms>|0}
//   POST /api/guest/check    look at the guest again (no install)             -> 202 {"ok":true,"started":true} | 409 busy
//   POST /api/guest/update   body {"force":bool}? -> install when needed      -> 202 | 409 busy
// Updater::handle_api is the synchronous form (tests, tools).
#include <cstdint>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <vector>

namespace wsm::runtime::guestbundle {

// ---------------------------------------------------------------- versions
// MAJOR.MINOR.PATCH[-PRERELEASE]. This is the same rule as wsmg's version_ge: a release sorts after its
// own pre-releases, and pre-release tags compare as byte strings.
struct Version { int major = 0, minor = 0, patch = 0; std::string pre; };
bool parse_version(const std::string& s, Version& out);
// -1, 0, 1; std::nullopt when either string is not a valid version.
std::optional<int> compare_versions(const std::string& a, const std::string& b);

// ---------------------------------------------------------------- sha256
class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t len);
    std::string hex();   // finishes; call once
private:
    void block(const unsigned char* p);
    uint32_t h_[8];
    unsigned char buf_[64];
    size_t used_ = 0;
    uint64_t total_ = 0;
};
std::string sha256_hex(const std::string& data);
std::optional<std::string> sha256_file(const std::string& path);   // nullopt: cannot read
bool is_sha256_hex(const std::string& s);                           // 64 lower-case hex digits

// ---------------------------------------------------------------- index + manifest
struct Index {
    std::string version, content_id, min_host_version, zip, zip_sha256;
    uint64_t zip_size = 0;
};
bool parse_index(const std::string& json, Index& out, std::string* err = nullptr);

struct FileEntry { std::string path, mode, sha256; uint64_t size = 0; };
struct Manifest {
    int schema = 0;
    std::string name, version, min_host_version, min_macos, content_id;
    std::vector<FileEntry> files;   // sorted by path, unique
};
// Validates everything wsmg would check: the version, safe paths ([A-Za-z0-9._/+-], no "..", not
// absolute), modes 644/755, sha256 values, sorted unique paths, and the content_id recomputed from the files.
bool parse_manifest(const std::string& json, Manifest& out, std::string* err = nullptr);
// sha256 of "<sha256> <mode> <path>\n" for every file, sorted by path (byte order).
std::string content_id(const std::vector<FileEntry>& files);
bool safe_payload_path(const std::string& p);
// Every manifest file exists under dir with its size and sha256 (the guest does the same check in
// wsmg). Returns the paths that do not match.
std::vector<std::string> verify_payload_dir(const std::string& dir, const Manifest& m);
// The zip next to the index: size and sha256 match the index. Returns an error, or "" when it is good.
std::string verify_zip(const std::string& zip_path, const Index& idx);

// ---------------------------------------------------------------- guest state + decision
struct GuestStatus {
    bool reachable = false;   // the ssh command ran
    bool installed = false;
    std::string version, content_id, min_host_version, previous;
    bool built = false;
    std::vector<std::string> agents;
};
// The guest's output of status_command(). stdout and stderr are mixed, so this takes the last line
// that parses as a JSON object.
bool parse_status(const std::string& output, GuestStatus& out);
std::string status_command();

enum class Action { None, Install, HostTooOld, NoBundle, GuestUnreachable };
const char* action_name(Action a);
struct Plan { Action action = Action::None; std::string reason; };
// The host's bundle is the source of truth. The guest gets it whenever its content_id differs, even when
// the guest's version number is higher (after the Windows side was downgraded), because the bundle is
// what this host was tested with. force reinstalls identical content.
Plan decide(const std::optional<Index>& bundle, const GuestStatus& guest, const std::string& host_version, bool force);

// ---------------------------------------------------------------- install
// Where the zip goes, relative to the guest home (WindowStreamer::copy_to_guest).
std::string inbox_rel(const Index& idx);
// The /bin/sh script that installs a copied zip. It checks the zip's sha256 again, unpacks with
// `ditto -x -k` into a mktemp dir, runs wsmg install, and deletes the zip and the temp dir whatever happens.
// Its exit code is wsmg's: 0 ok, 3 payload rejected, 4 host too old, 6 build failed, 7 rolled back.
// Every value it embeds was validated by parse_index, so nothing needs shell quoting. Returns "" for an
// index that did not validate.
std::string install_script(const Index& idx, const std::string& host_version, bool force);

// ---------------------------------------------------------------- daemon glue
struct Io {
    // Runs a /bin/sh script in the guest (run_guest_script_stdin): the exit code, -1 when it could not
    // run; output in *out.
    std::function<int(const std::string& script, std::string* out)> exec;
    // copy_to_guest(local, remote_rel)
    std::function<bool(const std::string& local, const std::string& remote_rel)> copy;
};
struct Result {
    bool ran = false;          // an install was attempted
    int exit_code = 0;
    std::string message;       // a summary for logs and the Manager page (the last output line)
};
struct ApiResponse { int status = 200; std::string json; };

class Updater {
public:
    // dir: the host's guest bundle directory (wsm-guest.json + the zip). host_version: kWsmVersion.
    Updater(std::string dir, std::string host_version) : dir_(std::move(dir)), host_(std::move(host_version)) {}
    std::optional<Index> load_index(std::string* err = nullptr) const;
    GuestStatus query(const Io& io) const;
    // decide(), then copy + install when needed. Not thread safe: call from one worker at a time.
    Result update(const Io& io, bool force, Plan* plan_out = nullptr, GuestStatus* guest_out = nullptr);
    std::string status_json(const Io& io) const;
    std::optional<ApiResponse> handle_api(const std::string& method, const std::string& path, const std::string& body,
                                          const Io& io);
    const std::optional<Result>& last() const { return last_; }
    // The status document for a guest state and plan (the GET /api/guest/status body).
    std::string doc(const std::optional<Index>& idx, const GuestStatus& g, const Plan& p) const;
    const std::string& host_version() const { return host_; }
private:
    std::string dir_, host_;
    std::optional<Result> last_;
};

// Runs Updater jobs on one worker thread at a time and keeps the last status document, so callers
// (the HTTP loop, the tray thread) never wait for ssh or a build. Thread safe.
class AsyncUpdater {
public:
    enum class Job { Check, Update, ForceUpdate };
    AsyncUpdater(std::string dir, std::string host_version) : up_(std::move(dir), std::move(host_version)) {}
    ~AsyncUpdater();
    AsyncUpdater(const AsyncUpdater&) = delete;
    AsyncUpdater& operator=(const AsyncUpdater&) = delete;
    // false when a job is already running. io must stay valid until the job ends (the destructor waits).
    bool start(const Io& io, Job job, int64_t now_ms);
    bool busy() const { return busy_.load(); }
    void wait();                                    // until the current job (if any) ends
    std::string status_json() const;                // the last document + "busy" + "checked_ms"
    std::optional<Result> last_result() const;
    std::optional<ApiResponse> handle_api(const std::string& method, const std::string& path, const std::string& body,
                                          const Io& io, int64_t now_ms);
private:
    Updater up_;
    mutable std::mutex mu_;                         // doc_, checked_ms_, last_, worker_
    std::string doc_;
    int64_t checked_ms_ = 0;
    std::optional<Result> last_;
    std::atomic<bool> busy_{false};
    std::thread worker_;
};

}  // namespace wsm::runtime::guestbundle
