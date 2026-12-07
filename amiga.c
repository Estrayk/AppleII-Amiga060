#include "machine.h"
#include "disk2.h"
#include "launcher.h"
#include <devices/ahi.h>
#include <devices/audio.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <exec/execbase.h>
#include <exec/interrupts.h>
#include <graphics/modeid.h>
#include <graphics/gfxbase.h>
#include <graphics/sprite.h>
#include <intuition/screens.h>
#include <libraries/lowlevel.h>
#include <libraries/gadtools.h>
#include <proto/ahi.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/keymap.h>
#include <proto/lowlevel.h>
#include <proto/Picasso96.h>
#include <proto/timer.h>
#include <utility/hooks.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Library *P96Base, *KeymapBase, *LowLevelBase;
struct Library *AHIBase;
struct Device *TimerBase;
extern struct Library *GadToolsBase;
unsigned long __stack = 32768;
enum { AUDIO_SAMPLES = 256, AUDIO_QUEUE = 4 };
enum { AHI_SAMPLES = AUDIO_SAMPLES * 2, AHI_BUFFERS = 3, SPEAKER_RATE = 15345 };
/* Sprite control words, one transparent row, and terminating words. */
enum { POINTER_WORDS = 6 };
enum {
    AGA_HEIGHT = 256, AGA_TOP = (AGA_HEIGHT - HEIGHT) / 2,
    HUD_TOP = 4, HUD_ROWS = 9, HUD_RIGHT_X = WIDTH - 5 - 13 * 7,
    HUD_SPRITES = 7
};
struct HudImage {
    UWORD control[2];
    UWORD data[HUD_ROWS][2];
    UWORD end[2];
};
static struct HudImage *hud_images;
static struct SimpleSprite hud_sprites[HUD_SPRITES];
static unsigned hud_sprite_count;

extern void aga_c2p(unsigned width, unsigned rows, unsigned y,
                    const UBYTE *source, struct BitMap *bitmap);
#define PAULA_WORD(offset) (*(volatile UWORD *)(0xdff000UL + (offset)))
#define AUDIO_MEMORY ((AUDIO_QUEUE + 1) * AUDIO_SAMPLES)

static ULONG keyboard_joystick;
static struct MsgPort *audio_port;
static struct IOAudio *audio;
static struct Interrupt audio_irq, *previous_audio_irq;
static UBYTE *audio_buffer;
static bool audio_opened, audio_running;
static unsigned audio_mask, audio_irq_number;
static UWORD audio_irq_mask, previous_irq_mask, modulation_mask, previous_modulation;
static unsigned audio_producer;
static volatile unsigned audio_consumer;
static volatile unsigned queued[AUDIO_QUEUE];
static int audio_playing = -1, audio_armed = -1;

/* Direct AHI transport adapted from Estrayk/MDGME060.
 * MIT License
 *
 * Copyright (c) 2026 MDGME060 contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * This license applies to src/, original test tools and build.ps1. Bundled
 * third-party code in vendor/ and tests/reference/ retains its own licenses
 * and copyright notices.
 */
static struct MsgPort *ahi_port;
static struct AHIRequest *ahi_request;
static struct AHIAudioCtrl *ahi_control;
static struct Hook ahi_hook;
static WORD ahi_pcm[AHI_BUFFERS][AHI_SAMPLES];
static UBYTE ahi_staging[AHI_SAMPLES];
static unsigned ahi_staged, ahi_submitted, ahi_dropped;
static volatile unsigned ahi_played;
static volatile int ahi_current = -1, ahi_next = -1, ahi_pending = -1;
static volatile bool ahi_busy[AHI_BUFFERS];

/* AHI supplies the audio control in A2. Preserve it as a C argument. */
extern ULONG iie_ahi_entry(void);
__asm__(".text\n.even\n.globl _iie_ahi_entry\n_iie_ahi_entry:\n"
        "move.l a2,-(sp)\njsr _iie_ahi_boundary\naddq.l #4,sp\nrts\n");

ULONG iie_ahi_boundary(struct AHIAudioCtrl *control)
{
    /* The hook runs when a sample begins, so release the previous slot. */
    if (ahi_current >= 0) ahi_busy[ahi_current] = false;
    ahi_current = ahi_next;
    ahi_next = ahi_pending;
    ahi_pending = -1;
    if (ahi_current >= 0) {
        ++ahi_played;
        AHI_SetSound(0, ahi_next >= 0 ? (UWORD)ahi_next : AHI_NOSOUND, 0,
                     ahi_next >= 0 ? AHI_SAMPLES : 0, control, 0);
    }
    return 0;
}

static ULONG read_be32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 8) | p[3];
}

static void ahi_output_preferences(ULONG *mode, ULONG *rate)
{
    FILE *prefs = fopen("ENV:Sys/ahi.prefs", "rb");
    if (!prefs) prefs = fopen("ENVARC:Sys/ahi.prefs", "rb");
    if (!prefs) return;
    UBYTE form[12], chunk[8], unit[12];
    if (fread(form, 1, sizeof form, prefs) == sizeof form &&
        !memcmp(form, "FORM", 4) && !memcmp(form + 8, "PREF", 4)) {
        ULONG size = read_be32(form + 4);
        ULONG remaining = size >= 4 && size <= 65536 ? size - 4 : 0;
        while (remaining >= sizeof chunk && fread(chunk, 1, sizeof chunk, prefs) == sizeof chunk) {
            remaining -= sizeof chunk;
            ULONG length = read_be32(chunk + 4), consumed = 0;
            if (length > remaining || (length & 1) > remaining - length) break;
            if (!memcmp(chunk, "AHIU", 4) && length >= sizeof unit) {
                if (fread(unit, 1, sizeof unit, prefs) != sizeof unit) break;
                if (unit[0] == 0) {
                    *mode = read_be32(unit + 4);
                    *rate = read_be32(unit + 8);
                    break;
                }
                consumed = sizeof unit;
            }
            ULONG padded = length + (length & 1);
            if (fseek(prefs, padded - consumed, SEEK_CUR)) break;
            remaining -= padded;
        }
    }
    fclose(prefs);
}

