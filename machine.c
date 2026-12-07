#include "machine.h"
#include "disk2.h"
#include <stdio.h>
#include <string.h>

static uint8_t attributes[2][65536];
uint8_t *iie_attrib = attributes[0];
uint32_t ANTIC_xpos, ANTIC_xpos_limit;
uint8_t ANTIC_wsync_halt, CPU_IRQ, CPU_delayed_nmi, CPU_cim_encountered;
uint32_t CPU_rts_handler;
extern uint8_t CPU_regA, CPU_regX, CPU_regY, CPU_regP, CPU_regS;
extern void CPU_GO_m68k(void), CPU_PutStatus(void);
void ESC_Run(unsigned code) { (void)code; }
int Atari800_Exit(int monitor) { (void)monitor; return 0; }

static uint8_t ram[2][65536], rom[16384], font[4096], peripheral[4096];
static uintptr_t read_pages[2][256];
uintptr_t *iie_read_pages = read_pages[0];
static uintptr_t write_pages[2][256];
uintptr_t *iie_write_pages = write_pages[0];
static FILE *image;
static bool floppy;
static uint16_t blocks;
uint32_t disk_reads;
bool disk_booted;
static bool store80, aux_read, aux_write, altzp, internal, slot3, c8rom;
static bool bank2, lc_read, lc_write, lc_prewrite;
static bool graphics, mixed, page2, hires, col80, alternate, double_res;
static uint8_t key, buttons, paddle[4] = {128,128,128,128}, bus;
static uint32_t paddle_start, clock_base, frames;
static bool speaker, frame_speaker;
static unsigned speaker_count;
static uint16_t speaker_edge[FRAME_CYCLES];
uint8_t pixels[WIDTH * HEIGHT];
bool changed_lines[HEIGHT];
static uint8_t previous[192][80], previous_mode[192];
static bool presented;
static unsigned previous_cpu, previous_fps;
static unsigned mounted_side, previous_side;
static bool previous_disk_activity, previous_led;
static uint32_t hdv_activity_until, led_phase_start;
static uint32_t side_notice_until;

static uint32_t clock_now(void) { return clock_base + ANTIC_xpos; }

/* Each entry contains the host page base minus its guest address.
   The 68k core can therefore use the entire 16-bit guest address as its index. */
static void map_range(unsigned first, unsigned end, uintptr_t read_main,
                      uintptr_t read_aux, uintptr_t write_main, uintptr_t write_aux)
{
    for (unsigned p = first; p < end; ++p) {
        read_pages[0][p] = read_main;
        read_pages[1][p] = read_aux;
        write_pages[0][p] = write_main;
        write_pages[1][p] = write_aux;
    }
}

static void map_ram(unsigned first, unsigned end, unsigned main, unsigned aux)
{
    map_range(first, end, (uintptr_t)ram[main], (uintptr_t)ram[aux],
              (uintptr_t)ram[main], (uintptr_t)ram[aux]);
}

static void remap_video(void)
{
    map_ram(4, 8, store80 && page2, !store80 || page2);
    bool route_hires = store80 && hires;
    map_ram(0x20, 0x40, route_hires && page2, !route_hires || page2);
}

static void remap_slots(void)
{
    for (unsigned p = 0xc0; p < 0xd0; ++p) {
        bool onboard = internal || (p == 0xc3 && !slot3) || (p >= 0xc8 && c8rom);
        uintptr_t code = (uintptr_t)(onboard ? rom : peripheral) - 0xc000;
        map_range(p, p + 1, code, code, 0, 0);
    }
    for (unsigned i = 0; i < 2; ++i)
        memset(attributes[i] + 0xc300, !internal && !slot3 ? 2 : 1, 256);
}

static void remap_language_card(void)
{
    uintptr_t upper = (uintptr_t)ram[altzp];
    uintptr_t lower = upper - (bank2 ? 4096 : 0);
    uintptr_t firmware = (uintptr_t)rom - 0xc000;
    uintptr_t d_read = lc_read ? lower : firmware;
    uintptr_t e_read = lc_read ? upper : firmware;
    uintptr_t d_write = lc_write ? lower : 0;
    uintptr_t e_write = lc_write ? upper : 0;
    map_range(0xd0, 0xe0, d_read, d_read, d_write, d_write);
    map_range(0xe0, 0x100, e_read, e_read, e_write, e_write);
    iie_attrib = attributes[lc_write];
}

