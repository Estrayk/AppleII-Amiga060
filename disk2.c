#include "disk2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TRACKS = 35, TRACK_BYTES = 6656, IMAGE_BYTES = TRACKS * TRACK_BYTES,
       NIBBLE_CYCLES = 32, MOTOR_COAST = 1023000 };

static uint8_t *sides[2];
static unsigned side, half_track, phase, magnets, position;
static uint32_t last_byte, motor_stop;
static uint8_t latch;
static bool motor, coasting, second_drive, q6, q7;
uint32_t disk2_nibbles;

static bool load_exact(const char *path, uint8_t *bytes, unsigned size)
{
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool ok = fread(bytes, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return ok;
}

bool disk2_open(const char *side_a, const char *side_b, const char *rom_path, uint8_t *firmware)
{
    if (rom_path) {
        if (!load_exact(rom_path, firmware, 256)) return false;
    } else {
#ifdef IIE_EMBEDDED_DISK2
        extern const unsigned char iie_disk2_rom[256];
        memcpy(firmware, iie_disk2_rom, sizeof iie_disk2_rom);
#else
        return false;
#endif
    }
    const char *paths[] = {side_a, side_b};
    for (unsigned i = 0; i < 2 && paths[i]; ++i) {
        sides[i] = malloc(IMAGE_BYTES);
        if (!sides[i] || !load_exact(paths[i], sides[i], IMAGE_BYTES)) {
            disk2_close();
            return false;
        }
    }
    side = half_track = phase = position = disk2_nibbles = 0;
    disk2_reset();
    return true;
}

void disk2_close(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        free(sides[i]);
        sides[i] = NULL;
    }
}

void disk2_reset(void)
{
    motor = coasting = second_drive = q6 = q7 = false;
    magnets = 0;
    latch = 0;
}

bool disk2_motor_on(uint32_t now)
{
    return motor && (!coasting || (int32_t)(now - motor_stop) < 0);
}

static void advance(uint32_t now)
{
    if (!motor) return;
    uint32_t until = now;
    bool stopped = coasting && (int32_t)(now - motor_stop) >= 0;
    if (stopped) until = motor_stop;
    unsigned steps = (until - last_byte) / NIBBLE_CYCLES;
    if (steps) {
        last_byte += steps * NIBBLE_CYCLES;
        position += steps;
        if (position >= TRACK_BYTES) position %= TRACK_BYTES;
        unsigned track = (half_track + 1) / 2;
        latch = sides[side][track * TRACK_BYTES + position];
    }
    if (stopped) {
        motor = coasting = false;
        latch = 0;
    }
}

unsigned disk2_swap(uint32_t now)
{
    if (!sides[1]) return 0;
    advance(now);
    side ^= 1;
    latch = 0;
    return side + 1;
}

static void set_phase(unsigned reg)
{
    unsigned next = reg >> 1;
    unsigned bit = 1u << next;
    if (!(reg & 1)) {
        magnets &= ~bit;
        return;
    }
    if (!(magnets & bit) && !second_drive) {
        unsigned motion = (next - phase) & 3;
        if (motion == 1 && half_track < (TRACKS - 1) * 2) ++half_track;
        if (motion == 3 && half_track) --half_track;
        phase = next;
    }
    magnets |= bit;
}

uint8_t disk2_access(unsigned reg, bool write, uint32_t now)
{
    advance(now);
    if (reg < 8) set_phase(reg);
    else switch (reg) {
        case 8: if (motor && !coasting) { coasting = true; motor_stop = now + MOTOR_COAST; } break;
        case 9:
            if (!motor) { last_byte = now; latch = 0; }
            motor = true;
            coasting = false;
            break;
        case 10: second_drive = false; break;
        case 11: second_drive = true; break;
        case 12: q6 = false; break;
        case 13: q6 = true; break;
        case 14: q7 = false; break;
        case 15: q7 = true; break;
    }
    if (write || q7) return 0;
    if (q6) return 0x80; /* Both images are write protected. */
    if (!motor || second_drive || (reg & 1)) return 0;
    uint8_t data = latch;
    latch = 0;
    if (data & 0x80) ++disk2_nibbles;
    return data;
}