static bool ahi_open(void)
{
    ahi_port = CreateMsgPort();
    if (!ahi_port) return false;
    ahi_request = (struct AHIRequest *)CreateIORequest(ahi_port, sizeof *ahi_request);
    if (!ahi_request) return false;
    ahi_request->ahir_Version = 4;
    if (OpenDevice(AHINAME, AHI_NO_UNIT, (struct IORequest *)ahi_request, 0)) return false;
    AHIBase = (struct Library *)ahi_request->ahir_Std.io_Device;
    ULONG mode = AHI_DEFAULT_ID, rate = AHI_DEFAULT_FREQ;
    ahi_output_preferences(&mode, &rate);
    ahi_hook.h_Entry = (HOOKFUNC)iie_ahi_entry;
    ahi_control = AHI_AllocAudio(AHIA_AudioID, mode, AHIA_MixFreq, rate,
        AHIA_Channels, 1, AHIA_Sounds, AHI_BUFFERS, AHIA_SoundFunc, (ULONG)&ahi_hook, TAG_DONE);
    if (!ahi_control) return false;
    for (unsigned i = 0; i < AHI_BUFFERS; ++i) {
        struct AHISampleInfo sample = {AHIST_M16S, ahi_pcm[i], AHI_SAMPLES};
        if (AHI_LoadSound(i, AHIST_DYNAMICSAMPLE, &sample, ahi_control)) return false;
    }
    return AHI_ControlAudio(ahi_control, AHIC_Play, TRUE, TAG_DONE) == 0;
}

static void ahi_frame(void)
{
    machine_audio(ahi_staging + ahi_staged, AUDIO_SAMPLES);
    ahi_staged += AUDIO_SAMPLES;
    if (ahi_staged < AHI_SAMPLES) return;
    ahi_staged = 0;
    unsigned slot = 0;
    while (slot < AHI_BUFFERS && ahi_busy[slot]) ++slot;
    if (slot == AHI_BUFFERS) {
        ++ahi_dropped;
        return;
    }
    for (unsigned i = 0; i < AHI_SAMPLES; ++i)
        ahi_pcm[slot][i] = (BYTE)ahi_staging[i] * 256;
    CacheClearE(ahi_pcm[slot], sizeof ahi_pcm[slot], CACRF_ClearD);
    Disable();
    ahi_busy[slot] = true;
    ++ahi_submitted;
    if (ahi_next >= 0 && ahi_current < 0 && ahi_pending >= 0) {
        /* Until the first hook, only the starting sample and its successor
         * can be staged. Playback will catch up at the next boundary. */
        ahi_busy[slot] = false;
        --ahi_submitted;
        ++ahi_dropped;
    } else if (ahi_next >= 0) {
        ahi_pending = slot;
    } else {
        ahi_next = slot;
        if (ahi_current < 0) {
            AHI_SetFreq(0, SPEAKER_RATE, ahi_control, AHISF_IMM);
            AHI_SetVol(0, 0x10000, 0x8000, ahi_control, AHISF_IMM);
            AHI_SetSound(0, slot, 0, AHI_SAMPLES, ahi_control, AHISF_IMM);
        } else {
            AHI_SetSound(0, slot, 0, AHI_SAMPLES, ahi_control, 0);
        }
    }
    Enable();
}

static void ahi_close(void)
{
    if (ahi_control) {
        AHI_ControlAudio(ahi_control, AHIC_Play, FALSE, TAG_DONE);
        AHI_FreeAudio(ahi_control);
    }
    if (AHIBase) CloseDevice((struct IORequest *)ahi_request);
    if (ahi_request) DeleteIORequest((struct IORequest *)ahi_request);
    if (ahi_port) DeleteMsgPort(ahi_port);
}

static void point_audio(unsigned index)
{
    ULONG address = (ULONG)(audio_buffer + index * AUDIO_SAMPLES);
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (!(audio_mask & (1u << channel))) continue;
        unsigned base = 0xa0 + channel * 16;
        PAULA_WORD(base) = address >> 16;
        PAULA_WORD(base + 2) = address;
        PAULA_WORD(base + 4) = AUDIO_SAMPLES / 2;
    }
}

static void audio_boundary(void)
{
    PAULA_WORD(0x9c) = audio_irq_mask;
    PAULA_WORD(0x9c) = audio_irq_mask;
    if (audio_playing >= 0) queued[audio_playing] = 0;
    audio_playing = audio_armed;
    unsigned next = audio_consumer;
    if (queued[next]) {
        audio_armed = next;
        audio_consumer = (next + 1) % AUDIO_QUEUE;
        point_audio(next);
    } else {
        audio_armed = -1;
        point_audio(AUDIO_QUEUE);
    }
}

static void sound_open(void)
{
    static UBYTE channels[] = {3, 12, 6, 9, 1, 2, 4, 8};
    audio_port = CreateMsgPort();
    if (!audio_port) return;
    audio = (struct IOAudio *)CreateIORequest(audio_port, sizeof *audio);
    if (!audio) return;
    audio_buffer = AllocMem(AUDIO_MEMORY, MEMF_CHIP | MEMF_CLEAR);
    if (!audio_buffer) return;
    audio->ioa_Data = channels;
    audio->ioa_Length = sizeof channels;
    if (OpenDevice(AUDIONAME, 0, (struct IORequest *)audio, 0)) return;
    audio_opened = true;
    audio_mask = (ULONG)audio->ioa_Request.io_Unit & 15;
    if (!audio_mask) return;

    unsigned master = 0;
    while (!(audio_mask & (1u << master))) ++master;
    audio_irq_number = 7 + master;
    audio_irq_mask = 1u << audio_irq_number;
    UWORD reserved_irqs = audio_mask << 7;
    modulation_mask = audio_mask | (audio_mask << 4);
    audio_irq.is_Node.ln_Type = NT_INTERRUPT;
    audio_irq.is_Node.ln_Name = "IIe060 Paula DMA";
    audio_irq.is_Code = audio_boundary;
    CacheClearE(audio_buffer, AUDIO_MEMORY, CACRF_ClearD);
    UWORD period = SysBase->VBlankFrequency == 60 ? 233 : 231;

    Disable();
    previous_irq_mask = PAULA_WORD(0x1c) & reserved_irqs;
    previous_modulation = PAULA_WORD(0x10) & modulation_mask;
    PAULA_WORD(0x96) = audio_mask;
    PAULA_WORD(0x9a) = reserved_irqs;
    PAULA_WORD(0x9c) = reserved_irqs;
    PAULA_WORD(0x9e) = modulation_mask;
    previous_audio_irq = SetIntVector(audio_irq_number, &audio_irq);
    point_audio(AUDIO_QUEUE);
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (!(audio_mask & (1u << channel))) continue;
        PAULA_WORD(0xa6 + channel * 16) = period;
        PAULA_WORD(0xa8 + channel * 16) = 48;
    }
    audio_running = true;
    PAULA_WORD(0x9a) = 0x8000 | audio_irq_mask;
    PAULA_WORD(0x96) = 0x8200 | audio_mask;
    Enable();
}