static void remap(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        memset(attributes[i] + 0xc000, 1, 0x4000);
        memset(attributes[i] + 0xc000, 2, 256);
        attributes[i][0xcfff] = 2;
    }
    memset(attributes[1] + 0xd000, 0, 0x3000);
    map_ram(0, 0xc0, 0, 1);
    map_ram(0, 2, altzp, altzp);
    remap_video();
    remap_slots();
    remap_language_card();
    iie_read_pages = read_pages[aux_read];
    iie_write_pages = write_pages[aux_write];
}

static const uint8_t *video_row(unsigned bank, unsigned addr)
{
    return ram[bank] + addr;
}

static unsigned switch_io(unsigned addr, bool write)
{
    unsigned s = addr & 255;
    if (floppy && s >= 0xe0 && s <= 0xef)
        return disk2_access(s & 15, write, clock_now());
    if (s < 16) {
        if (!write) return key;
        bool on = s & 1;
        switch (s >> 1) {
            case 0: if (store80 != on) { store80 = on; remap_video(); } return bus;
            case 1: aux_read = on; iie_read_pages = read_pages[on]; return bus;
            case 2: aux_write = on; iie_write_pages = write_pages[on]; return bus;
            case 3: if (internal != on) { internal = on; remap_slots(); } return bus;
            case 4: if (altzp != on) { altzp = on; map_ram(0, 2, on, on); if (lc_read || lc_write) remap_language_card(); } return bus;
            case 5: if (slot3 != on) { slot3 = on; remap_slots(); } return bus;
            case 6: col80 = on; return bus;
            case 7: alternate = on; return bus;
        }
    } else if (s == 0x10) {
        unsigned old = key;
        key &= 127;
        return old;
    } else if (s < 0x20) {
        bool status[] = {bank2, lc_read, aux_read, aux_write, internal, altzp,
                         slot3, store80, ANTIC_xpos < 12480, !graphics,
                         mixed, page2, hires, alternate, col80};
        return (bus & 127) | (status[s - 0x11] ? 128 : 0);
    } else if (s >= 0x30 && s <= 0x3f) {
        speaker = !speaker;
        if (speaker_count < FRAME_CYCLES)
            speaker_edge[speaker_count++] = ANTIC_xpos;
    } else if (s >= 0x50 && s <= 0x57) {
        switch (s >> 1) {
            case 0x28: graphics = !(s & 1); break;
            case 0x29: mixed = s & 1; break;
            case 0x2a: if (page2 != (s & 1)) { page2 = s & 1; if (store80) remap_video(); } break;
            case 0x2b: if (hires != (s & 1)) { hires = s & 1; if (store80) remap_video(); } break;
        }
    } else if (s == 0x5e || s == 0x5f) {
        double_res = !(s & 1);
    } else if (s >= 0x61 && s <= 0x63) {
        return (buttons & (1u << (s - 0x61))) ? 128 : 0;
    } else if (s >= 0x64 && s <= 0x67) {
        return clock_now() - paddle_start < 8u + paddle[s - 0x64] * 11u ? 128 : 0;
    } else if (s >= 0x70 && s < 0x80) {
        paddle_start = clock_now();
    } else if (s >= 0x80 && s < 0x90) {
        bool was_bank2 = bank2, was_read = lc_read, was_write = lc_write;
        bank2 = !(s & 8);
        lc_read = (s & 3) == 0 || (s & 3) == 3;
        if (!(s & 1)) lc_write = false;
        else if (!write && lc_prewrite) lc_write = true;
        lc_prewrite = !write && (s & 1);
        if (bank2 != was_bank2 || lc_read != was_read || lc_write != was_write) remap_language_card();
    }
    return bus;
}

unsigned iie_read(unsigned address)
{
    unsigned a = address & 65535;
    if ((a >> 8) == 0xc0) return switch_io(a, false);
    uint8_t value = *(uint8_t *)(iie_read_pages[a >> 8] + a);
    if ((a >> 8) == 0xc3 && !slot3 && !c8rom) { c8rom = true; remap_slots(); }
    if (a == 0xcfff && c8rom) { c8rom = false; remap_slots(); }
    return bus = value;
}

