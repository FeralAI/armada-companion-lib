// SPDX-License-Identifier: GPL-2.0-or-later
//
// companion: drive a second panel through a DRM lease.
//
// The compositor (gamescope) leases the panel's connector to the caller, so
// nothing else draws there. This library owns that lease, renders submitted
// frames onto the panel from its own thread and GPU context, and reads the
// panel's touchscreen. It knows nothing about the caller's graphics API, so a
// libretro core on Vulkan, GL or software rendering can use it the same way,
// and so can a frontend drawing widgets.
//
// Threading: all functions may be called from any one thread at a time
// (usually the caller's main/emulation thread). Rendering and touch reading
// happen on internal threads.

#ifndef COMPANION_H
#define COMPANION_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct companion companion;

enum
{
    COMPANION_LOG_DEBUG = 0,
    COMPANION_LOG_INFO = 1,
    COMPANION_LOG_WARN = 2,
    COMPANION_LOG_ERROR = 3,
};

typedef void (*companion_log_fn)(int level, const char* message, void* user);

// Process-wide log sink; NULL sends messages to stderr.
void companion_set_log(companion_log_fn fn, void* user);

typedef struct companion_config
{
    // Connector name (e.g. "DSI-2"). NULL or "" picks the first internal
    // panel (DSI/eDP/LVDS/DPI) the compositor offers, so it never grabs an
    // external display or headset.
    const char* connector;
    // Content rotation in clockwise degrees (0/90/180/270), or -1 to use the
    // connector's panel orientation property.
    int rotation;
    // Touchscreen: an evdev path, an evdev device name, NULL for automatic
    // detection, or "" for no touch. The device is grabbed exclusively.
    const char* touch_device;
    // Panel refresh rate when it offers several at its resolution:
    // COMPANION_REFRESH_MAIN (0) follows the compositor's main output and
    // switches when that changes, COMPANION_REFRESH_PREFERRED (-1) keeps the
    // panel's preferred mode, and a positive value picks the closest in Hz.
    int refresh;
} companion_config;

#define COMPANION_REFRESH_MAIN 0
#define COMPANION_REFRESH_PREFERRED (-1)

// Fills defaults: automatic connector, rotation and touch.
void companion_config_init(companion_config* config);

// Cheap check (one Wayland roundtrip) whether a compositor offers leases.
int companion_available(void);

// Leases the panel and starts rendering it black. NULL when no compositor
// offers a lease, no matching panel is free, or the panel cannot be driven.
companion* companion_open(const companion_config* config);

// Releases the lease (the compositor gets the panel back) and stops threads.
void companion_close(companion* c);

// 0 once the compositor revoked the lease or the panel stopped presenting.
// A dead companion ignores frames; close it.
int companion_alive(const companion* c);

// Panel size in pixels, after rotation (the size content is laid out in).
void companion_panel_size(const companion* c, int* width, int* height);

enum
{
    COMPANION_FILTER_NEAREST = 0,
    COMPANION_FILTER_LINEAR = 1,
};

enum
{
    COMPANION_FIT_CONTAIN = 0, // scale to fit, keep aspect, black bars
    COMPANION_FIT_INTEGER = 1, // largest whole-number scale that fits
    COMPANION_FIT_STRETCH = 2, // fill the panel
};

enum
{
    COMPANION_FORMAT_XRGB8888 = 0, // little-endian 0xXXRRGGBB words (bytes B,G,R,X)
    COMPANION_FORMAT_RGBA8888 = 1, // bytes R,G,B,A (what glReadPixels(GL_RGBA) gives)
};

typedef struct companion_frame
{
    const void* pixels;  // in `format`, row-major from the top-left
    int width;
    int height;
    int stride;          // bytes per row
    float aspect;        // display aspect ratio (w/h); <= 0 means width/height
    int filter;          // COMPANION_FILTER_*
    int fit;             // COMPANION_FIT_*
    int format;          // COMPANION_FORMAT_*; 0 (XRGB8888) when zero-initialized
} companion_frame;

// Copies the frame and returns at once. The render thread shows the newest
// frame at the panel's next refresh after the GPU finishes drawing it;
// frames submitted faster than the panel refreshes replace each other.
void companion_submit(companion* c, const companion_frame* frame);

// Shows black until the next submit.
void companion_clear(companion* c);

// Zero-copy input: a GPU buffer shared as a dma-buf, drawn without copying
// (for example a Vulkan image exported with VK_EXT_external_memory_dma_buf).
typedef struct companion_dmabuf
{
    uint64_t id;        // caller's stable id for this buffer; its import is cached under it
    int fd;             // dma-buf fd; the library duplicates it, the caller keeps its own
    int width;
    int height;
    uint32_t fourcc;    // DRM fourcc, e.g. DRM_FORMAT_ABGR8888 for VK_FORMAT_R8G8B8A8_UNORM
    uint32_t offset;
    uint32_t stride;    // bytes per row
    uint64_t modifier;  // DRM_FORMAT_MOD_LINEAR, or DRM_FORMAT_MOD_INVALID for implicit
    float aspect;       // as in companion_frame
    int filter;
    int fit;
} companion_dmabuf;

// Shows the buffer. Its contents must be complete (the GPU done writing it)
// when called; the library doesn't wait on the producer. Returns 0 on
// success, -1 when the companion is dead or the arguments are invalid.
int companion_submit_dmabuf(companion* c, const companion_dmabuf* buffer);

// 1 while the library may still read the buffer (waiting to be shown or
// being drawn); write to it again only once this returns 0.
int companion_dmabuf_busy(companion* c, uint64_t id);

// Drops the cached import of a buffer the caller is about to free. Call it
// only once the buffer isn't busy.
void companion_forget_dmabuf(companion* c, uint64_t id);

// Allocates a linear buffer on the panel's device that it can show without
// a copy, for callers whose GPU API can import a dma-buf but not export one
// (an OpenGL context with GL_EXT_memory_object_fd, say). Fills out->fd (the
// caller's to close), width, height, fourcc (DRM_FORMAT_ABGR8888: bytes
// R,G,B,A), offset, stride and modifier (DRM_FORMAT_MOD_LINEAR), and *size,
// the buffer's size in bytes; the caller sets id and the display fields
// before submitting it. Returns 0 on success, -1 otherwise.
int companion_alloc_dmabuf(companion* c, int width, int height, companion_dmabuf* out, uint64_t* size);

typedef struct companion_touch
{
    int down;     // a finger is on the content (or a tap happened since the last call)
    float x, y;   // position in content coordinates, 0..1 from the top-left
} companion_touch;

// Latest touch on the shown content. A tap that starts and ends between two
// calls is still reported once as down. Touches in the black bars are
// clamped to the nearest content edge while a contact that started on the
// content is held, and ignored otherwise.
void companion_get_touch(companion* c, companion_touch* touch);

#ifdef __cplusplus
}
#endif

#endif // COMPANION_H
