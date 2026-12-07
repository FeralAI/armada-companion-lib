// SPDX-License-Identifier: GPL-2.0-or-later
//
// Leased panel output: KMS atomic commits on the lease fd, rendering with a
// private EGL context on a GBM device created from that same fd, and touch
// from evdev. Nothing here touches the caller's graphics context.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include "companion.h"
#include "lease_client.hpp"
#include "log.hpp"
#include "touch.hpp"

using companion_log::Log;
using companion_log::LogLevel;

#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#define EGL_NO_NATIVE_FENCE_FD_ANDROID -1
#endif
#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif

namespace
{

const char* kVertexShader = R"(#version 300 es
in vec2 aPos;
in vec2 aTex;
out vec2 vTex;
void main()
{
    vTex = aTex;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

// Frames are uploaded as RGBA bytes: XRGB8888 words arrive as B,G,R,X and
// need swizzling, RGBA8888 frames don't.
const char* kFragmentShader = R"(#version 300 es
precision mediump float;
uniform sampler2D uTex;
uniform bool uSwizzle;
in vec2 vTex;
out vec4 oColor;
void main()
{
    vec4 t = texture(uTex, vTex);
    oColor = vec4(uSwizzle ? t.bgr : t.rgb, 1.0);
}
)";

// Clockwise content rotation from the connector's "panel orientation", or -1.
int readPanelOrientation(int fd, uint32_t connectorId)
{
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, connectorId, DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return -1;
    int rotation = -1;
    for (uint32_t i = 0; i < props->count_props && rotation < 0; i++)
    {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop)
            continue;
        if (strcmp(prop->name, "panel orientation") == 0)
        {
            for (int j = 0; j < prop->count_enums; j++)
            {
                if (prop->enums[j].value != props->prop_values[i])
                    continue;
                const char* name = prop->enums[j].name;
                if (strcmp(name, "Normal") == 0) rotation = 0;
                else if (strcmp(name, "Upside Down") == 0) rotation = 180;
                else if (strcmp(name, "Left Side Up") == 0) rotation = 270;
                else if (strcmp(name, "Right Side Up") == 0) rotation = 90;
                break;
            }
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return rotation;
}

uint32_t findPropertyId(int fd, uint32_t objectId, uint32_t objectType, const char* name)
{
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, objectId, objectType);
    if (!props)
        return 0;
    uint32_t id = 0;
    for (uint32_t i = 0; i < props->count_props && !id; i++)
    {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop)
            continue;
        if (strcmp(prop->name, name) == 0)
            id = prop->prop_id;
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

GLuint compileShader(GLenum type, const char* source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512]{};
        glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        Log(LogLevel::Error, "companion: shader compile failed: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

struct Rect
{
    float x = 0, y = 0, w = 0, h = 0; // logical panel pixels
};

} // namespace

struct companion final : TouchSink
{
    // --- lease and KMS -------------------------------------------------
    std::unique_ptr<DrmLeaseClient> client;
    int leaseFd = -1;
    uint32_t connectorId = 0, crtcId = 0, planeId = 0, modeBlobId = 0;
    uint32_t connectorCrtcIdProp = 0, crtcModeIdProp = 0, crtcActiveProp = 0;
    struct
    {
        uint32_t fbId, crtcId, srcX, srcY, srcW, srcH, crtcX, crtcY, crtcW, crtcH, inFenceFd;
    } planeProps{};
    drmModeModeInfo mode{};
    // Modes at the preferred mode's size, for refresh switching.
    std::vector<drmModeModeInfo> sizeModes;
    int refreshPolicy = COMPANION_REFRESH_MAIN;
    int followedRefreshMhz = -1;
    const drmModeModeInfo& pickMode(int targetMhz) const;
    void followMainRefresh();
    int rotation = 0; // quarter turns clockwise
    int logicalW = 0, logicalH = 0;

    // --- render thread state ---------------------------------------------
    struct Buffer
    {
        gbm_bo* bo = nullptr;
        uint32_t fbId = 0;
        EGLImage image = EGL_NO_IMAGE;
        GLuint texture = 0, fbo = 0;
    };
    gbm_device* gbm = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    Buffer buffers[2];
    int nextBuffer = 0;
    GLuint program = 0, vbo = 0, vao = 0, contentTex = 0;
    GLint swizzleLoc = -1;
    int contentTexW = 0, contentTexH = 0;
    bool useFence = false;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupFenceFd = nullptr;
    bool modeSet = false;
    bool flipPending = false;
    uintptr_t flipCookie = 0;
    std::chrono::steady_clock::time_point flipSince;

    std::thread renderThread;
    int wakeFd = -1;

    // COMPANION_STATS=1: frames submitted/shown per second and flip timing.
    bool stats = false;
    std::atomic<unsigned> statSubmits{0};
    unsigned statPresents = 0;
    std::atomic<unsigned> statDropped{0};
    double statFlipMsSum = 0, statFlipMsMax = 0, statDrawMsSum = 0;
    std::chrono::steady_clock::time_point statSince;
    void logStats();
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> dead{false};

    // --- mailbox (caller -> render thread) -------------------------------
    std::mutex frameMutex;
    std::vector<uint32_t> pendingPixels;
    companion_frame pendingFrame{};
    bool hasPending = false;
    bool clearPending = false;
    // A pending dma-buf instead of pixels (pendingFd is the library's dup).
    bool pendingIsDmabuf = false;
    companion_dmabuf pendingDmabuf{};
    int pendingFd = -1;
    // Buffers the caller mustn't write: pending, being drawn, or on a flip
    // that hasn't completed. Guarded by frameMutex.
    std::unordered_map<uint64_t, int> dmabufBusy;
    std::vector<uint64_t> forgetQueue;
    void releaseDmabuf(uint64_t id);

    // --- dma-buf imports (render thread) ----------------------------------
    struct Import
    {
        EGLImage image = EGL_NO_IMAGE;
        GLuint texture = 0;
        int width = 0, height = 0;
        uint32_t fourcc = 0, offset = 0, stride = 0;
        uint64_t modifier = 0;
    };
    std::unordered_map<uint64_t, Import> imports;
    // Direct scanout: a dma-buf exactly the panel's size goes straight to the
    // plane as a KMS framebuffer, with no GL draw. The panel keeps reading a
    // buffer until a later flip replaces it.
    struct Scanout
    {
        uint32_t fbId = 0, gem = 0;
        int width = 0, height = 0;
        uint32_t fourcc = 0, offset = 0, stride = 0;
        uint64_t modifier = 0;
    };
    std::unordered_map<uint64_t, Scanout> scanouts;
    bool scanoutDisabled = false;
    bool displayedDirect = false;      // the plane shows a direct-scanout dma-buf
    uint64_t displayedDirectId = 0;
    bool flipIsDirect = false;         // the pending flip shows a direct-scanout dma-buf
    std::vector<uint64_t> scanoutRemovals; // forgotten while still on screen
    uint32_t scanoutFb(const companion_dmabuf& buf, int fd);
    void destroyScanout(Scanout& s);
    void flipCompleted(bool direct, uint64_t id);
    bool modifierImport = false;
    bool haveFlipDmabuf = false;  // the pending flip shows a dma-buf frame
    uint64_t flipDmabufId = 0;
    GLuint importDmabuf(const companion_dmabuf& buf, int fd);
    void destroyImport(Import& imp);

    // --- content rect and touch (render/touch/caller threads) -------------
    std::mutex touchMutex;
    Rect shownRect;         // where content is on the panel; w == 0 when none
    bool touchDown = false;
    bool tapLatch = false;
    float touchX = 0, touchY = 0;
    std::unique_ptr<DrmLeaseTouch> touch;

    ~companion() override;

    bool open(const companion_config& config);
    bool setupKMS();
    bool commit(uint32_t fbId, bool modeset, int inFence);

    void renderLoop(std::promise<bool>& ready);
    bool initGL();
    void deinitGL();
    bool createBuffer(Buffer& buf, bool modifierImport);
    void destroyBuffer(Buffer& buf);
    void handleDrmEvents();
    // Draws pixels (uploaded first) or an already-imported texture; null frame = black.
    bool present(const companion_frame* frame, const std::vector<uint32_t>* pixels, GLuint texture = 0);
    int createFence();
    void wake();

    // Logical (rotated) normalized coords -> physical normalized coords.
    void toPhysical(float u, float v, float& px, float& py) const;
    void toLogical(float px, float py, float& u, float& v) const;

    bool touchPressed(float nx, float ny) override;
    void touchMoved(float nx, float ny) override;
    void touchReleased() override;
};

// ---------------------------------------------------------------------------
// Lease and KMS

bool companion::open(const companion_config& config)
{
    refreshPolicy = config.refresh;
    if (const char* env = getenv("COMPANION_REFRESH"); env && env[0])
        refreshPolicy = strcmp(env, "main") == 0 ? COMPANION_REFRESH_MAIN
                      : strcmp(env, "preferred") == 0 ? COMPANION_REFRESH_PREFERRED
                      : atoi(env);
    client = std::make_unique<DrmLeaseClient>();
    const std::string connectorName = config.connector ? config.connector : "";
    if (!client->acquire(connectorName, connectorName.empty()))
        return false;
    leaseFd = client->getLeaseFd();
    connectorId = client->getConnectorId();

    if (!setupKMS())
        return false;

    int degrees = config.rotation;
    if (degrees < 0)
    {
        degrees = readPanelOrientation(leaseFd, connectorId);
        if (degrees < 0)
            degrees = 0;
    }
    rotation = ((degrees % 360) + 360) % 360 / 90;
    logicalW = (rotation & 1) ? mode.vdisplay : mode.hdisplay;
    logicalH = (rotation & 1) ? mode.hdisplay : mode.vdisplay;

    wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wakeFd < 0)
        return false;

    std::promise<bool> ready;
    std::future<bool> readyFuture = ready.get_future();
    renderThread = std::thread([this, &ready] { renderLoop(ready); });
    if (!readyFuture.get())
        return false;

    const char* touchDevice = config.touch_device;
    if (!touchDevice)
        touchDevice = "auto";
    if (touchDevice[0] != '\0')
        touch = std::make_unique<DrmLeaseTouch>(*this, touchDevice);

    Log(LogLevel::Info, "companion: panel ready, %ux%u@%u, rotation %d, %s\n",
        mode.hdisplay, mode.vdisplay, mode.vrefresh, rotation * 90,
        useFence ? "flips wait on a GPU fence" : "flips wait on glFinish");
    return true;
}

bool companion::setupKMS()
{
    drmSetClientCap(leaseFd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    if (drmSetClientCap(leaseFd, DRM_CLIENT_CAP_ATOMIC, 1))
    {
        Log(LogLevel::Error, "companion: atomic modesetting is not available on the lease fd\n");
        return false;
    }

    drmModeConnector* connector = drmModeGetConnector(leaseFd, connectorId);
    if (!connector || connector->count_modes < 1)
    {
        Log(LogLevel::Error, "companion: failed to read a mode from the leased connector\n");
        if (connector)
            drmModeFreeConnector(connector);
        return false;
    }
    mode = connector->modes[0];
    for (int i = 0; i < connector->count_modes; i++)
    {
        if (connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
        {
            mode = connector->modes[i];
            break;
        }
    }
    for (int i = 0; i < connector->count_modes; i++)
    {
        if (connector->modes[i].hdisplay == mode.hdisplay && connector->modes[i].vdisplay == mode.vdisplay)
            sizeModes.push_back(connector->modes[i]);
    }
    if (refreshPolicy > 0)
        mode = pickMode(refreshPolicy * 1000);
    else if (refreshPolicy == COMPANION_REFRESH_MAIN && client->getOutputRefreshMhz() > 0)
    {
        followedRefreshMhz = client->getOutputRefreshMhz();
        mode = pickMode(followedRefreshMhz);
    }

    drmModeRes* res = drmModeGetResources(leaseFd);
    if (!res)
    {
        drmModeFreeConnector(connector);
        Log(LogLevel::Error, "companion: drmModeGetResources failed on the lease fd\n");
        return false;
    }
    // possible_crtcs is remapped by the kernel to the lessee's CRTC list.
    int crtcIndex = -1;
    for (int e = 0; e < connector->count_encoders && !crtcId; e++)
    {
        drmModeEncoder* encoder = drmModeGetEncoder(leaseFd, connector->encoders[e]);
        if (!encoder)
            continue;
        for (int c = 0; c < res->count_crtcs; c++)
        {
            if (encoder->possible_crtcs & (1u << c))
            {
                crtcId = res->crtcs[c];
                crtcIndex = c;
                break;
            }
        }
        drmModeFreeEncoder(encoder);
    }
    if (!crtcId && res->count_crtcs == 1)
    {
        crtcId = res->crtcs[0];
        crtcIndex = 0;
    }
    drmModeFreeResources(res);
    drmModeFreeConnector(connector);
    if (!crtcId)
    {
        Log(LogLevel::Error, "companion: no leased CRTC can drive connector %u\n", connectorId);
        return false;
    }

    drmModePlaneRes* planes = drmModeGetPlaneResources(leaseFd);
    if (!planes)
        return false;
    for (uint32_t i = 0; i < planes->count_planes && !planeId; i++)
    {
        drmModePlane* plane = drmModeGetPlane(leaseFd, planes->planes[i]);
        if (!plane)
            continue;
        if (plane->possible_crtcs & (1u << crtcIndex))
        {
            for (uint32_t f = 0; f < plane->count_formats; f++)
            {
                if (plane->formats[f] == DRM_FORMAT_XRGB8888)
                {
                    planeId = plane->plane_id;
                    break;
                }
            }
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    if (!planeId)
    {
        Log(LogLevel::Error, "companion: no leased XRGB8888 plane for CRTC %u\n", crtcId);
        return false;
    }

    struct { uint32_t obj, type; const char* name; uint32_t* out; } required[] = {
        {connectorId, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", &connectorCrtcIdProp},
        {crtcId, DRM_MODE_OBJECT_CRTC, "MODE_ID", &crtcModeIdProp},
        {crtcId, DRM_MODE_OBJECT_CRTC, "ACTIVE", &crtcActiveProp},
        {planeId, DRM_MODE_OBJECT_PLANE, "FB_ID", &planeProps.fbId},
        {planeId, DRM_MODE_OBJECT_PLANE, "CRTC_ID", &planeProps.crtcId},
        {planeId, DRM_MODE_OBJECT_PLANE, "SRC_X", &planeProps.srcX},
        {planeId, DRM_MODE_OBJECT_PLANE, "SRC_Y", &planeProps.srcY},
        {planeId, DRM_MODE_OBJECT_PLANE, "SRC_W", &planeProps.srcW},
        {planeId, DRM_MODE_OBJECT_PLANE, "SRC_H", &planeProps.srcH},
        {planeId, DRM_MODE_OBJECT_PLANE, "CRTC_X", &planeProps.crtcX},
        {planeId, DRM_MODE_OBJECT_PLANE, "CRTC_Y", &planeProps.crtcY},
        {planeId, DRM_MODE_OBJECT_PLANE, "CRTC_W", &planeProps.crtcW},
        {planeId, DRM_MODE_OBJECT_PLANE, "CRTC_H", &planeProps.crtcH},
    };
    for (auto& r : required)
    {
        *r.out = findPropertyId(leaseFd, r.obj, r.type, r.name);
        if (!*r.out)
        {
            Log(LogLevel::Error, "companion: object %u has no '%s' property\n", r.obj, r.name);
            return false;
        }
    }
    planeProps.inFenceFd = findPropertyId(leaseFd, planeId, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");

    if (drmModeCreatePropertyBlob(leaseFd, &mode, sizeof(mode), &modeBlobId))
    {
        Log(LogLevel::Error, "companion: drmModeCreatePropertyBlob failed: %s\n", strerror(errno));
        return false;
    }
    Log(LogLevel::Info, "companion: connector %u crtc %u plane %u\n", connectorId, crtcId, planeId);
    return true;
}

static int modeRefreshMhz(const drmModeModeInfo& m)
{
    if (m.htotal && m.vtotal)
        return static_cast<int>(static_cast<uint64_t>(m.clock) * 1000000ull / (static_cast<uint64_t>(m.htotal) * m.vtotal));
    return static_cast<int>(m.vrefresh) * 1000;
}

// Closest refresh at the current size; ties keep the earlier (preferred-first) mode.
const drmModeModeInfo& companion::pickMode(int targetMhz) const
{
    const drmModeModeInfo* best = &mode;
    int bestDiff = -1;
    for (const auto& m : sizeModes)
    {
        const int diff = std::abs(modeRefreshMhz(m) - targetMhz);
        if (bestDiff < 0 || diff < bestDiff)
        {
            best = &m;
            bestDiff = diff;
        }
    }
    return *best;
}

// Render thread, no flip pending: match the main output's refresh. The next
// present does the modeset.
void companion::followMainRefresh()
{
    if (refreshPolicy != COMPANION_REFRESH_MAIN || sizeModes.size() < 2)
        return;
    const int target = client->getOutputRefreshMhz();
    if (target <= 0 || target == followedRefreshMhz)
        return;
    followedRefreshMhz = target;
    const drmModeModeInfo next = pickMode(target);
    if (modeRefreshMhz(next) == modeRefreshMhz(mode) && next.clock == mode.clock)
        return;
    uint32_t blob = 0;
    if (drmModeCreatePropertyBlob(leaseFd, &next, sizeof(next), &blob))
    {
        Log(LogLevel::Warn, "companion: can't switch the panel's refresh: %s\n", strerror(errno));
        return;
    }
    if (modeBlobId)
        drmModeDestroyPropertyBlob(leaseFd, modeBlobId);
    modeBlobId = blob;
    mode = next;
    modeSet = false;
    Log(LogLevel::Info, "companion: panel refresh now %.3f Hz to follow the main screen\n", modeRefreshMhz(mode) / 1000.0);
}

// fbId 0 turns the output off.
bool companion::commit(uint32_t fbId, bool modeset, int inFence)
{
    drmModeAtomicReq* req = drmModeAtomicAlloc();
    if (!req)
        return false;
    const bool on = fbId != 0;
    if (modeset)
    {
        drmModeAtomicAddProperty(req, connectorId, connectorCrtcIdProp, on ? crtcId : 0);
        drmModeAtomicAddProperty(req, crtcId, crtcModeIdProp, on ? modeBlobId : 0);
        drmModeAtomicAddProperty(req, crtcId, crtcActiveProp, on ? 1 : 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.crtcId, on ? crtcId : 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.srcX, 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.srcY, 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.srcW, on ? (uint64_t)mode.hdisplay << 16 : 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.srcH, on ? (uint64_t)mode.vdisplay << 16 : 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.crtcX, 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.crtcY, 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.crtcW, on ? mode.hdisplay : 0);
        drmModeAtomicAddProperty(req, planeId, planeProps.crtcH, on ? mode.vdisplay : 0);
    }
    drmModeAtomicAddProperty(req, planeId, planeProps.fbId, fbId);
    // KMS takes its own reference to the fence; the caller closes the fd.
    if (inFence >= 0)
        drmModeAtomicAddProperty(req, planeId, planeProps.inFenceFd, inFence);

    // The lease fd's event queue can hold flips from an earlier holder, so
    // flips are tagged with a process-unique sequence rather than a pointer.
    static std::atomic<uintptr_t> nextCookie{static_cast<uintptr_t>(std::random_device{}())};
    flipCookie = ++nextCookie;
    const uint32_t flags = modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET
                                   : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
    const int ret = drmModeAtomicCommit(leaseFd, req, flags, reinterpret_cast<void*>(flipCookie));
    drmModeAtomicFree(req);
    if (ret)
    {
        Log(LogLevel::Error, "companion: atomic %s failed: %s\n", modeset ? "modeset" : "flip", strerror(-ret));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Rendering (render thread only)

bool companion::initGL()
{
    gbm = gbm_create_device(leaseFd);
    if (!gbm)
    {
        Log(LogLevel::Error, "companion: gbm_create_device failed on the lease fd\n");
        return false;
    }
    display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr))
    {
        Log(LogLevel::Error, "companion: no EGL display for the leased GPU (0x%x)\n", eglGetError());
        return false;
    }
    const char* ext = eglQueryString(display, EGL_EXTENSIONS);
    if (!ext || !strstr(ext, "EGL_EXT_image_dma_buf_import") || !strstr(ext, "EGL_KHR_surfaceless_context"))
    {
        Log(LogLevel::Error, "companion: EGL lacks dma-buf import or surfaceless contexts\n");
        return false;
    }
    modifierImport = strstr(ext, "EGL_EXT_image_dma_buf_import_modifiers") != nullptr;

    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctxAttribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    EGLConfig config = nullptr;
    if (!strstr(ext, "EGL_KHR_no_config_context"))
    {
        const EGLint cfgAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
        EGLint n = 0;
        if (!eglChooseConfig(display, cfgAttribs, &config, 1, &n) || n < 1)
            return false;
    }
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttribs);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
    {
        Log(LogLevel::Error, "companion: failed to create a GLES 3 context (0x%x)\n", eglGetError());
        return false;
    }

    imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!imageTargetTexture)
        return false;

    const char* fenceEnv = getenv("COMPANION_FENCE");
    if (planeProps.inFenceFd && strstr(ext, "EGL_ANDROID_native_fence_sync") &&
        !(fenceEnv && strcmp(fenceEnv, "0") == 0))
    {
        createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
        dupFenceFd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        useFence = createSync && destroySync && dupFenceFd;
    }

    for (auto& buf : buffers)
        if (!createBuffer(buf, modifierImport))
            return false;

    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vs || !fs)
        return false;
    program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "aPos");
    glBindAttribLocation(program, 1, "aTex");
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked)
    {
        Log(LogLevel::Error, "companion: shader link failed\n");
        return false;
    }
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "uTex"), 0);
    swizzleLoc = glGetUniformLocation(program, "uSwizzle");

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, 16 * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(2 * sizeof(float)));

    glGenTextures(1, &contentTex);
    glBindTexture(GL_TEXTURE_2D, contentTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return true;
}