void iie_write(unsigned address, unsigned value)
{
    unsigned a = address & 65535, p = a >> 8;
    bus = value;
    if (p == 0xc0) { switch_io(a, true); return; }
    if (a == 0xcfff && c8rom) { c8rom = false; remap_slots(); }
    if (iie_write_pages[p]) *(uint8_t *)(iie_write_pages[p] + a) = value;
}

static void push(unsigned value) { iie_write(0x100 | CPU_regS--, value); }
static unsigned pop(void) { return iie_read(0x100 | ++CPU_regS); }
static unsigned fetch(void) { return iie_read(CPU_regPC++); }
static unsigned word(void) { unsigned low = fetch(); return low | (fetch() << 8); }
static unsigned zp_word(unsigned a)
{
    return iie_read(a & 255) | (iie_read((a + 1) & 255) << 8);
}
static void nz(unsigned value)
{
    CPU_regP = (CPU_regP & 0x7d) | (value & 128) | ((value & 255) == 0 ? 2 : 0);
}

static bool read_block(unsigned block, unsigned address)
{
    uint8_t data[512];
    if (block >= blocks || fseek(image, (long)block * 512, SEEK_SET) ||
        fread(data, 1, sizeof data, image) != sizeof data) return false;
    for (unsigned i = 0; i < sizeof data; ++i) iie_write(address + i, data[i]);
    ++disk_reads;
    hdv_activity_until = frames + 24;
    return true;
}

static void disk_service(void)
{
    if (CPU_regPC == 0xc709) {
        if (read_block(0, 0x800)) {
            disk_booted = true;
            CPU_regX = 0x70;
            iie_write(0x2b, 0x70);
            CPU_regPC = 0x801;
        }
        return;
    }
    unsigned cmd = iie_read(0x42), unit = iie_read(0x43), error;
    unsigned address = zp_word(0x44), block = zp_word(0x46);
    if ((unit & 0xf0) != 0x70) error = 0x28;
    else if (!cmd) { CPU_regX = blocks; CPU_regY = blocks >> 8; error = 0; }
    else if (cmd == 1) error = read_block(block, address) ? 0 : 0x27;
    else error = cmd <= 3 ? 0x2b : 0x27;
    CPU_regA = error;
    CPU_regP = (CPU_regP & 0xfe) | (error != 0);
}

static void arithmetic(unsigned operand, bool subtract)
{
    unsigned a = CPU_regA, carry = CPU_regP & 1;
    unsigned binary = subtract ? a - operand - (1 - carry) : a + operand + carry;
    unsigned result = binary;
    bool overflow = ((a ^ binary) & (subtract ? a ^ operand : ~(a ^ operand)) & 128) != 0;
    bool out = binary < 256;
    if (subtract) {
        if ((a & 15) < (operand & 15) + 1 - carry) result -= 6;
        if (!out) result -= 0x60;
    } else {
        if ((a & 15) + (operand & 15) + carry > 9) result += 6;
        if (result > 0x99) result += 0x60;
        out = result > 255;
    }
    CPU_regA = result;
    CPU_regP = (CPU_regP & 0xbe) | (overflow ? 64 : 0) | out;
    nz(result);
}

