// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DRMLEASETOUCH_H
#define DRMLEASETOUCH_H

#include <atomic>
#include <string>
#include <thread>

// Receives touches as coordinates normalized to the panel (0..1).
class TouchSink
{
public:
    virtual ~TouchSink() = default;
    // Return false to ignore this contact until it lifts.
    virtual bool touchPressed(float nx, float ny) = 0;
    virtual void touchMoved(float nx, float ny) = 0;
    virtual void touchReleased() = 0;
};

// Feeds a touchscreen evdev device to a TouchSink as normalized panel
// coordinates; no windowing system delivers input for a leased panel. The
// device is grabbed so the compositor stops seeing it.
class DrmLeaseTouch
{
public:
    // devicePath: an evdev node path, an evdev device name, or "auto".
    DrmLeaseTouch(TouchSink& screen, std::string devicePath);
    ~DrmLeaseTouch();

    DrmLeaseTouch(const DrmLeaseTouch&) = delete;
    DrmLeaseTouch& operator=(const DrmLeaseTouch&) = delete;

private:
    void run();
    int openDevice();
    void readLoop(int fd);

    TouchSink& screen;
    std::string devicePath;
    bool swapXY = false;
    bool invertX = false;
    bool invertY = false;
    std::atomic<bool> stopRequested{false};
    std::thread thread;
};

#endif // DRMLEASETOUCH_H