static void sound_frame(void)
{
    if (!audio_running || queued[audio_producer]) return;
    UBYTE *pcm = audio_buffer + audio_producer * AUDIO_SAMPLES;
    machine_audio(pcm, AUDIO_SAMPLES);
    CacheClearE(pcm, AUDIO_SAMPLES, CACRF_ClearD);
    queued[audio_producer] = 1;
    audio_producer = (audio_producer + 1) % AUDIO_QUEUE;
}

static void sound_close(void)
{
    if (audio_running) {
        UWORD reserved_irqs = audio_mask << 7;
        Disable();
        PAULA_WORD(0x9a) = reserved_irqs;
        PAULA_WORD(0x96) = audio_mask;
        PAULA_WORD(0x9c) = reserved_irqs;
        PAULA_WORD(0x9c) = reserved_irqs;
        for (unsigned channel = 0; channel < 4; ++channel)
            if (audio_mask & (1u << channel)) PAULA_WORD(0xa8 + channel * 16) = 0;
        SetIntVector(audio_irq_number, previous_audio_irq);
        PAULA_WORD(0x9e) = 0x8000 | previous_modulation;
        PAULA_WORD(0x9a) = 0x8000 | previous_irq_mask;
        Enable();
        WaitTOF();
    }
    if (audio_opened) CloseDevice((struct IORequest *)audio);
    if (audio_buffer) FreeMem(audio_buffer, AUDIO_MEMORY);
    if (audio) DeleteIORequest((struct IORequest *)audio);
    if (audio_port) DeleteMsgPort(audio_port);
}

static unsigned paddle_value(ULONG state, ULONG negative, ULONG positive)
{
    ULONG axis = state & (negative | positive);
    if (axis == negative) return 0;
    if (axis == positive) return 255;
    return 128;
}

static void poll_joystick(void)
{
    ULONG state = keyboard_joystick;
    if (LowLevelBase) {
        ULONG physical = ReadJoyPort(1);
        ULONG type = physical & JP_TYPE_MASK;
        if (type == JP_TYPE_JOYSTK || type == JP_TYPE_GAMECTLR)
            state |= physical;
    }
    machine_paddle(0, paddle_value(state, JPF_JOY_LEFT, JPF_JOY_RIGHT));
    machine_paddle(1, paddle_value(state, JPF_JOY_UP, JPF_JOY_DOWN));
    machine_buttons(((state & JPF_BUTTON_RED) ? 1u : 0u) |
                    ((state & JPF_BUTTON_BLUE) ? 2u : 0u));
}

const char *const palette_names[PALETTE_COUNT + 1] = {
    "IIe060", "NTSC //e", "Apple IIgs", "AppleWin", NULL
};

/* RGB samples in Apple II lo-res color order.
 * The three alternate sets are from MiSTer-devel/Apple-II_MiSTer,
 * rtl/video/vga_controller.v (Newsdee, 2026).
 */
static const ULONG palettes[][16] = {
    {
        0x000000, 0xDD0033, 0x000099, 0xDD22DD, 0x007722, 0x555555, 0x0000FF, 0x66AAFF,
        0x885500, 0xFF6600, 0xAAAAAA, 0xFF9988, 0x11DD00, 0xFFFF00, 0x44FF99, 0xFFFFFF
    },
    {
        0x000000, 0x9F1B48, 0x4832EB, 0xD643EF, 0x197544, 0x818181, 0x3692FF, 0xD89EFF,
        0x496500, 0xD87300, 0x818181, 0xFB8FBC, 0x3CCC00, 0xBCD600, 0x6CE6B8, 0xF1F1F1
    },
    {
        0x000000, 0xDB1F42, 0x0C11A4, 0xDC43E1, 0x1C8231, 0xB3B3B3, 0x393DFF, 0x7AB3FF,
        0x916400, 0xFA7700, 0x636363, 0xFBA593, 0x40DE00, 0xFEFE00, 0x67FCA4, 0xFFFFFF
    },
    {
        0x000000, 0x930B7C, 0x1F35D3, 0xBB36FF, 0x00760C, 0x7E7E7E, 0x07A8E0, 0x9DACFF,
        0x624C00, 0xF9561D, 0x7E7E7E, 0xFF81EC, 0x43C800, 0xDCCD16, 0x5DF784, 0xFFFFFF
    }
};

static ULONG palette_color(unsigned selection, unsigned index)
{
    return index < 16 ? palettes[selection][index] :
        (index == LED_DIM_PEN ? 0x007722 : 0x11DD00);
}

static ULONG rgb_component(ULONG color, unsigned channel)
{
    return ((color >> (16 - channel * 8)) & 255) * 0x01010101UL;
}

static void load_palette(struct Screen *screen, unsigned selection, bool aga)
{
    unsigned count = aga ? 16 : 18;
    ULONG rgb[1 + 18 * 3 + 1] = {count << 16};
    for (unsigned index = 0; index < count; ++index) {
        ULONG color = palette_color(selection, index);
        for (unsigned channel = 0; channel < 3; ++channel)
            rgb[1 + index * 3 + channel] = rgb_component(color, channel);
    }
    LoadRGB32(&screen->ViewPort, rgb);
}