bool companion::createBuffer(Buffer& buf, bool modifierImport)
{
    buf.bo = gbm_bo_create(gbm, mode.hdisplay, mode.vdisplay, GBM_FORMAT_XRGB8888,
                           GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    if (!buf.bo)
    {
        Log(LogLevel::Error, "companion: gbm_bo_create failed: %s\n", strerror(errno));
        return false;
    }
    const uint32_t handles[4] = {gbm_bo_get_handle(buf.bo).u32};
    const uint32_t strides[4] = {gbm_bo_get_stride(buf.bo)};
    const uint32_t offsets[4] = {0};
    const uint64_t modifier = gbm_bo_get_modifier(buf.bo);
    int ret;
    if (modifier != DRM_FORMAT_MOD_INVALID)
    {
        const uint64_t modifiers[4] = {modifier};
        ret = drmModeAddFB2WithModifiers(leaseFd, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888,
                                         handles, strides, offsets, modifiers, &buf.fbId, DRM_MODE_FB_MODIFIERS);
    }
    else
    {
        ret = drmModeAddFB2(leaseFd, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888,
                            handles, strides, offsets, &buf.fbId, 0);
    }
    if (ret)
    {
        Log(LogLevel::Error, "companion: drmModeAddFB2 failed: %s\n", strerror(-ret));
        return false;
    }

    if (modifier != DRM_FORMAT_MOD_INVALID && modifier != DRM_FORMAT_MOD_LINEAR && !modifierImport)
    {
        Log(LogLevel::Error, "companion: buffer has a modifier but EGL cannot import modifiers\n");
        return false;
    }
    const int dmabuf = gbm_bo_get_fd(buf.bo);
    if (dmabuf < 0)
        return false;
    EGLAttrib attribs[32];
    int n = 0;
    attribs[n++] = EGL_WIDTH;                     attribs[n++] = mode.hdisplay;
    attribs[n++] = EGL_HEIGHT;                    attribs[n++] = mode.vdisplay;
    attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;      attribs[n++] = DRM_FORMAT_XRGB8888;
    attribs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;     attribs[n++] = dmabuf;
    attribs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attribs[n++] = 0;
    attribs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attribs[n++] = strides[0];
    if (modifier != DRM_FORMAT_MOD_INVALID && modifierImport)
    {
        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attribs[n++] = static_cast<EGLAttrib>(modifier & 0xFFFFFFFFu);
        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attribs[n++] = static_cast<EGLAttrib>(modifier >> 32);
    }
    attribs[n++] = EGL_NONE;
    buf.image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
    close(dmabuf);
    if (buf.image == EGL_NO_IMAGE)
    {
        Log(LogLevel::Error, "companion: eglCreateImage failed: 0x%x\n", eglGetError());
        return false;
    }

    glGenTextures(1, &buf.texture);
    glBindTexture(GL_TEXTURE_2D, buf.texture);
    imageTargetTexture(GL_TEXTURE_2D, buf.image);
    glGenFramebuffers(1, &buf.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, buf.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buf.texture, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        Log(LogLevel::Error, "companion: scanout framebuffer incomplete: 0x%x\n", status);
        return false;
    }
    return true;
}

void companion::destroyBuffer(Buffer& buf)
{
    if (buf.fbo)
        glDeleteFramebuffers(1, &buf.fbo);
    if (buf.texture)
        glDeleteTextures(1, &buf.texture);
    if (buf.image != EGL_NO_IMAGE)
        eglDestroyImage(display, buf.image);
    if (buf.fbId)
        drmModeRmFB(leaseFd, buf.fbId);
    if (buf.bo)
        gbm_bo_destroy(buf.bo);
    buf = {};
}

void companion::deinitGL()
{
    if (context != EGL_NO_CONTEXT)
    {
        for (auto& [id, imp] : imports)
            destroyImport(imp);
        imports.clear();
        // The plane is off by now (renderLoop's final commit).
        for (auto& [id, s] : scanouts)
            destroyScanout(s);
        scanouts.clear();
        for (auto& buf : buffers)
            destroyBuffer(buf);
        if (contentTex) glDeleteTextures(1, &contentTex);
        if (vbo) glDeleteBuffers(1, &vbo);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (program) glDeleteProgram(program);
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display, context);
        context = EGL_NO_CONTEXT;
    }
    if (display != EGL_NO_DISPLAY)
    {
        eglTerminate(display);
        display = EGL_NO_DISPLAY;
    }
    if (gbm)
    {
        gbm_device_destroy(gbm);
        gbm = nullptr;
    }
}