/* The common NMOS opcodes still execute in the Atari800 assembly core. */
void iie_c02(unsigned op)
{
    unsigned addr, value, cycles = 2;
    if ((op & 0x1f) == 0x12) {
        addr = zp_word(fetch());
        value = op == 0x92 ? 0 : iie_read(addr);
        cycles = 5;
        switch (op >> 5) {
            case 0: CPU_regA |= value; nz(CPU_regA); break;
            case 1: CPU_regA &= value; nz(CPU_regA); break;
            case 2: CPU_regA ^= value; nz(CPU_regA); break;
            case 3:
            case 7:
                if (CPU_regP & 8) { arithmetic(value, op == 0xf2); ++cycles; }
                else {
                    unsigned a = CPU_regA, b = op == 0xf2 ? value ^ 255 : value;
                    unsigned sum = a + b + (CPU_regP & 1);
                    CPU_regP = (CPU_regP & 0xbe) | (sum >> 8) |
                        (((~(a ^ b) & (a ^ sum)) & 128) ? 64 : 0);
                    CPU_regA = sum; nz(sum);
                }
                break;
            case 4: iie_write(addr, CPU_regA); break;
            case 5: CPU_regA = value; nz(value); break;
            case 6: CPU_regP = (CPU_regP & 0xfe) | (CPU_regA >= value);
                    nz(CPU_regA - value); break;
        }
    } else switch (op) {
        case 0x00:
            ++CPU_regPC;
            push(CPU_regPC >> 8); push(CPU_regPC); push(CPU_regP | 0x30);
            CPU_regP = (CPU_regP & 0xf7) | 4;
            CPU_regPC = iie_read(0xfffe) | (iie_read(0xffff) << 8);
            cycles = 7; break;
        case 0x02:
            if (CPU_regPC == 0xc709 || CPU_regPC == 0xc721) disk_service();
            else fetch();
            break;
        case 0x04: case 0x0c: case 0x14: case 0x1c:
            addr = op & 8 ? word() : fetch();
            value = iie_read(addr);
            CPU_regP = (CPU_regP & 0xfd) | ((CPU_regA & value) ? 0 : 2);
            iie_write(addr, op & 0x10 ? value & ~CPU_regA : value | CPU_regA);
            cycles = op & 8 ? 6 : 5; break;
        case 0x1a: nz(++CPU_regA); break;
        case 0x3a: nz(--CPU_regA); break;
        case 0x34: case 0x3c: case 0x89:
            value = op == 0x89 ? fetch() : iie_read(op == 0x34 ?
                (fetch() + CPU_regX) & 255 : word() + CPU_regX);
            CPU_regP = (CPU_regP & 0xfd) | ((CPU_regA & value) ? 0 : 2);
            if (op != 0x89) CPU_regP = (CPU_regP & 0x3f) | (value & 0xc0);
            cycles = op == 0x89 ? 2 : 4; break;
        case 0x5a: push(CPU_regY); cycles = 3; break;
        case 0x7a: CPU_regY = pop(); nz(CPU_regY); cycles = 4; break;
        case 0xda: push(CPU_regX); cycles = 3; break;
        case 0xfa: CPU_regX = pop(); nz(CPU_regX); cycles = 4; break;
        case 0x64: case 0x74: case 0x9c: case 0x9e:
            addr = op < 0x80 ? fetch() : word();
            if (op == 0x74) addr = (addr + CPU_regX) & 255;
            if (op == 0x9e) addr += CPU_regX;
            iie_write(addr, 0);
            cycles = op == 0x64 ? 3 : op == 0x9e ? 5 : 4; break;
        case 0x7c:
            addr = (word() + CPU_regX) & 65535;
            CPU_regPC = iie_read(addr) | (iie_read(addr + 1) << 8);
            cycles = 6; break;
        case 0x80:
            value = fetch();
            addr = (uint16_t)(CPU_regPC + (int8_t)value);
            cycles = 3 + ((addr ^ CPU_regPC) > 255);
            CPU_regPC = addr; break;
        case 0x1e: case 0x3e: case 0x5e: case 0x7e: case 0xde: case 0xfe:
            addr = word() + CPU_regX; value = iie_read(addr); cycles = 6;
            if (op >= 0xde) value += op == 0xde ? -1 : 1;
            else {
                unsigned carry = CPU_regP & 1;
                CPU_regP = (CPU_regP & 0xfe) | ((op & 0x40) ? value & 1 : value >> 7);
                if (op & 0x40) value = (value >> 1) | (op == 0x7e ? carry << 7 : 0);
                else value = (value << 1) | (op == 0x3e ? carry : 0);
            }
            iie_write(addr, value); nz(value); break;
        default:
            if ((op & 0xe0) == 0x60 || (op & 0xe0) == 0xe0) {
                switch (op & 0x1f) {
                    case 1: addr = zp_word(fetch() + CPU_regX); cycles = 6; break;
                    case 5: addr = fetch(); cycles = 3; break;
                    case 9: addr = CPU_regPC++; break;
                    case 13: addr = word(); cycles = 4; break;
                    case 17: addr = zp_word(fetch()); cycles = 5 + ((addr & 255) + CPU_regY > 255);
                             addr += CPU_regY; break;
                    case 21: addr = (fetch() + CPU_regX) & 255; cycles = 4; break;
                    case 25: case 29: {
                        unsigned index = (op & 0x1f) == 25 ? CPU_regY : CPU_regX;
                        addr = word(); cycles = 4 + ((addr & 255) + index > 255);
                        addr += index; break;
                    }
                    default: goto unused;
                }
                arithmetic(iie_read(addr), op >= 0xe0); ++cycles; break;
            }
        unused:
            switch (op) {
                case 0x22: case 0x42: case 0x62: case 0x82: case 0xc2: case 0xe2:
                case 0x44: case 0x54: case 0xd4: case 0xf4: fetch(); break;
                case 0x5c: case 0xdc: case 0xfc: word(); cycles = op == 0x5c ? 8 : 4; break;
                default: cycles = 1; break;
            }
            break;
    }
    ANTIC_xpos += cycles;
}