enum { PALETTE_COLORS = LED_BRIGHT_PEN + 1 };
struct Pixel24 { UBYTE r, g, b; };
struct DesktopVideo {
    struct ColorMap *color_map;
    RGBFTYPE format;
    unsigned scale, bytes, stride;
    UBYTE *buffer;
    UBYTE *previous_pixels;
    LONG pens[PALETTE_COLORS];
    union {
        UBYTE indexed[PALETTE_COLORS];
        UWORD word[PALETTE_COLORS];
        struct Pixel24 triple[PALETTE_COLORS];
        ULONG longword[PALETTE_COLORS];
    } colors;
    bool redraw;
};

static void release_desktop_pens(struct DesktopVideo *video)
{
    for (unsigned i = 0; i < PALETTE_COLORS; ++i)
        if (video->pens[i] >= 0) ReleasePen(video->color_map, video->pens[i]);
}

static unsigned desktop_pixel_bytes(RGBFTYPE format)
{
    switch (format) {
        case RGBFB_NONE: case RGBFB_CLUT: return 1;
        case RGBFB_R5G6B5: case RGBFB_R5G6B5PC: case RGBFB_B5G6R5PC:
        case RGBFB_R5G5B5: case RGBFB_R5G5B5PC: case RGBFB_B5G5R5PC: return 2;
        case RGBFB_R8G8B8: case RGBFB_B8G8R8: return 3;
        case RGBFB_A8R8G8B8: case RGBFB_A8B8G8R8:
        case RGBFB_R8G8B8A8: case RGBFB_B8G8R8A8: return 4;
        default: return 0;
    }
}

static void desktop_palette(struct DesktopVideo *video, unsigned selection)
{
    if (video->bytes == 1) release_desktop_pens(video);
    for (unsigned i = 0; i < PALETTE_COLORS; ++i) {
        ULONG rgb = palette_color(selection, i);
        unsigned r = rgb >> 16, g = (rgb >> 8) & 255, b = rgb & 255;
        switch (video->bytes) {
            case 1: {
                ULONG red = rgb_component(rgb, 0), green = rgb_component(rgb, 1);
                ULONG blue = rgb_component(rgb, 2);
                LONG pen = ObtainBestPen(video->color_map, red, green, blue,
                    OBP_Precision, PRECISION_IMAGE, OBP_FailIfBad, FALSE, TAG_DONE);
                video->pens[i] = pen;
                if (pen < 0) pen = FindColor(video->color_map, red, green, blue, -1);
                video->colors.indexed[i] = pen < 0 ? 0 : pen;
                break;
            }
            case 2: {
                RGBFTYPE fmt = video->format;
                bool rgb565 = fmt == RGBFB_R5G6B5 || fmt == RGBFB_R5G6B5PC || fmt == RGBFB_B5G6R5PC;
                bool bgr = fmt == RGBFB_B5G6R5PC || fmt == RGBFB_B5G5R5PC;
                unsigned first = (bgr ? b : r) >> 3, last = (bgr ? r : b) >> 3;
                UWORD packed = rgb565 ? (first << 11) | ((g >> 2) << 5) | last
                                      : (first << 10) | ((g >> 3) << 5) | last;
                if (fmt != RGBFB_R5G6B5 && fmt != RGBFB_R5G5B5)
                    packed = (packed << 8) | (packed >> 8);
                video->colors.word[i] = packed;
                break;
            }
            case 3:
                video->colors.triple[i] = video->format == RGBFB_R8G8B8 ?
                    (struct Pixel24){r, g, b} : (struct Pixel24){b, g, r};
                break;
            case 4: {
                bool bgr = video->format == RGBFB_A8B8G8R8 || video->format == RGBFB_B8G8R8A8;
                ULONG ordered = bgr ? (b << 16) | (g << 8) | r : rgb;
                bool alpha_first = video->format == RGBFB_A8R8G8B8 || video->format == RGBFB_A8B8G8R8;
                video->colors.longword[i] = alpha_first ? 0xff000000UL | ordered :
                    (ordered << 8) | 255;
                break;
            }
        }
    }
    video->redraw = true;
}

static void convert_desktop_row(struct DesktopVideo *video, unsigned row)
{
    const UBYTE *source = pixels + row * WIDTH;
    UBYTE *target = video->buffer + row * video->scale * video->stride;
    bool doubled = video->scale == 2;
    unsigned scale = video->scale;
    switch (video->bytes) {
        case 1:
            for (unsigned x = 0; x < WIDTH; ++x) {
                UBYTE color = video->colors.indexed[source[x]];
                target[x * scale] = color;
                if (doubled) target[x * scale + 1] = color;
            }
            break;
        case 2: {
            UWORD *out = (UWORD *)target;
            for (unsigned x = 0; x < WIDTH; ++x) {
                UWORD color = video->colors.word[source[x]];
                out[x * scale] = color;
                if (doubled) out[x * scale + 1] = color;
            }
            break;
        }
        case 3: {
            struct Pixel24 *out = (struct Pixel24 *)target;
            for (unsigned x = 0; x < WIDTH; ++x) {
                struct Pixel24 color = video->colors.triple[source[x]];
                out[x * scale] = color;
                if (doubled) out[x * scale + 1] = color;
            }
            break;
        }
        case 4: {
            ULONG *out = (ULONG *)target;
            for (unsigned x = 0; x < WIDTH; ++x) {
                ULONG color = video->colors.longword[source[x]];
                out[x * scale] = color;
                if (doubled) out[x * scale + 1] = color;
            }
            break;
        }
    }
    if (doubled) memcpy(target + video->stride, target, video->stride);
}

