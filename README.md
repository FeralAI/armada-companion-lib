# companion

Drives a second panel (for example the Retroid Pocket Duo's bottom screen) through a DRM lease from gamescope. Any program can use it: a libretro core, a frontend, or a standalone tool. It doesn't depend on the caller's graphics API (Vulkan, GL or software).

## What it does

- **Lease.** Asks gamescope (`wp_drm_lease_device_v1` on `GAMESCOPE_WAYLAND_DISPLAY`) for an internal panel (DSI/eDP/LVDS/DPI) or a named connector. Nothing else draws there while the lease is held. Closing returns the panel.
- **Render.** Runs its own thread with a private GLES 3 context on a GBM device made from the lease fd. It double-buffers scanout buffers and flips with atomic KMS. It hands GPU completion to KMS as `IN_FENCE_FD` instead of `glFinish`, so neither the caller nor the render thread blocks. If the fence isn't supported, it falls back to `glFinish`.
- **Frames.** The caller submits XRGB8888 frames from the CPU. The newest one is shown at the next refresh after the GPU draws it. Frames are scaled to contain, integer or stretch, with nearest or linear filtering. Panel rotation comes from the connector's `panel orientation` property.
- **Touch.** Grabs the panel's touchscreen (evdev, exclusive) and reports touches in content coordinates, with black bars excluded. A tap that happens between two polls is still reported once.

## API

See `include/companion.h`. In short:

```c
companion* c = companion_open(NULL);          // NULL: no compositor lease or no free panel
companion_frame f = {pixels, 256, 192, 1024, 4.0f / 3.0f, COMPANION_FILTER_NEAREST, COMPANION_FIT_CONTAIN};
companion_submit(c, &f);                       // copies, returns at once
companion_touch t; companion_get_touch(c, &t); // t.down, t.x, t.y in 0..1
if (!companion_alive(c)) { companion_close(c); }
companion_close(c);
```

GPU renderers can skip the copy and hand over a dma-buf instead. The library imports it into its own context and keeps it until a newer frame replaces it on screen; reuse a buffer only once `companion_dmabuf_busy` returns 0:

```c
companion_dmabuf b = {id, fd, w, h, fourcc, offset, stride, modifier, 0.0f, COMPANION_FILTER_LINEAR, COMPANION_FIT_CONTAIN};
companion_submit_dmabuf(c, &b);                // dups fd; 0 ok, -1 not importable
if (!companion_dmabuf_busy(c, id)) { /* draw into it again */ }
companion_forget_dmabuf(c, id);                // before freeing the buffer
```

`companion-demo` (built when `COMPANION_BUILD_DEMO=ON`) draws a test pattern that follows touches.

## Environment

- `COMPANION_FENCE=0`: flip with `glFinish` instead of a GPU fence.
- `COMPANION_REFRESH`: `main` (default) matches the panel's refresh to the compositor's main output and follows changes; `preferred` keeps the panel's preferred mode; a number picks the closest rate in Hz.
- `COMPANION_TOUCH_SWAP_XY`, `COMPANION_TOUCH_INVERT_X`, `COMPANION_TOUCH_INVERT_Y`: fix digitizer orientation quirks.

## Dependencies

wayland-client, wayland-scanner (build only), libdrm, gbm, EGL (with `EGL_EXT_image_dma_buf_import` and `EGL_KHR_surfaceless_context`), GLES 3. Linux only. `src/stub.c` is a no-op version for other platforms.

## License

GPL-2.0-or-later. The lease client and touch reader started as the DRM lease frontend in virtudude's melonDS fork and are relicensed here by their author. `protocol/drm-lease-v1.xml` keeps its own license (MIT).
