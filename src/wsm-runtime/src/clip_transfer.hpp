#pragma once
// Clipboard images and rich text between Windows and the Mac (docs/clipboard.md). The decisions are
// clip::plan_to_mac / windows_formats (wsm/clip_model.hpp, tested); this moves the files with scp on one
// worker thread, newest first: a copy that is overtaken by a newer one, on either side, is dropped.
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "wsm/clip_model.hpp"
#include "wsm/services.hpp"

namespace wsm::runtime {

class WindowStreamer;

class ClipTransfer {
public:
    // Files pass through <wsm_root>\runtime\clip (deleted as soon as they are read or sent).
    ClipTransfer(std::string wsm_root, WindowStreamer& streamer, services::ClipboardBridge& clipboard);
    ~ClipTransfer();
    ClipTransfer(const ClipTransfer&) = delete;
    ClipTransfer& operator=(const ClipTransfer&) = delete;

    void start();
    void stop();
    // A "B <b64>" offer from the Mac (the watch thread).
    void on_mac_offer(const std::string& b64);
    // The Windows clipboard changed and holds more than text (ClipboardBridge's rich callback).
    void on_windows_change(const services::ClipboardBridge::RichClip& c);

private:
    void run();
    void to_windows(const clip::Doc& doc, uint32_t win_seq, uint64_t tick);
    void to_mac(const clip::WinClip& c, uint64_t tick);
    std::string temp_dir();
    bool superseded(uint64_t tick);     // a newer copy (either side) came in after `tick`

    std::string root_;
    WindowStreamer& streamer_;
    services::ClipboardBridge& clipboard_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    // One slot per direction, holding only the latest; `tick` orders them: when both wait, only the
    // newer one is carried out (the older would be overwritten on the other side anyway).
    uint64_t tick_ = 0;
    std::optional<clip::Doc> mac_offer_;
    uint64_t mac_tick_ = 0;
    uint32_t mac_win_seq_ = 0;                               // the Windows clipboard's sequence number when it came
    std::optional<clip::WinClip> win_change_;
    uint64_t win_tick_ = 0;
    clip::RepeatGuard guard_;
    unsigned seq_ = 0;
    std::thread worker_;
};

}  // namespace wsm::runtime