static void present_desktop(struct Window *window, struct DesktopVideo *video)
{
    unsigned scale = video->scale, width = WIDTH * scale;
    unsigned left = window->BorderLeft, top = window->BorderTop;
    bool rows[HEIGHT];
    for (unsigned y = 0; y < HEIGHT; ++y) {
        unsigned offset = y * WIDTH;
        rows[y] = video->redraw || (changed_lines[y] &&
            memcmp(pixels + offset, video->previous_pixels + offset, WIDTH) != 0);
    }
    unsigned row = 0;
    while (row < HEIGHT) {
        if (!rows[row]) { ++row; continue; }
        unsigned first = row;
        do {
            convert_desktop_row(video, row++);
        } while (row < HEIGHT && rows[row]);
        memcpy(video->previous_pixels + first * WIDTH, pixels + first * WIDTH,
               (row - first) * WIDTH);
        UBYTE *source = video->buffer + first * scale * video->stride;
        unsigned dest_y = top + first * scale, height = (row - first) * scale;
        if (video->bytes == 1) {
            WriteChunkyPixels(window->RPort, left, dest_y, left + width - 1,
                              dest_y + height - 1, source, video->stride);
        } else {
            struct RenderInfo render = {source, video->stride, 0, video->format};
            p96WritePixelArray(&render, 0, 0, window->RPort, left, dest_y, width, height);
        }
    }
    video->redraw = false;
}

enum { MENU_SIDE, MENU_RESET, MENU_QUIT };

static void swap_disk_side(void)
{
    unsigned side = machine_swap_disk();
    if (side) printf("Disk II: side %c\n", side == 1 ? 'A' : 'B');
}

static bool poll_window(struct Window *window, unsigned *palette, bool aga,
                        struct DesktopVideo *desktop)
{
    struct IntuiMessage *msg;
    while ((msg = desktop ? GT_GetIMsg(window->UserPort) :
                            (struct IntuiMessage *)GetMsg(window->UserPort))) {
        ULONG type = msg->Class;
        UWORD code = msg->Code, qualifier = msg->Qualifier;
        if (desktop) GT_ReplyIMsg(msg);
        else ReplyMsg((struct Message *)msg);
        if (type == IDCMP_CLOSEWINDOW || (type == IDCMP_RAWKEY && code == 0x59))
            return false;
        if (desktop && type == IDCMP_MENUPICK) {
            while (code != MENUNULL) {
                struct MenuItem *item = ItemAddress(window->MenuStrip, code);
                if (!item) break;
                switch (ITEMNUM(code)) {
                    case MENU_QUIT: return false;
                    case MENU_RESET: machine_reset(); break;
                    case MENU_SIDE: swap_disk_side(); break;
                }
                code = item->NextSelect;
            }
        }
        if (desktop && type == IDCMP_REFRESHWINDOW) {
            GT_BeginRefresh(window);
            desktop->redraw = true;
            present_desktop(window, desktop);
            GT_EndRefresh(window, TRUE);
        }
        if (type == IDCMP_INACTIVEWINDOW) keyboard_joystick = 0;
        if (type != IDCMP_RAWKEY) continue;
        unsigned direction = 0;
        ULONG mask = 0;
        switch (code & 127) {
            case 0x4c: direction = 0x0b; mask = JPF_JOY_UP; break;
            case 0x4d: direction = 0x0a; mask = JPF_JOY_DOWN; break;
            case 0x4e: direction = 0x15; mask = JPF_JOY_RIGHT; break;
            case 0x4f: direction = 0x08; mask = JPF_JOY_LEFT; break;
            case 0x64: mask = JPF_BUTTON_RED; break;
            case 0x65: mask = JPF_BUTTON_BLUE; break;
        }
        keyboard_joystick = code & 128 ? keyboard_joystick & ~mask : keyboard_joystick | mask;
        if (code & 128) continue;
        if (code == 0x56) {
            if (!(qualifier & IEQUALIFIER_REPEAT)) {
                *palette = (*palette + 1) % (sizeof palettes / sizeof palettes[0]);
                if (desktop) desktop_palette(desktop, *palette);
                else load_palette(window->WScreen, *palette, aga);
                printf("RGB palette: %s\n", palette_names[*palette]);
            }
            continue;
        }
        if (code == 0x57) {
            swap_disk_side();
            continue;
        }
        if (code == 0x58) { machine_reset(); continue; }
        if (direction) { machine_key(direction); continue; }
        struct InputEvent event = {0};
        char translated[4];
        event.ie_Class = IECLASS_RAWKEY;
        event.ie_Code = code;
        event.ie_Qualifier = qualifier;
        if (KeymapBase && MapRawKey(&event, translated, sizeof translated, NULL) == 1)
            machine_key((unsigned char)translated[0] & 127);
    }
    return true;
}

static uint32_t now(void)
{
    struct EClockVal value;
    ReadEClock(&value);
    return value.ev_lo;
}

static void present(struct RastPort *target)
{
    unsigned row = 0;
    while (row < HEIGHT) {
        if (!changed_lines[row]) { ++row; continue; }
        unsigned first = row++;
        while (row < HEIGHT && changed_lines[row]) ++row;
        WriteChunkyPixels(target, 0, first, WIDTH - 1, row - 1,
                          pixels + first * WIDTH, WIDTH);
    }
}

static void close_hud_sprites(void)
{
    while (hud_sprite_count) FreeSprite(hud_sprites[--hud_sprite_count].num);
    if (hud_images) {
        WaitTOF();
        WaitTOF();
        FreeMem(hud_images, sizeof *hud_images * HUD_SPRITES);
        hud_images = NULL;
    }
}

static void open_hud_sprites(struct ViewPort *viewport)
{
    hud_images = AllocMem(sizeof *hud_images * HUD_SPRITES, MEMF_CHIP | MEMF_CLEAR);
    if (!hud_images) return;
    for (unsigned i = 0; i < HUD_SPRITES; ++i) {
        struct SimpleSprite *sprite = &hud_sprites[i];
        sprite->height = HUD_ROWS;
        if (GetSprite(sprite, i + 1) < 0) {
            close_hud_sprites();
            return;
        }
        ++hud_sprite_count;
    }
    SetRGB32(viewport, 18, 0, 0x77777777, 0x22222222);
    SetRGB32(viewport, 19, 0x11111111, 0xDDDDDDDD, 0);
    for (unsigned pen = 21; pen <= 29; pen += 4)
        SetRGB32(viewport, pen, 0xffffffff, 0xffffffff, 0xffffffff);
    for (unsigned i = 0; i < HUD_SPRITES; ++i) {
        struct SimpleSprite *sprite = &hud_sprites[i];
        ChangeSprite(viewport, sprite, (UWORD *)&hud_images[i]);
        MoveSprite(viewport, sprite, i ? HUD_RIGHT_X + (i - 1) * 16 : 0,
                   AGA_TOP + HUD_TOP);
    }
}