bool machine_open(const char *rom_path, const char *font_path, const char *disk_path,
                  bool nib, const char *disk2_rom, const char *second_side)
{
    FILE *file = fopen(rom_path, "rb");
    if (!file) return false;
    long length = fseek(file, 0, SEEK_END) ? 0 : ftell(file);
    bool ok = (length == 16384 || length == 32768) &&
        !fseek(file, length - 16384, SEEK_SET) && fread(rom, 1, sizeof rom, file) == sizeof rom;
    fclose(file);
    if (!ok) return false;
    if (font_path) {
        file = fopen(font_path, "rb");
        if (!file) return false;
        ok = fread(font, 1, sizeof font, file) == sizeof font;
        fclose(file);
        if (!ok) return false;
    } else {
#ifdef IIE_EMBEDDED_FONT
        extern const unsigned char iie_character_rom[sizeof font];
        memcpy(font, iie_character_rom, sizeof font);
#else
        return false;
#endif
    }
    memset(peripheral, 0xff, sizeof peripheral);
    if (nib) {
        floppy = disk2_open(disk_path, second_side, disk2_rom, peripheral + 0x600);
        return floppy;
    }
    image = fopen(disk_path, "rb");
    if (!image) return false;
    length = fseek(image, 0, SEEK_END) ? 0 : ftell(image);
    if (length < 1024 || length % 512 || length / 512 > 65535) {
        machine_close(); return false;
    }
    blocks = length / 512;
    uint8_t *slot = peripheral + 0x700;
    const uint8_t boot[] = {0xa9,0x20,0xa9,0x00,0xa9,0x03,0xa9,0x3c,0x02,0x60};
    memcpy(slot, boot, sizeof boot);
    slot[0x20] = 0x02; slot[0x21] = 0x60;
    slot[0xfc] = blocks; slot[0xfd] = blocks >> 8;
    slot[0xfe] = 0x53; slot[0xff] = 0x20;
    return true;
}

void machine_close(void)
{
    if (image) { fclose(image); image = NULL; }
    if (floppy) { disk2_close(); floppy = false; }
}

unsigned machine_swap_disk(void)
{
    unsigned side = floppy ? disk2_swap(clock_now()) : 0;
    if (side) {
        mounted_side = side;
        side_notice_until = frames + 120;
    }
    return side;
}

void machine_reset(void)
{
    store80 = aux_read = aux_write = altzp = internal = slot3 = c8rom = false;
    lc_read = lc_write = lc_prewrite = false; bank2 = true;
    graphics = mixed = page2 = hires = col80 = alternate = double_res = false;
    key = 0; CPU_regP = 0x24; CPU_regS = 0xfd;
    if (floppy) disk2_reset();
    remap();
    CPU_regPC = iie_read(0xfffc) | (iie_read(0xfffd) << 8);
    CPU_PutStatus();
}

void machine_run(void)
{
    frame_speaker = speaker;
    speaker_count = 0;
    ANTIC_xpos_limit = FRAME_CYCLES;
    CPU_GO_m68k();
    ANTIC_xpos -= FRAME_CYCLES;
    clock_base += FRAME_CYCLES;
    ++frames;
}

