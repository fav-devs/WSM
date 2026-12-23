#pragma once
// WSM's logs in <WSM folder>\logs. Every line starts with the date and time.
//
//   wsm.log      the main log: what WSM was run on (written at each start), then what happened
//                that matters, with INFO / WARN / ERROR, so a report shows what went wrong first.
//   system.txt   the PC, WSM and runtime as they were at the last start.
//   runtime.log, provision.log, window-stream.log ...  each part's own details.
//
// A file past its size limit starts over; the one before stays as <name>.1, so a problem is
// never overwritten by the next start. Writing a log never throws and never stops WSM.
#include <cstdint>
#include <sstream>
#include <string>

namespace wsm::core {

enum class LogLevel { Info, Warn, Error };

// "2026-12-17 16:30:01  ERROR  setup     text"; lines after the first are indented under the text.
std::string format_log_line(const std::string& when, LogLevel level, const std::string& area, const std::string& text);
std::string log_timestamp();   // local time, "2026-12-17 16:30:01"

// Appends `text` (its lines each with a time) to logs\<file>.
void append_log(const std::string& root, const std::string& file, const std::string& text,
                uint64_t max_bytes = 4ull << 20);
// One event in the main log, logs\wsm.log.
void log_event(const std::string& root, LogLevel level, const std::string& area, const std::string& text);

// What a failed command said last: its last line with text, for the main log.
std::string last_text_line(const std::string& output, size_t max_chars = 300);
// Before QEMU starts again: its log and macOS' serial output of the run before go to
// logs\qemu-previous.log and logs\serial-previous.log. reims-ctl starts both files over at each start,
// which erased what a crash had written by the time a report was made.
void keep_previous_run_logs(const std::string& root, const std::string& vm_dir);
// A failed reims-ctl command: one line in the main log.
void log_command_failure(const std::string& root, const std::string& area, const std::string& args, int code,
                         const std::string& output);

// `LogTo(root, "runtime.log") << "graphics: " << x;` writes one entry when the statement ends.
// With a level and area the entry also goes to the main log.
class LogTo {
public:
    LogTo(std::string root, std::string file) : root_(std::move(root)), file_(std::move(file)) {}
    LogTo(std::string root, std::string file, LogLevel level, std::string area)
        : root_(std::move(root)), file_(std::move(file)), main_(true), level_(level), area_(std::move(area)) {}
    LogTo(const LogTo&) = delete;
    LogTo& operator=(const LogTo&) = delete;
    ~LogTo();
    template <typename T> LogTo& operator<<(const T& v) { s_ << v; return *this; }
private:
    std::string root_, file_;
    bool main_ = false;
    LogLevel level_ = LogLevel::Info;
    std::string area_;
    std::ostringstream s_;
};

} // namespace wsm::core