namespace
{
thread_local uintptr_t completedCookie = 0;
void pageFlipHandler(int, unsigned, unsigned, unsigned, void* data)
{
    completedCookie = reinterpret_cast<uintptr_t>(data);
}
}

void companion::handleDrmEvents()
{
    drmEventContext ctx{};
    ctx.version = 2;
    ctx.page_flip_handler = pageFlipHandler;
    for (;;)
    {
        pollfd pfd{leaseFd, POLLIN, 0};
        if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN))
            return;
        completedCookie = 0;
        if (drmHandleEvent(leaseFd, &ctx) < 0)
        {
            dead = true;
            return;
        }
        if (flipPending && completedCookie == flipCookie)
        {
            flipPending = false;
            // A drawn dma-buf: the flip waited for the draw, so the GPU is done
            // reading it. A scanned-out one stays in use until replaced.
            if (haveFlipDmabuf && !flipIsDirect)
                releaseDmabuf(flipDmabufId);
            flipCompleted(haveFlipDmabuf && flipIsDirect, flipDmabufId);
            haveFlipDmabuf = false;
            flipIsDirect = false;
            if (stats)
            {
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - flipSince).count();
                statFlipMsSum += ms;
                statFlipMsMax = std::max(statFlipMsMax, ms);
            }
        }
    }
}