void machine_key(unsigned character) { key = character | 128; }
void machine_buttons(unsigned state) { buttons = state; }
void machine_paddle(unsigned index, unsigned value) { if (index < 4) paddle[index] = value; }

void machine_audio(uint8_t *samples, unsigned count)
{
    unsigned edge = 0;
    bool level = frame_speaker;
    unsigned sample_start = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (edge == speaker_count) {
            memset(samples + i, level ? 48 : (uint8_t)-48, count - i);
            return;
        }
        unsigned start = sample_start, end = (i + 1) * FRAME_CYCLES / count;
        if (speaker_edge[edge] >= end) {
            samples[i] = level ? 48 : (uint8_t)-48;
            sample_start = end;
            continue;
        }
        int area = 0;
        while (edge < speaker_count && speaker_edge[edge] < end) {
            unsigned next = speaker_edge[edge++];
            if (next > start) area += level ? (int)(next - start) : -(int)(next - start);
            if (next > start) start = next;
            level = !level;
        }
        area += level ? (int)(end - start) : -(int)(end - start);
        samples[i] = (uint8_t)(area * 48 / (int)(end - sample_start));
        sample_start = end;
    }
}

static unsigned glyph(unsigned character, unsigned row, bool hud)
{
    bool flash = character >= 0x40 && character < 0x80 && !alternate;
    unsigned index = flash ? character | 0x80 : character;
    unsigned bits = font[index * 8 + row];
    if (hud || character >= 128 || (flash && !(frames / 16 & 1))) bits ^= 127;
    return bits;
}

static void render_text(uint8_t *line, unsigned y, const uint8_t *main, const uint8_t *aux)
{
    for (unsigned column = 0; column < 40; ++column) {
        unsigned bits = glyph(main[column], y & 7, false);
        if (aux) bits = (bits << 7) | (glyph(aux[column], y & 7, false) & 127);
        for (unsigned k = 0; k < 7; ++k)
            *line++ = (bits >> (aux ? k * 2 : k)) & (aux ? 3 : 1) ? 15 : 0;
    }
}

static uint8_t hgr_pixels[2][256][7];

static unsigned hgr_color(unsigned dots, unsigned phase, unsigned parity, bool same_phase)
{
    static const uint8_t artifact[2][2] = {{3,12},{6,9}};
    if (dots & 2) return dots & 5 ? 15 : artifact[phase][parity];
    return dots == 5 && same_phase ? artifact[phase][parity ^ 1] : 0;
}

static void render_hgr(uint8_t *line, const uint8_t *main)
{
    static bool ready;
    if (!ready) {
        for (unsigned parity = 0; parity < 2; ++parity)
            for (unsigned byte = 0; byte < 256; ++byte)
                for (unsigned bit = 1; bit < 6; ++bit)
                    hgr_pixels[parity][byte][bit] = hgr_color(
                        (byte >> (bit - 1)) & 7, byte >> 7, (parity + bit) & 1, true);
        ready = true;
    }

    unsigned prev = 0, byte = main[0];
    for (unsigned column = 0; column < 40; ++column) {
        unsigned next = column == 39 ? 0 : main[column + 1];
        unsigned parity = column & 1;
        const uint8_t *interior = hgr_pixels[parity][byte];
        line[0] = hgr_color(((byte & 3) << 1) | ((prev >> 6) & 1),
                            byte >> 7, parity, (prev ^ byte) < 128);
        memcpy(line + 1, interior + 1, 5);
        line[6] = hgr_color(((next & 1) << 2) | ((byte >> 5) & 3),
                            byte >> 7, parity, (next ^ byte) < 128);
        line += 7;
        prev = byte;
        byte = next;
    }
}

static void render_hires(uint8_t *line, const uint8_t *main, const uint8_t *aux)
{
    if (aux) {
        /* DHGR packs a 560-dot scanline in alternating seven-dot aux/main bytes.
           Four successive dots select a color. Preserve phase across byte pairs. */
        for (unsigned column = 0; column < 40; column += 2) {
            uint32_t dots = (aux[column] & 127u) | ((main[column] & 127u) << 7) |
                ((aux[column + 1] & 127u) << 14) | ((main[column + 1] & 127u) << 21);
            for (unsigned group = 0; group < 7; ++group, dots >>= 4) {
                uint8_t color = dots & 15;
                *line++ = color;
                *line++ = color;
            }
        }
        return;
    }
    render_hgr(line, main);
}

