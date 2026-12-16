#pragma once
// Dragging files out of a Mac app onto Windows (docs/drag-out.md). The rules are macdrag::Gate / plan
// (wsm/drag_model.hpp, tested); this is the glue: it watches the left button, takes D offers from the
// guest, and when the compositor reports that the pointer left the Mac windows, cancels the Mac's drag
// (Esc, then the button up), hands the compositor the files for a Windows drag, and copies the ones not on
// a shared drive (staged in the guest, then scp) while the user is still dragging.
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "wsm/compositor.hpp"
#include "wsm/drag_model.hpp"
#include "wsm/protocol.hpp"

namespace wsm::runtime {

class WindowStreamer;

class DragOut {
public:
    struct Input {   // the same path as the compositor's input callbacks
        std::function<void(const proto::InputKeyEvent&)> key;
        std::function<void(const proto::InputMouseButtonEvent&)> button;
    };
    using DrivesFn = std::function<std::vector<std::string>()>;   // shared drive letters; empty when sharing is off

    DragOut(std::string wsm_root, WindowStreamer& streamer, Input input, DrivesFn drives);
    DragOut(const DragOut&) = delete;
    DragOut& operator=(const DragOut&) = delete;

    void on_offer(const std::string& b64);                          // a D line (the watch thread)
    void on_mouse_button(const proto::InputMouseButtonEvent& ev);   // every button event (the window thread)
    std::optional<compositor::OutgoingDrag> on_leave(uint64_t window_id);   // compositor drag_out callback

private:
    std::string root_;
    WindowStreamer& streamer_;
    Input input_;
    DrivesFn drives_;
    std::mutex mu_;
    macdrag::Gate gate_;
    proto::InputMouseButtonEvent press_{};
};

}  // namespace wsm::runtime