int companion::createFence()
{
    const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    EGLSyncKHR sync = createSync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
    if (sync == EGL_NO_SYNC_KHR)
        return -1;
    // The fence gets an fd only once its commands are submitted.
    glFlush();
    const int fd = dupFenceFd(display, sync);
    destroySync(display, sync);
    return fd >= 0 ? fd : -1;
}

void companion::toPhysical(float u, float v, float& px, float& py) const
{
    switch (rotation)
    {
    default: px = u;        py = v;        break;
    case 1:  px = 1.0f - v; py = u;        break;
    case 2:  px = 1.0f - u; py = 1.0f - v; break;
    case 3:  px = v;        py = 1.0f - u; break;
    }
}

void companion::toLogical(float px, float py, float& u, float& v) const
{
    switch (rotation)
    {
    default: u = px;        v = py;        break;
    case 1:  u = py;        v = 1.0f - px; break;
    case 2:  u = 1.0f - px; v = 1.0f - py; break;
    case 3:  u = 1.0f - py; v = px;        break;
    }
}

// Draws frame (or black when null) into the next buffer and flips to it.
void companion::logStats()
{
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - statSince).count();
    if (secs < 2.0)
        return;
    const unsigned submits = statSubmits.exchange(0);
    char line[256];
    snprintf(line, sizeof(line), "companion stats: %.1f submitted/s, %.1f shown/s, %u replaced; "
             "flip wait avg %.1f ms max %.1f ms; draw avg %.2f ms\n",
             submits / secs, statPresents / secs, statDropped.exchange(0),
             statPresents ? statFlipMsSum / statPresents : 0.0, statFlipMsMax,
             statPresents ? statDrawMsSum / statPresents : 0.0);
    // COMPANION_STATS=/some/file appends there; any other value goes to the log.
    const char* target = getenv("COMPANION_STATS");
    if (target && target[0] == '/')
    {
        if (FILE* f = fopen(target, "a"))
        {
            fputs(line, f);
            fclose(f);
        }
    }
    else
    {
        Log(LogLevel::Info, "%s", line);
    }
    statPresents = 0;
    statFlipMsSum = statFlipMsMax = statDrawMsSum = 0;
    statSince = now;
}