static void present_aga(struct BitMap *bitmap)
{
    if (changed_lines[HUD_TOP]) {
        UBYTE hud[HUD_ROWS][WIDTH] = {{0}};
        for (unsigned row = 0; row < HUD_ROWS; ++row) {
            const UBYTE *line = pixels + (HUD_TOP + row) * WIDTH;
            if (hud_images) {
                UWORD led = 0, bright = 0;
                for (unsigned x = 0; x < 16; ++x) {
                    if (line[x]) led |= 0x8000 >> x;
                    if (line[x] == LED_BRIGHT_PEN) bright |= 0x8000 >> x;
                }
                hud_images[0].data[row][0] = bright;
                hud_images[0].data[row][1] = led;
                for (unsigned i = 1; i < HUD_SPRITES; ++i) {
                    UWORD glyphs = 0;
                    const UBYTE *text = line + HUD_RIGHT_X + (i - 1) * 16;
                    for (unsigned x = 0; x < 16; ++x)
                        if (text[x]) glyphs |= 0x8000 >> x;
                    hud_images[i].data[row][0] = glyphs;
                }
                memcpy(hud[row] + 16, line + 16, HUD_RIGHT_X - 16);
            } else {
                memcpy(hud[row], line, WIDTH);
                for (unsigned x = 0; x < 16; ++x) {
                    if (hud[row][x] == LED_DIM_PEN) hud[row][x] = 4;
                    if (hud[row][x] == LED_BRIGHT_PEN) hud[row][x] = 12;
                }
            }
        }
        if (hud_images) CacheClearE(hud_images, sizeof *hud_images * HUD_SPRITES, CACRF_ClearD);
        aga_c2p(WIDTH, HUD_ROWS, AGA_TOP + HUD_TOP, hud[0], bitmap);
    }
    unsigned row = HUD_TOP + HUD_ROWS;
    while (row < HEIGHT) {
        if (!changed_lines[row]) { ++row; continue; }
        unsigned first = row++;
        while (row < HEIGHT && changed_lines[row]) ++row;
        aga_c2p(WIDTH, row - first, AGA_TOP + first, pixels + first * WIDTH, bitmap);
    }
}

static const char version_tag[] = "$VER: " IIE060_TITLE " (04.12.2026)";

static int run_emulator(const struct Options *options, const char *firmware,
                        const char *font_path, const char *disk_path, bool floppy,
                        const char *disk2_rom, const char *second_side, unsigned limit);

int main(int argc, char **argv)
{
    if (argc <= 1) {
        struct LaunchOptions launch = {.options = {VIDEO_AGA, false, true, 0}};
        int selected = launcher_select(&launch);
        if (selected <= 0) {
            if (selected < 0) launcher_error("Could not open the IIe060 setup window.");
            return selected < 0 ? 20 : 0;
        }
#ifdef IIE_EMBEDDED_FONT
        const char *font = NULL;
#else
        const char *font = "PROGDIR:IIe060-Video.rom";
#endif
#ifdef IIE_EMBEDDED_DISK2
        const char *disk2 = NULL;
#else
        const char *disk2 = launch.floppy ? "PROGDIR:DISK2.ROM" : NULL;
#endif
        int result = run_emulator(&launch.options, "PROGDIR:APPLE2E.ROM", font,
            launch.image, launch.floppy, disk2, launch.second[0] ? launch.second : NULL, 0);
        if (result) launcher_error("Could not start emulation. Check that the selected disk image, "
                                   "required ROMs next to IIe060 and selected video and audio modes are available.");
        return result;
    }
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts(version_tag + sizeof "$VER: " - 1);
        return 0;
    }
    struct Options options = {VIDEO_RTG, false, true, 0};
    while (argc > 1) {
        const char *option = argv[1];
        if (!strcmp(option, "--no-hud")) options.hud = false;
        else if (!strcmp(option, "--ahi")) options.ahi = true;
        else if (options.video == VIDEO_RTG && !strcmp(option, "--aga")) options.video = VIDEO_AGA;
        else if (options.video == VIDEO_RTG && !strcmp(option, "--window")) options.video = VIDEO_WINDOW;
        else if (options.video == VIDEO_RTG && !strcmp(option, "--window2x")) options.video = VIDEO_WINDOW2X;
        else break;
        --argc;
        ++argv;
    }
#ifdef IIE_EMBEDDED_FONT
    const int disk_argument = 2;
    const char *prefix = "IIe060 [--aga|--window|--window2x] [--no-hud] [--ahi] APPLE2E.ROM";
#else
    const int disk_argument = 3;
    const char *prefix = "IIe060 [--aga|--window|--window2x] [--no-hud] [--ahi] APPLE2E.ROM VIDEO.ROM";
#endif
    bool floppy = argc > disk_argument && !strcmp(argv[disk_argument], "--nib");
#ifdef IIE_EMBEDDED_DISK2
    const int first_side = disk_argument + 1;
    const char *disk2_usage = "";
#else
    const int first_side = disk_argument + 2;
    const char *disk2_usage = "DISK2.ROM ";
