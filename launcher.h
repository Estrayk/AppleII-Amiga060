#ifndef IIE060_LAUNCHER_H
#define IIE060_LAUNCHER_H

#include <stdbool.h>

#define IIE060_TITLE "IIe060 0.4"

enum VideoMode { VIDEO_RTG, VIDEO_AGA, VIDEO_WINDOW, VIDEO_WINDOW2X };
enum { PALETTE_COUNT = 4, DISK_PATH_SIZE = 1024 };

struct Options {
    enum VideoMode video;
    bool ahi, hud;
    unsigned palette;
};

struct LaunchOptions {
    struct Options options;
    bool floppy;
    char image[DISK_PATH_SIZE];
    char second[DISK_PATH_SIZE];
};

extern const char *const palette_names[PALETTE_COUNT + 1];
int launcher_select(struct LaunchOptions *launch);
void launcher_error(const char *message);

#endif
