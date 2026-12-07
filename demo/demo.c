// SPDX-License-Identifier: GPL-2.0-or-later
// companion-demo: leases the second panel, draws a 256x192 test pattern that
// follows touches, and prints them. Ctrl-C or a timeout (argv[1], seconds) ends it.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "companion.h"

static volatile sig_atomic_t stop = 0;
static void onSignal(int sig) { (void)sig; stop = 1; }

#include <dirent.h>
static int threadCount(void)
{
    int n = 0;
    DIR* d = opendir("/proc/self/task");
    if (!d) return -1;
    struct dirent* e;
    while ((e = readdir(d))) if (e->d_name[0] != '.') n++;
    closedir(d);
    return n;
}

int main(int argc, char** argv)
{
    // COMPANION_DEMO_CYCLES=N: open/close N times quickly, printing thread counts.
    const char* cyclesEnv = getenv("COMPANION_DEMO_CYCLES");
    if (cyclesEnv)
    {
        int cycles = atoi(cyclesEnv);
        printf("threads before: %d\n", threadCount());
        for (int i = 0; i < cycles; i++)
        {
            companion* c = companion_open(NULL);
            printf("cycle %d: open=%s threads=%d\n", i, c ? "ok" : "failed", threadCount());
            usleep(500000);
            companion_close(c);
            printf("cycle %d: closed threads=%d\n", i, threadCount());
        }
        return 0;
    }

    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    companion_config cfg;
    companion_config_init(&cfg);
    companion* c = companion_open(&cfg);
    if (!c)
    {
        fprintf(stderr, "companion-demo: no leased panel\n");
        return 1;
    }
    int pw, ph;
    companion_panel_size(c, &pw, &ph);
    printf("panel %dx%d\n", pw, ph);

    enum { W = 256, H = 192 };
    static unsigned px[W * H];
    float tx = 0.5f, ty = 0.5f;
    int wasDown = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (unsigned frame = 0; !stop && companion_alive(c); frame++)
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= seconds)
            break;

        companion_touch t;
        companion_get_touch(c, &t);
        if (t.down) { tx = t.x; ty = t.y; }
        if (t.down != wasDown)
            printf("touch %s at %.3f, %.3f\n", t.down ? "down" : "up", t.x, t.y);
        wasDown = t.down;

        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                unsigned r = (x + frame) & 0xFF, g = (y * 255) / H, b = ((x ^ y) & 0x20) ? 0x80 : 0x20;
                int dx = x - (int)(tx * W), dy = y - (int)(ty * H);
                if (dx * dx + dy * dy < 64) r = g = b = 0xFF;
                if (x == 0 || y == 0 || x == W - 1 || y == H - 1) r = g = b = 0xFF;
                px[y * W + x] = (r << 16) | (g << 8) | b;
            }
        companion_frame f = {px, W, H, W * 4, 4.0f / 3.0f, COMPANION_FILTER_NEAREST, COMPANION_FIT_CONTAIN};
        companion_submit(c, &f);
        usleep(16667);
    }
    companion_close(c);
    return 0;
}