static void draw_hud_text(const char *text, unsigned x)
{
    for (unsigned r = 0; r < 8; ++r)
        for (unsigned i = 0; text[i]; ++i) {
            unsigned b = glyph((unsigned char)text[i] | 128, r, true);
            for (unsigned k = 0; k < 7; ++k)
                pixels[(r + 4) * WIDTH + x + i * 7 + k] = (b >> k) & 1 ? 15 : 0;
        }
}

void machine_render(unsigned cpu, unsigned fps, bool hud)
{
    bool second = page2 && !store80;
    memset(changed_lines, !presented, sizeof changed_lines);
    for (unsigned y = 0; y < 192; ++y) {
        unsigned row = y >> 3;
        unsigned offset = (row & 7) * 128 + (row >> 3) * 40;
        bool text = !graphics || (mixed && y >= 160);
        bool high = !text && hires;
        bool dual = col80 && (text || double_res);
        unsigned address = high ? (second ? 0x4000 : 0x2000) + (y & 7) * 1024 + offset :
                                  (second ? 0x800 : 0x400) + offset;
        const uint8_t *main = video_row(0, address);
        const uint8_t *aux = dual ? video_row(1, address) : NULL;
        unsigned mode = (text ? 1 : high ? 2 : 3) | (dual ? 4 : 0) |
                        (text && alternate ? 8 : 0) | (text && (frames / 16 & 1) ? 16 : 0);
        if (presented && previous_mode[y] == mode && !memcmp(previous[y], main, 40) &&
            (!aux || !memcmp(previous[y] + 40, aux, 40))) continue;
        previous_mode[y] = mode;
        memcpy(previous[y], main, 40);
        if (aux) memcpy(previous[y] + 40, aux, 40);
        changed_lines[y + 24] = true;
        uint8_t *line = pixels + (24 + y) * WIDTH + 20;
        if (text) render_text(line, y, main, aux);
        else if (high) render_hires(line, main, aux);
        else {
            for (unsigned column = 0; column < 40; ++column) {
                unsigned v = main[column] >> (y & 4) & 15;
                if (!aux) memset(line + column * 7, v, 7);
                else {
                    memset(line + column * 7, (aux[column] >> (y & 4)) & 15, 4);
                    memset(line + column * 7 + 4, v, 3);
                }
            }
        }
    }
    unsigned notice = mounted_side && (int32_t)(side_notice_until - frames) > 0 ? mounted_side : 0;
    bool disk_active = floppy ? disk2_motor_on(clock_now()) :
        (disk_reads && (int32_t)(hdv_activity_until - frames) > 0);
    if (disk_active && !previous_disk_activity) led_phase_start = frames;
    bool led = disk_active && !((frames - led_phase_start) & 4);
    if (notice != previous_side || (hud && (!presented || cpu != previous_cpu ||
                                            fps != previous_fps || led != previous_led))) {
        memset(changed_lines + 4, true, 9);
        memset(pixels + 4 * WIDTH, 0, 9 * WIDTH);
        if (hud) {
            char label[22];
            snprintf(label, sizeof label, "CPU%3u%% %2uFPS", cpu, fps);
            unsigned x = WIDTH - strlen(label) * 7 - 5;
            draw_hud_text(label, x);
            for (int dy = -4; dy <= 4; ++dy)
                for (int dx = -4; dx <= 4; ++dx)
                    if (dx * dx + dy * dy <= 17)
                        pixels[(8 + dy) * WIDTH + 9 + dx] = led ? LED_BRIGHT_PEN : LED_DIM_PEN;
        }
        if (notice) draw_hud_text(notice == 1 ? "SIDE A" : "SIDE B", 20);
    }
    previous_cpu = cpu;
    previous_fps = fps;
    previous_side = notice;
    previous_disk_activity = disk_active;
    previous_led = led;
    presented = true;
}