bool companion::present(const companion_frame* frame, const std::vector<uint32_t>* pixels, GLuint texture)
{
    const auto drawStart = std::chrono::steady_clock::now();
    Buffer& buf = buffers[nextBuffer];
    glBindFramebuffer(GL_FRAMEBUFFER, buf.fbo);
    glViewport(0, 0, mode.hdisplay, mode.vdisplay);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    Rect rect;
    if (frame && (pixels || texture))
    {
        if (texture)
        {
            glBindTexture(GL_TEXTURE_2D, texture);
        }
        else
        {
        glBindTexture(GL_TEXTURE_2D, contentTex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (frame->width != contentTexW || frame->height != contentTexH)
        {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, frame->width, frame->height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, pixels->data());
            contentTexW = frame->width;
            contentTexH = frame->height;
        }
        else
        {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame->width, frame->height,
                            GL_RGBA, GL_UNSIGNED_BYTE, pixels->data());
        }
        }
        const GLint filt = frame->filter == COMPANION_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);

        // Lay out in logical (rotated) panel pixels.
        const float aspect = frame->aspect > 0 ? frame->aspect : float(frame->width) / float(frame->height);
        const float pw = float(logicalW), ph = float(logicalH);
        if (frame->fit == COMPANION_FIT_STRETCH)
        {
            rect = {0, 0, pw, ph};
        }
        else
        {
            float w, h;
            if (pw / ph > aspect) { h = ph; w = ph * aspect; }
            else                  { w = pw; h = pw / aspect; }
            if (frame->fit == COMPANION_FIT_INTEGER)
            {
                const float unitH = float(frame->height);
                const float unitW = unitH * aspect;
                const float s = std::floor(std::min(pw / unitW, ph / unitH));
                if (s >= 1.0f) { w = unitW * s; h = unitH * s; }
            }
            rect = {std::floor((pw - w) * 0.5f), std::floor((ph - h) * 0.5f), w, h};
        }

        // Corners: top-left, bottom-left, top-right, bottom-right (strip order).
        const float corners[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
        float verts[16];
        for (int i = 0; i < 4; i++)
        {
            const float u = (rect.x + corners[i][0] * rect.w) / pw;
            const float v = (rect.y + corners[i][1] * rect.h) / ph;
            float px, py;
            toPhysical(u, v, px, py);
            // Scanout row 0 is the top line, which is NDC y = -1 here.
            verts[i * 4 + 0] = px * 2.0f - 1.0f;
            verts[i * 4 + 1] = py * 2.0f - 1.0f;
            verts[i * 4 + 2] = corners[i][0];
            verts[i * 4 + 3] = corners[i][1];
        }
        glUseProgram(program);
        // Imported dma-bufs sample in their real channel order.
        glUniform1i(swizzleLoc, (texture || frame->format == COMPANION_FORMAT_RGBA8888) ? 0 : 1);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
        glActiveTexture(GL_TEXTURE0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    int fence = (useFence && modeSet) ? createFence() : -1;
    if (fence < 0)
        glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    bool ok = commit(buf.fbId, !modeSet, fence);
    if (fence >= 0)
        close(fence);
    if (!ok && fence >= 0)
    {
        Log(LogLevel::Warn, "companion: flip with IN_FENCE_FD rejected, using glFinish\n");
        useFence = false;
        glFinish();
        ok = commit(buf.fbId, false, -1);
    }
    if (!ok)
        return false;

    if (modeSet)
    {
        flipPending = true;
        flipSince = std::chrono::steady_clock::now();
        if (stats)
        {
            statPresents++;
            statDrawMsSum += std::chrono::duration<double, std::milli>(flipSince - drawStart).count();
        }
    }
    modeSet = true;
    nextBuffer ^= 1;

    std::lock_guard lock(touchMutex);
    shownRect = rect;
    return true;
}

void companion::releaseDmabuf(uint64_t id)
{
    std::lock_guard lock(frameMutex);
    auto it = dmabufBusy.find(id);
    if (it != dmabufBusy.end() && --it->second <= 0)
        dmabufBusy.erase(it);
}

uint32_t companion::scanoutFb(const companion_dmabuf& buf, int fd)
{
    if (scanoutDisabled || rotation != 0 || buf.width != mode.hdisplay || buf.height != mode.vdisplay)
        return 0;
    // Scanout ignores alpha; KMS planes want the X variants.
    uint32_t fourcc = buf.fourcc;
    if (fourcc == DRM_FORMAT_ABGR8888) fourcc = DRM_FORMAT_XBGR8888;
    else if (fourcc == DRM_FORMAT_ARGB8888) fourcc = DRM_FORMAT_XRGB8888;
    else if (fourcc != DRM_FORMAT_XBGR8888 && fourcc != DRM_FORMAT_XRGB8888) return 0;

    auto it = scanouts.find(buf.id);
    if (it != scanouts.end())
    {
        Scanout& s = it->second;
        if (s.width == buf.width && s.height == buf.height && s.fourcc == fourcc &&
            s.offset == buf.offset && s.stride == buf.stride && s.modifier == buf.modifier)
            return s.fbId;
        if (displayedDirect && displayedDirectId == buf.id)
            return 0; // changed while on screen; draw this one instead
        destroyScanout(s);
        scanouts.erase(it);
    }

    Scanout s;
    s.width = buf.width; s.height = buf.height; s.fourcc = fourcc;
    s.offset = buf.offset; s.stride = buf.stride; s.modifier = buf.modifier;
    if (drmPrimeFDToHandle(leaseFd, fd, &s.gem))
    {
        Log(LogLevel::Warn, "companion: can't scan out dma-bufs (%s); drawing them instead\n", strerror(errno));
        scanoutDisabled = true;
        return 0;
    }
    uint32_t handles[4] = {s.gem}, pitches[4] = {s.stride}, offsets[4] = {s.offset};
    uint64_t modifiers[4] = {s.modifier};
    const bool withModifier = s.modifier != DRM_FORMAT_MOD_INVALID;
    if (drmModeAddFB2WithModifiers(leaseFd, s.width, s.height, fourcc, handles, pitches, offsets,
                                   withModifier ? modifiers : nullptr, &s.fbId,
                                   withModifier ? DRM_MODE_FB_MODIFIERS : 0))
    {
        Log(LogLevel::Warn, "companion: the panel can't scan out this dma-buf (%s); drawing instead\n", strerror(errno));
        drm_gem_close gc{};
        gc.handle = s.gem;
        drmIoctl(leaseFd, DRM_IOCTL_GEM_CLOSE, &gc);
        scanoutDisabled = true;
        return 0;
    }
    scanouts[buf.id] = s;
    return s.fbId;
}

void companion::destroyScanout(Scanout& s)
{
    if (s.fbId)
    {
        // CLOSEFB leaves the plane alone if the buffer is still shown; RMFB
        // would switch it off.
        drm_mode_closefb cf{};
        cf.fb_id = s.fbId;
        if (drmIoctl(leaseFd, DRM_IOCTL_MODE_CLOSEFB, &cf))
            drmModeRmFB(leaseFd, s.fbId);
    }
    if (s.gem)
    {
        drm_gem_close gc{};
        gc.handle = s.gem;
        drmIoctl(leaseFd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
    s = {};
}

// A flip (or blocking modeset) is now on screen: the direct-scanout buffer it
// replaced is free, and forgotten buffers that were waiting on that go.
void companion::flipCompleted(bool direct, uint64_t id)
{
    if (displayedDirect && !(direct && displayedDirectId == id))
        releaseDmabuf(displayedDirectId);
    displayedDirect = direct;
    displayedDirectId = direct ? id : 0;
    for (auto it = scanoutRemovals.begin(); it != scanoutRemovals.end();)
    {
        if (displayedDirect && *it == displayedDirectId) { ++it; continue; }
        auto s = scanouts.find(*it);
        if (s != scanouts.end())
        {
            destroyScanout(s->second);
            scanouts.erase(s);
        }
        it = scanoutRemovals.erase(it);
    }
}

void companion::destroyImport(Import& imp)
{
    if (imp.texture)
        glDeleteTextures(1, &imp.texture);
    if (imp.image != EGL_NO_IMAGE)
        eglDestroyImage(display, imp.image);
    imp = {};
}

// Texture for the buffer, importing it on first use (or when its layout changed).
GLuint companion::importDmabuf(const companion_dmabuf& buf, int fd)
{
    auto it = imports.find(buf.id);
    if (it != imports.end())
    {
        Import& imp = it->second;
        if (imp.width == buf.width && imp.height == buf.height && imp.fourcc == buf.fourcc &&
            imp.offset == buf.offset && imp.stride == buf.stride && imp.modifier == buf.modifier)
            return imp.texture;
        destroyImport(imp);
        imports.erase(it);
    }
    if (fd < 0)
        return 0;

    EGLAttrib attribs[32];
    int n = 0;
    attribs[n++] = EGL_WIDTH;                     attribs[n++] = buf.width;
    attribs[n++] = EGL_HEIGHT;                    attribs[n++] = buf.height;
    attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;      attribs[n++] = buf.fourcc;
    attribs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;     attribs[n++] = fd;
    attribs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attribs[n++] = buf.offset;
    attribs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attribs[n++] = buf.stride;
    if (buf.modifier != DRM_FORMAT_MOD_INVALID && modifierImport)
    {
        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attribs[n++] = static_cast<EGLAttrib>(buf.modifier & 0xFFFFFFFFu);
        attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attribs[n++] = static_cast<EGLAttrib>(buf.modifier >> 32);
    }
    attribs[n++] = EGL_NONE;

    Import imp;
    imp.image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
    if (imp.image == EGL_NO_IMAGE)
    {
        Log(LogLevel::Error, "companion: dma-buf import failed (0x%x), %dx%d fourcc 0x%08x stride %u\n",
            eglGetError(), buf.width, buf.height, buf.fourcc, buf.stride);
        return 0;
    }
    glGenTextures(1, &imp.texture);
    glBindTexture(GL_TEXTURE_2D, imp.texture);
    imageTargetTexture(GL_TEXTURE_2D, imp.image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    imp.width = buf.width;
    imp.height = buf.height;
    imp.fourcc = buf.fourcc;
    imp.offset = buf.offset;
    imp.stride = buf.stride;
    imp.modifier = buf.modifier;
    const GLuint texture = imp.texture;
    imports.emplace(buf.id, imp);
    Log(LogLevel::Info, "companion: imported dma-buf %llu (%dx%d)\n",
        static_cast<unsigned long long>(buf.id), buf.width, buf.height);
    return texture;
}

void companion::renderLoop(std::promise<bool>& ready)
{
    if (!initGL() || !present(nullptr, nullptr))
    {
        deinitGL();
        ready.set_value(false);
        return;
    }
    ready.set_value(true);
    const char* statsEnv = getenv("COMPANION_STATS");
    stats = statsEnv && statsEnv[0] && strcmp(statsEnv, "0") != 0;
    statSince = std::chrono::steady_clock::now();

    std::vector<uint32_t> pixels;
    companion_frame frame{};
    while (!stopRequested && !dead)
    {
        pollfd fds[2] = {{leaseFd, POLLIN, 0}, {wakeFd, POLLIN, 0}};
        poll(fds, 2, 100);
        if (fds[1].revents & POLLIN)
        {
            uint64_t v;
            (void)!read(wakeFd, &v, sizeof(v));
        }
        handleDrmEvents();
        if (stats)
            logStats();
        client->pumpEvents();
        if (client->isFinished())
        {
            Log(LogLevel::Warn, "companion: the compositor ended the lease\n");
            dead = true;
            break;
        }
        if (flipPending)
        {
            if (std::chrono::steady_clock::now() - flipSince > std::chrono::seconds(2))
            {
                Log(LogLevel::Error, "companion: the panel stopped completing flips\n");
                dead = true;
            }
            continue;
        }
        followMainRefresh();

        bool haveFrame = false, clear = false, haveDmabuf = false;
        companion_dmabuf dmabuf{};
        int dmabufFd = -1;
        std::vector<uint64_t> forget;
        {
            std::lock_guard lock(frameMutex);
            if (hasPending)
            {
                if (pendingIsDmabuf)
                {
                    dmabuf = pendingDmabuf;
                    dmabufFd = pendingFd;
                    pendingFd = -1;
                    haveDmabuf = true;
                }
                else
                {
                    pixels.swap(pendingPixels);
                    frame = pendingFrame;
                    haveFrame = true;
                }
                hasPending = false;
                pendingIsDmabuf = false;
            }
            else if (clearPending)
            {
                clear = true;
            }
            clearPending = false;
            forget.swap(forgetQueue);
        }
        for (uint64_t id : forget)
        {
            auto it = imports.find(id);
            if (it != imports.end())
            {
                destroyImport(it->second);
                imports.erase(it);
            }
            auto s = scanouts.find(id);
            if (s != scanouts.end())
            {
                if (displayedDirect && displayedDirectId == id)
                    scanoutRemovals.push_back(id);
                else
                {
                    destroyScanout(s->second);
                    scanouts.erase(s);
                }
            }
        }
        if (haveDmabuf)
        {
            if (const uint32_t fb = scanoutFb(dmabuf, dmabufFd))
            {
                close(dmabufFd);
                const bool modeset = !modeSet;
                const auto start = std::chrono::steady_clock::now();
                if (commit(fb, modeset, -1))
                {
                    modeSet = true;
                    {
                        std::lock_guard lock(touchMutex);
                        shownRect = {0, 0, float(logicalW), float(logicalH)};
                    }
                    if (modeset)
                    {
                        flipCompleted(true, dmabuf.id);
                    }
                    else
                    {
                        flipPending = true;
                        flipSince = start;
                        haveFlipDmabuf = true;
                        flipIsDirect = true;
                        flipDmabufId = dmabuf.id;
                    }
                    if (stats)
                        statPresents++;
                    continue;
                }
                Log(LogLevel::Warn, "companion: direct scanout flip failed; drawing dma-bufs instead\n");
                scanoutDisabled = true;
                dmabufFd = -1;
                // The fd is gone; drop this frame and draw the next one.
                releaseDmabuf(dmabuf.id);
                continue;
            }
            const GLuint texture = importDmabuf(dmabuf, dmabufFd);
            if (dmabufFd >= 0)
                close(dmabufFd);
            bool ok = false;
            if (texture)
            {
                companion_frame f{};
                f.width = dmabuf.width;
                f.height = dmabuf.height;
                f.aspect = dmabuf.aspect;
                f.filter = dmabuf.filter;
                f.fit = dmabuf.fit;
                ok = present(&f, nullptr, texture);
            }
            if (ok && flipPending)
            {
                // Released when this flip completes (handleDrmEvents).
                haveFlipDmabuf = true;
                flipIsDirect = false;
                flipDmabufId = dmabuf.id;
            }
            else
            {
                if (ok)
                    flipCompleted(false, 0); // shown by a blocking modeset
                // Not drawn, or drawn by a blocking modeset: nothing reads it any more.
                releaseDmabuf(dmabuf.id);
                if (!ok && !texture)
                    Log(LogLevel::Warn, "companion: dropped a dma-buf frame that couldn't be imported\n");
                else if (!ok)
                    dead = true;
            }
        }
        else if (haveFrame || clear)
        {
            if (!present(haveFrame ? &frame : nullptr, haveFrame ? &pixels : nullptr))
                dead = true;
            else if (!flipPending)
                flipCompleted(false, 0); // shown by a blocking modeset
        }
    }

    // Leave the panel blank rather than frozen on the last frame.
    if (!dead && modeSet)
    {
        for (int i = 0; i < 20 && flipPending; i++)
        {
            pollfd pfd{leaseFd, POLLIN, 0};
            poll(&pfd, 1, 10);
            handleDrmEvents();
        }
        commit(0, true, -1);
    }
    deinitGL();
}

void companion::wake()
{
    const uint64_t one = 1;
    (void)!write(wakeFd, &one, sizeof(one));
}

companion::~companion()
{
    touch.reset();
    if (renderThread.joinable())
    {
        stopRequested = true;
        wake();
        renderThread.join();
    }
    if (modeBlobId)
        drmModeDestroyPropertyBlob(leaseFd, modeBlobId);
    if (wakeFd >= 0)
        close(wakeFd);
    if (pendingFd >= 0)
        close(pendingFd);
    // Destroying the client releases the lease; the compositor takes the panel back.
    client.reset();
}

// ---------------------------------------------------------------------------
// Touch (touch thread)

bool companion::touchPressed(float nx, float ny)
{
    float u, v;
    toLogical(nx, ny, u, v);
    std::lock_guard lock(touchMutex);
    if (shownRect.w <= 0)
        return false;
    const float x = (u * logicalW - shownRect.x) / shownRect.w;
    const float y = (v * logicalH - shownRect.y) / shownRect.h;
    if (x < 0 || x > 1 || y < 0 || y > 1)
        return false;
    touchDown = true;
    tapLatch = true;
    touchX = x;
    touchY = y;
    return true;
}

void companion::touchMoved(float nx, float ny)
{
    float u, v;
    toLogical(nx, ny, u, v);
    std::lock_guard lock(touchMutex);
    if (!touchDown || shownRect.w <= 0)
        return;
    touchX = std::clamp((u * logicalW - shownRect.x) / shownRect.w, 0.0f, 1.0f);
    touchY = std::clamp((v * logicalH - shownRect.y) / shownRect.h, 0.0f, 1.0f);
}

void companion::touchReleased()
{
    std::lock_guard lock(touchMutex);
    touchDown = false;
}

// ---------------------------------------------------------------------------
// C API

extern "C" {

void companion_config_init(companion_config* config)
{
    config->connector = nullptr;
    config->rotation = -1;
    config->touch_device = nullptr;
    config->refresh = COMPANION_REFRESH_MAIN;
}

int companion_available(void)
{
    return DrmLeaseClient::compositorOffersLease() ? 1 : 0;
}

companion* companion_open(const companion_config* config)
{
    companion_config defaults;
    companion_config_init(&defaults);
    auto c = std::make_unique<companion>();
    if (!c->open(config ? *config : defaults))
        return nullptr;
    return c.release();
}

void companion_close(companion* c)
{
    delete c;
}

int companion_alive(const companion* c)
{
    return c && !c->dead ? 1 : 0;
}

void companion_panel_size(const companion* c, int* width, int* height)
{
    if (width) *width = c ? c->logicalW : 0;
    if (height) *height = c ? c->logicalH : 0;
}

void companion_submit(companion* c, const companion_frame* frame)
{
    if (!c || c->dead || !frame || !frame->pixels || frame->width <= 0 || frame->height <= 0)
        return;
    {
        std::lock_guard lock(c->frameMutex);
        c->pendingPixels.resize(size_t(frame->width) * frame->height);
        const auto* src = static_cast<const uint8_t*>(frame->pixels);
        const size_t rowBytes = size_t(frame->width) * 4;
        for (int y = 0; y < frame->height; y++)
            memcpy(c->pendingPixels.data() + size_t(y) * frame->width, src + size_t(y) * frame->stride, rowBytes);
        c->pendingFrame = *frame;
        c->pendingFrame.pixels = nullptr;
        if (c->stats && c->hasPending)
            c->statDropped++;
        if (c->hasPending && c->pendingIsDmabuf)
        {
            auto it = c->dmabufBusy.find(c->pendingDmabuf.id);
            if (it != c->dmabufBusy.end() && --it->second <= 0)
                c->dmabufBusy.erase(it);
            if (c->pendingFd >= 0)
                close(c->pendingFd);
            c->pendingFd = -1;
            c->pendingIsDmabuf = false;
        }
        c->hasPending = true;
        c->clearPending = false;
    }
    if (c->stats)
        c->statSubmits++;
    c->wake();
}

int companion_submit_dmabuf(companion* c, const companion_dmabuf* buffer)
{
    if (!c || c->dead || !buffer || buffer->fd < 0 || buffer->width <= 0 || buffer->height <= 0)
        return -1;
    const int fd = fcntl(buffer->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    {
        std::lock_guard lock(c->frameMutex);
        if (c->hasPending)
        {
            if (c->stats)
                c->statDropped++;
            if (c->pendingIsDmabuf)
            {
                auto it = c->dmabufBusy.find(c->pendingDmabuf.id);
                if (it != c->dmabufBusy.end() && --it->second <= 0)
                    c->dmabufBusy.erase(it);
                if (c->pendingFd >= 0)
                    close(c->pendingFd);
            }
        }
        c->pendingDmabuf = *buffer;
        c->pendingDmabuf.fd = -1;
        c->pendingFd = fd;
        c->pendingIsDmabuf = true;
        c->hasPending = true;
        c->clearPending = false;
        c->dmabufBusy[buffer->id]++;
    }
    if (c->stats)
        c->statSubmits++;
    c->wake();
    return 0;
}

int companion_alloc_dmabuf(companion* c, int width, int height, companion_dmabuf* out, uint64_t* size)
{
    if (!c || c->dead || !out || width <= 0 || height <= 0 || c->leaseFd < 0)
        return -1;
    drm_mode_create_dumb create{};
    create.width = uint32_t(width);
    create.height = uint32_t(height);
    create.bpp = 32;
    if (drmIoctl(c->leaseFd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
    {
        Log(LogLevel::Warn, "companion: can't allocate a %dx%d panel buffer (%s)\n", width, height, strerror(errno));
        return -1;
    }
    int fd = -1;
    const int err = drmPrimeHandleToFD(c->leaseFd, create.handle, DRM_CLOEXEC | DRM_RDWR, &fd);
    // The dma-buf keeps the buffer alive; scanout imports it again by fd.
    drm_mode_destroy_dumb destroy{};
    destroy.handle = create.handle;
    drmIoctl(c->leaseFd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    if (err || fd < 0)
    {
        Log(LogLevel::Warn, "companion: can't share a panel buffer (%s)\n", strerror(errno));
        return -1;
    }
    out->fd = fd;
    out->width = width;
    out->height = height;
    out->fourcc = DRM_FORMAT_ABGR8888;
    out->offset = 0;
    out->stride = create.pitch;
    out->modifier = DRM_FORMAT_MOD_LINEAR;
    if (size)
        *size = create.size;
    return 0;
}

int companion_dmabuf_busy(companion* c, uint64_t id)
{
    if (!c)
        return 0;
    std::lock_guard lock(c->frameMutex);
    return c->dmabufBusy.count(id) ? 1 : 0;
}

void companion_forget_dmabuf(companion* c, uint64_t id)
{
    if (!c)
        return;
    {
        std::lock_guard lock(c->frameMutex);
        c->forgetQueue.push_back(id);
    }
    c->wake();
}

void companion_clear(companion* c)
{
    if (!c || c->dead)
        return;
    {
        std::lock_guard lock(c->frameMutex);
        if (c->hasPending && c->pendingIsDmabuf)
        {
            auto it = c->dmabufBusy.find(c->pendingDmabuf.id);
            if (it != c->dmabufBusy.end() && --it->second <= 0)
                c->dmabufBusy.erase(it);
            if (c->pendingFd >= 0)
                close(c->pendingFd);
            c->pendingFd = -1;
            c->pendingIsDmabuf = false;
        }
        c->hasPending = false;
        c->clearPending = true;
    }
    c->wake();
}

void companion_get_touch(companion* c, companion_touch* touch)
{
    if (!touch)
        return;
    *touch = {};
    if (!c)
        return;
    std::lock_guard lock(c->touchMutex);
    touch->down = (c->touchDown || c->tapLatch) ? 1 : 0;
    touch->x = c->touchX;
    touch->y = c->touchY;
    c->tapLatch = false;
}

} // extern "C"
