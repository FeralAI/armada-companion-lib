// SPDX-License-Identifier: GPL-2.0-or-later
// No-op companion for platforms without DRM leasing.
#include <stddef.h>
#include "companion.h"

void companion_set_log(companion_log_fn fn, void* user) { (void)fn; (void)user; }
void companion_config_init(companion_config* c) { c->connector = NULL; c->rotation = -1; c->touch_device = NULL; }
int companion_available(void) { return 0; }
companion* companion_open(const companion_config* c) { (void)c; return NULL; }
void companion_close(companion* c) { (void)c; }
int companion_alive(const companion* c) { (void)c; return 0; }
void companion_panel_size(const companion* c, int* w, int* h) { (void)c; if (w) *w = 0; if (h) *h = 0; }
void companion_submit(companion* c, const companion_frame* f) { (void)c; (void)f; }
void companion_clear(companion* c) { (void)c; }
int companion_submit_dmabuf(companion* c, const companion_dmabuf* b) { (void)c; (void)b; return -1; }
int companion_dmabuf_busy(companion* c, uint64_t id) { (void)c; (void)id; return 0; }
void companion_forget_dmabuf(companion* c, uint64_t id) { (void)c; (void)id; }
int companion_alloc_dmabuf(companion* c, int w, int h, companion_dmabuf* o, uint64_t* s) { (void)c; (void)w; (void)h; (void)o; (void)s; return -1; }
void companion_get_touch(companion* c, companion_touch* t) { (void)c; if (t) { t->down = 0; t->x = t->y = 0; } }
