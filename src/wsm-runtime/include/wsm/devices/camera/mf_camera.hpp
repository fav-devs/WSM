#pragma once
// Windows side of the WSM Camera (docs/virtual-devices.md, "Camera"): Media Foundation capture of a chosen webcam,
// delivered to the Mac over a CAMERA bus channel as NV12 (or YUY2) images. Windows only; implementation in
// src/devices/mf_camera.cpp. Pure parts (formats, fragmenting) are in frames.hpp.
//
// Privacy: the Windows camera is opened only between the Mac's CAM_CTRL start and stop (a Mac app is actually using the
// camera), so the camera light means what it says on both systems. Windows consent ("Let desktop apps access your
// camera") is checked first: denied -> CAM_STATE 2 and nothing is opened.
#ifdef _WIN32
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../../bus/ring.hpp"
#include "../../bus/wsm_bus_devices.h"
#include "frames.hpp"

namespace wsm::devices::camera {

struct CameraInfo {
    std::wstring symbolic_link;   // stable id, stored in the config
    std::string name;             // friendly name, UTF-8
    std::vector<wsmbus_cam_format> formats;   // native formats, as offered to the Mac (raw sizes; MJPEG-only sizes are
                                              // listed as NV12 because Media Foundation decodes them for us)
};

std::vector<CameraInfo> list_cameras();
bool camera_consent_denied();

class CameraChannelRunner {
public:
    CameraChannelRunner(std::wstring symbolic_link, const wsmbus_cam_open& params, bus::Ring* to_mac, bus::Ring* from_mac,
                        std::function<void()> notify);
    ~CameraChannelRunner();
    CameraChannelRunner(const CameraChannelRunner&) = delete;
    CameraChannelRunner& operator=(const CameraChannelRunner&) = delete;
    // Checks the parameters and starts the control thread (the camera itself opens on CAM_CTRL start).
    int32_t start();
    void stop();
    SendStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::devices::camera
#endif