#endif
    int end = argc;
    unsigned limit = 0;
    if (floppy && argc >= first_side + 3 && !strcmp(argv[argc - 2], "--frames")) {
        limit = strtoul(argv[argc - 1], NULL, 10);
        end -= 2;
    }
    if (argc <= disk_argument || (floppy ? end < first_side + 1 || end > first_side + 2
                                        : argc > disk_argument + 2)) {
        printf("Usage: %s image.hdv [frames]\n", prefix);
        printf("       %s --nib %ssideA.nib [sideB.nib] [--frames n]\n", prefix, disk2_usage);
        puts("F8 swaps sides. F9 resets the Apple IIe. F10 quits.");
        return 10;
    }
    const char *font_path = disk_argument == 3 ? argv[2] : NULL;
    const char *disk_path = argv[floppy ? first_side : disk_argument];
    const char *disk2_rom = floppy && first_side == disk_argument + 2 ? argv[disk_argument + 1] : NULL;
    const char *second_side = floppy && end == first_side + 2 ? argv[first_side + 1] : NULL;
    if (!floppy && argc == disk_argument + 2) limit = strtoul(argv[disk_argument + 1], NULL, 10);
    return run_emulator(&options, argv[1], font_path, disk_path, floppy, disk2_rom, second_side, limit);
}

