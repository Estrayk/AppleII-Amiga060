#include <stdbool.h>
#include <stdint.h>

enum { WIDTH = 320, HEIGHT = 240, FRAME_CYCLES = 17030 };
enum { LED_DIM_PEN = 16, LED_BRIGHT_PEN };
extern uint8_t pixels[WIDTH * HEIGHT];
extern bool changed_lines[HEIGHT];
extern uint32_t ANTIC_xpos;
extern uint16_t CPU_regPC;
extern uint32_t disk_reads;
extern bool disk_booted;

bool machine_open(const char *rom, const char *character_rom, const char *disk,
                  bool nib, const char *disk2_rom, const char *second_side);
unsigned machine_swap_disk(void);
void machine_close(void);
void machine_reset(void);
void machine_run(void);
void machine_render(unsigned cpu, unsigned fps, bool hud);
void machine_key(unsigned character);
void machine_buttons(unsigned buttons);
void machine_paddle(unsigned index, unsigned value);
void machine_audio(uint8_t *samples, unsigned count);
