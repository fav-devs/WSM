#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wsm::services {

// Bidirectional Windows Clipboard Bridge
class ClipboardBridge {
public:
    ClipboardBridge();
    ~ClipboardBridge();

    using TextCallback = std::function<void(const std::string& utf8_text)>;
    // Formats beyond text (docs/clipboard.md). Empty = not on the clipboard. html_cf is Windows' "HTML
    // Format" (header + UTF-8), rtf "Rich Text Format", png the registered "PNG" format, dib CF_DIB.
    struct RichClip {
        bool has_text = false;
        std::string text, html_cf, rtf, png, dib;
    };
    using RichCallback = std::function<void(const RichClip&)>;

    bool start(TextCallback on_host_clipboard_change);
    void stop();
    // Before start(): called (on the clipboard thread, after the text callback) when a change holds
    // HTML, RTF, PNG or (with nothing else) a bitmap. Changes made by set_host_text/set_host_rich are not reported.
    void set_rich_callback(RichCallback on_rich);
    bool set_host_text(const std::string& utf8_text);
    // Every format of one copy at once (text included); true when at least one was set.
    bool set_host_rich(const RichClip& clip);
    // The clipboard's sequence number right after our last write (0 = none yet).
    uint32_t own_sequence() const;
    std::string get_host_text() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Low-Latency WASAPI Audio Output Bridge (CoreAudio PCM -> Windows WASAPI)
class WasapiAudioBridge {
public:
    WasapiAudioBridge();
    ~WasapiAudioBridge();

    bool initialize(uint32_t sample_rate = 48000, uint16_t channels = 2);
    void shutdown();
    bool write_float_pcm(const float* interleaved_samples, uint32_t frame_count);
    std::string device_name() const;
    bool is_initialized() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Shared Folder Security & Mapping Manager
struct SharedFolderMapping {
    std::string id;
    std::string host_path;
    std::string guest_mount; // e.g., /Volumes/WSM-Shared/<id>
    bool read_only = false;
};

class SharedFolderManager {
public:
    bool add_mapping(const SharedFolderMapping& mapping, std::string& err);
    bool remove_mapping(const std::string& id);
    std::vector<SharedFolderMapping> list() const;
    // Validates that a relative guest path stays strictly inside the mapped host folder
    bool resolve_safe_host_path(const std::string& mapping_id, const std::string& rel_path, std::string& out_path) const;

private:
    std::vector<SharedFolderMapping> mappings_;
};

} // namespace wsm::services