static int run_emulator(const struct Options *options, const char *firmware,
                        const char *font_path, const char *disk_path, bool floppy,
                        const char *disk2_rom, const char *second_side, unsigned limit)
{
    bool aga = options->video == VIDEO_AGA, hud = options->hud, use_ahi = options->ahi;
    struct DesktopVideo desktop = {0};
    if (options->video == VIDEO_WINDOW) desktop.scale = 1;
    if (options->video == VIDEO_WINDOW2X) desktop.scale = 2;
    if (!machine_open(firmware, font_path, disk_path, floppy, disk2_rom, second_side)) {
        puts(floppy ? "Could not read the firmware or 232960-byte NIB image."
                    : "Could not read the IIe Enhanced firmware, character ROM or .hdv image.");
        return 20;
    }
    machine_reset();
    struct Screen *screen = NULL;
    struct BitMap *bitmap = NULL;
    struct Window *window = NULL;
    struct Menu *play_menu = NULL;
    APTR play_visual = NULL;
    bool play_gadtools = false, menu_attached = false;
    UWORD *blank_pointer = NULL;
    struct MsgPort *port = CreateMsgPort();
    struct timerequest *timer = port ?
        (struct timerequest *)CreateIORequest(port, sizeof *timer) : NULL;
    int result = 20;
    if (!timer || OpenDevice(TIMERNAME, UNIT_VBLANK, (struct IORequest *)timer, 0))
        goto cleanup;
    TimerBase = timer->tr_node.io_Device;
    unsigned palette = options->palette;
    if (!aga) {
        P96Base = OpenLibrary("Picasso96API.library", 0);
        if (!P96Base && !desktop.scale) goto cleanup;
    }
    if (desktop.scale) {
        for (unsigned i = 0; i < PALETTE_COLORS; ++i) desktop.pens[i] = -1;
        screen = LockPubScreen("Workbench");
        if (!screen) goto cleanup;
        GadToolsBase = OpenLibrary("gadtools.library", 39);
        if (!GadToolsBase) goto cleanup;
        play_gadtools = true;
        play_visual = GetVisualInfo(screen, TAG_DONE);
        if (!play_visual) goto cleanup;
        struct RastPort metrics;
        InitRastPort(&metrics);
        SetFont(&metrics, GfxBase->DefaultFont);
        struct TextAttr play_font;
        AskFont(&metrics, &play_font);
        const struct NewMenu menu_layout[] = {
            {NM_TITLE, (CONST_STRPTR)"Emulation", NULL, 0, 0, NULL},
            {NM_ITEM, (CONST_STRPTR)"Change Side", NULL,
                floppy && second_side ? 0 : NM_ITEMDISABLED, 0, NULL},
            {NM_ITEM, (CONST_STRPTR)"Reset Apple IIe", NULL, 0, 0, NULL},
            {NM_ITEM, (CONST_STRPTR)"Quit", NULL, 0, 0, NULL},
            {NM_END, NULL, NULL, 0, 0, NULL}
        };
        play_menu = CreateMenus(menu_layout, TAG_DONE);
        if (!play_menu || !LayoutMenus(play_menu, play_visual, GTMN_TextAttr,
                                       (ULONG)&play_font, TAG_DONE)) goto cleanup;
        bitmap = screen->RastPort.BitMap;
        if (P96Base) desktop.format = p96GetBitMapAttr(bitmap, P96BMA_RGBFORMAT);
        desktop.bytes = desktop_pixel_bytes(desktop.format);
        if (!desktop.bytes || (desktop.format == RGBFB_NONE && GetBitMapAttr(bitmap, BMA_DEPTH) > 8))
            goto cleanup;
        unsigned width = WIDTH * desktop.scale, height = HEIGHT * desktop.scale;
        desktop.stride = width * desktop.bytes;
        desktop.buffer = malloc(desktop.stride * height);
        desktop.previous_pixels = malloc(WIDTH * HEIGHT);
        if (!desktop.buffer || !desktop.previous_pixels) goto cleanup;
        desktop.color_map = screen->ViewPort.ColorMap;
        window = OpenWindowTags(NULL, WA_PubScreen, (ULONG)screen,
            WA_Title, (ULONG)"IIe060", WA_InnerWidth, width, WA_InnerHeight, height,
            WA_CloseGadget, TRUE, WA_DragBar, TRUE, WA_DepthGadget, TRUE,
            WA_Activate, TRUE, WA_SmartRefresh, TRUE,
            WA_IDCMP, IDCMP_MENUPICK | IDCMP_RAWKEY | IDCMP_CLOSEWINDOW | IDCMP_INACTIVEWINDOW | IDCMP_REFRESHWINDOW,
            TAG_DONE);
        if (!window || window->Width - window->BorderLeft - window->BorderRight != (int)width ||
                       window->Height - window->BorderTop - window->BorderBottom != (int)height)
            goto cleanup;
        menu_attached = SetMenuStrip(window, play_menu);
        if (!menu_attached) goto cleanup;
        desktop_palette(&desktop, palette);
    } else {
        ULONG mode = PAL_MONITOR_ID | LORES_KEY;
        if (!aga) {
            mode = p96BestModeIDTags(P96BIDTAG_NominalWidth, WIDTH,
                P96BIDTAG_NominalHeight, HEIGHT, P96BIDTAG_Depth, 8, TAG_DONE);
        }
        if (mode == (ULONG)INVALID_ID) goto cleanup;
        screen = OpenScreenTags(NULL, SA_DisplayID, mode, SA_Width, WIDTH,
            SA_Height, aga ? AGA_HEIGHT : HEIGHT, SA_Depth, aga ? 4 : 8,
            SA_ColorMapEntries, aga ? 32 : 256, SA_ShowTitle, FALSE, TAG_DONE);
        if (!screen) goto cleanup;
        bitmap = screen->RastPort.BitMap;
        if (aga && (!(GetBitMapAttr(bitmap, BMA_FLAGS) & BMF_STANDARD) ||
                    (ULONG)GetVPModeID(&screen->ViewPort) != mode)) goto cleanup;
        load_palette(screen, palette, aga);
        window = OpenWindowTags(NULL, WA_CustomScreen, (ULONG)screen,
            WA_Width, WIDTH, WA_Height, aga ? AGA_HEIGHT : HEIGHT,
            WA_Borderless, TRUE, WA_Activate, TRUE,
            WA_IDCMP, IDCMP_RAWKEY | IDCMP_CLOSEWINDOW | IDCMP_INACTIVEWINDOW,
            WA_RMBTrap, TRUE, TAG_DONE);
        if (!window) goto cleanup;
        blank_pointer = AllocMem(POINTER_WORDS * sizeof *blank_pointer, MEMF_CHIP | MEMF_CLEAR);
        if (blank_pointer) SetPointer(window, blank_pointer, 1, 16, 0, 0);
        if (aga && hud) open_hud_sprites(&screen->ViewPort);
    }
    KeymapBase = OpenLibrary("keymap.library", 36);
    LowLevelBase = OpenLibrary("lowlevel.library", 40);
    if (use_ahi) {
        if (!ahi_open()) {
            puts("Could not start AHI Direct. Check ahi.device v4 or newer and the AHI output mode.");
            result = 10;
            goto cleanup;
        }
    } else sound_open();
    struct EClockVal value;
    uint32_t rate = ReadEClock(&value), frame_time = (rate * 1001u / 60000u);
    uint32_t deadline = value.ev_lo, sample = deadline, busy = 0;
    unsigned rendered = 0, emulated = 0, fps = 0, cpu = 0;
    while (poll_window(window, &palette, aga, desktop.scale ? &desktop : NULL) &&
           !(SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C)) {
        uint32_t start = now();
        if ((int32_t)(start - deadline) < 0) { WaitTOF(); continue; }
        poll_joystick();
        do {
            machine_run();
            if (use_ahi) ahi_frame();
            else sound_frame();
            ++emulated;
            deadline += frame_time;
            if (limit && emulated >= limit) break;
        } while ((int32_t)(start - deadline) >= 0 && (int32_t)(deadline + frame_time * 2 - start) >= 0);
        if ((int32_t)(start - deadline) >= 0) deadline = start + frame_time;
        machine_render(cpu, fps, hud);
        if (desktop.scale) present_desktop(window, &desktop);
        else if (aga) present_aga(bitmap);
        else present(window->RPort);
        ++rendered;
        uint32_t end = now(), elapsed = end - sample;
        busy += end - start;
        if (elapsed >= rate) {
            cpu = busy >= elapsed ? 100 : busy * 100 / elapsed;
            fps = rendered * rate / elapsed;
            sample = end;
            rendered = 0;
            busy = 0;
        }
        if (limit && emulated >= limit) break;
    }
    if (limit) printf("Frames %u, PC %04X, HDV boot %u, block reads %lu, CPU %u%%, FPS %u\n",
        emulated, CPU_regPC, disk_booted, (unsigned long)disk_reads, cpu, fps);
    if (limit && floppy) printf("Disk II nibbles read %lu\n", (unsigned long)disk2_nibbles);
    if (limit && aga) printf("AGA PAL, hardware HUD sprites %u\n", hud_sprite_count);
    if (limit && desktop.scale) printf("Workbench %ux%u, depth %lu, P96 pixel format %u\n",
        WIDTH * desktop.scale, HEIGHT * desktop.scale, GetBitMapAttr(bitmap, BMA_DEPTH), desktop.format);
    if (limit && use_ahi) printf("AHI Direct: %u buffers submitted, %u started, %u dropped\n",
        ahi_submitted, ahi_played, ahi_dropped);
    result = limit && !(floppy ? disk2_nibbles != 0 : disk_booted) ? 5 : 0;
cleanup:
    ahi_close();
    sound_close();
    close_hud_sprites();
    if (window) {
        if (menu_attached) ClearMenuStrip(window);
        if (blank_pointer) ClearPointer(window);
        WaitBlit();
        CloseWindow(window);
    }
    if (play_menu) FreeMenus(play_menu);
    if (play_visual) FreeVisualInfo(play_visual);
    if (play_gadtools) CloseLibrary(GadToolsBase);
    if (blank_pointer) {
        WaitTOF();
        FreeMem(blank_pointer, POINTER_WORDS * sizeof *blank_pointer);
    }
    if (desktop.color_map && desktop.bytes == 1) release_desktop_pens(&desktop);
    free(desktop.previous_pixels);
    free(desktop.buffer);
    if (screen) {
        if (desktop.scale) UnlockPubScreen(NULL, screen);
        else CloseScreen(screen);
    }
    if (KeymapBase) CloseLibrary(KeymapBase);
    if (LowLevelBase) CloseLibrary(LowLevelBase);
    if (P96Base) CloseLibrary(P96Base);
    if (TimerBase) CloseDevice((struct IORequest *)timer);
    if (timer) DeleteIORequest((struct IORequest *)timer);
    if (port) DeleteMsgPort(port);
    machine_close();
    if (result == 20) puts(desktop.scale ? "Could not open the requested window on Workbench. Check the screen size and pixel format." :
                          aga ? "Could not open the native PAL 320x256 screen or timer.device." :
                          "Could not open the 320x240 Picasso96 screen or timer.device.");
    return result;
}
