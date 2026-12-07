#include <stdbool.h>
#include <stdint.h>

bool disk2_open(const char *side_a, const char *side_b, const char *rom_path, uint8_t *firmware);
void disk2_close(void);
void disk2_reset(void);
bool disk2_motor_on(uint32_t now);
unsigned disk2_swap(uint32_t now);
uint8_t disk2_access(unsigned reg, bool write, uint32_t now);
extern uint32_t disk2_nibbles;
