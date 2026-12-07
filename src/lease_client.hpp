// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DRMLEASECLIENT_H
#define DRMLEASECLIENT_H

#include <functional>
#include <string>
#include <vector>

#include <cstdint>

struct wl_display;
struct wl_registry;
struct wp_drm_lease_device_v1;
struct wp_drm_lease_connector_v1;
struct wp_drm_lease_v1;

// Client for the drm-lease-v1 Wayland protocol. Connects to the compositor
// on a dedicated wl_display, leases a connector and hands out the lease fd.
class DrmLeaseClient
{
public:
    DrmLeaseClient();
    ~DrmLeaseClient();

    DrmLeaseClient(const DrmLeaseClient&) = delete;
    DrmLeaseClient& operator=(const DrmLeaseClient&) = delete;

    // One registry roundtrip; leases nothing.
    static bool compositorOffersLease();

    // Empty connectorName takes the first eligible offer; internalOnly limits
    // that to DSI/eDP/LVDS/DPI so auto-detection never grabs a headset. Blocks.
    bool acquire(const std::string& connectorName, bool internalOnly);

    // Non-blocking; call regularly so a compositor finished event is seen.
    void pumpEvents();

    int getLeaseFd() const { return leaseFd; }
    // The compositor's (first) output refresh in mHz, 0 when not known.
    int getOutputRefreshMhz() const { return outputRefreshMhz; }
    uint32_t getConnectorId() const { return leasedConnectorId; }
    bool isFinished() const { return leaseFinished; }

    struct ConnectorOffer
    {
        wp_drm_lease_connector_v1* handle = nullptr;
        std::string name;
        std::string description;
        uint32_t connectorId = 0;
        bool done = false;
    };

private:
    friend struct DrmLeaseClientCallbacks;

    bool connect();

    // Returns the final condition state; false also on connection failure.
    bool dispatchUntil(const std::function<bool()>& condition, int timeoutMs);

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wp_drm_lease_device_v1* device = nullptr;
    wp_drm_lease_v1* lease = nullptr;
    struct wl_output* output = nullptr;
    int outputRefreshMhz = 0;

    std::vector<ConnectorOffer> connectors;
    int enumFd = -1;
    int leaseFd = -1;
    uint32_t leasedConnectorId = 0;
    bool deviceDone = false;
    bool leaseFinished = false;
    bool pumpDead = false;
};

#endif // DRMLEASECLIENT_H
