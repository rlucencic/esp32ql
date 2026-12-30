/*
 * The 68008's memory: 20 address lines (1 MB, wrapping above it), an 8-bit
 * data bus.
 *
 *   $00000-$0BFFF  system ROM (48 KB)
 *   $0C000-$0FFFF  ROM cartridge port (empty here)
 *   $10000-$17FFF  the Trump Card's ROM (32 KB)
 *   $18000-$1BFFF  on-board I/O: ZX8302, ZX8301's MODE register (io.c)
 *   $1C000-$1C003  the Trump Card's WD1772 (flp.c)
 *   $1E000         its drive latch (write only)
 *   $20000-$3FFFF  RAM (128 KB; the screen at $20000, the second at $28000)
 *   $40000-$BFFFF  expansion RAM (640 KB machines)
 *   $C0000-$C7FFF  the Trump Card's ROM again, after a read of $0C000-$0FFFF
 *                  and until one of $10000-$17FFF (as MAME's trumpcard.cpp
 *                  has it): QDOS looks for expansion ROMs at $C0000, the
 *                  card's code then runs at $10000
 *
 * Everything else reads as nothing and ignores writes. Memory is kept in
 * the 68008's byte order.
 *
 * Time: Musashi counts the 68000's clocks, a bus cycle of 4 for each word;
 * the 68008 moves a word as two byte cycles, so a word access costs 4
 * clocks more and a long one 8 (taken from Musashi's remaining cycles: the
 * instruction lasts longer).
 *
 * The ZX8301's contention (docs/ql-hardware.md 2.5): it owns the on-board
 * RAM's bus ($20000-$3FFFF, all of it, not only the screen) and reads the
 * screen in chunks of 12 CPU clocks, 40 a line; in a chunk it reads in, the
 * CPU gets one byte access, in a free one three. So a byte access to that
 * RAM in a busy chunk costs 12 clocks instead of 4 (RAM-bound code gets 56
 * accesses a picture line of 120: Nasta's figure). Busy: 32 chunks of a
 * picture line, 8 of the others (the refresh: MiSTer's and sQLux's model,
 * timed on a QL; Nasta has 32 there too). Where the CPU is in the line:
 * the instruction's start plus the waits already charged in it (Musashi
 * charges an instruction's clocks after it). ROM, the I/O and expansion
 * RAM run at full speed.
 */
#include <stdio.h>
#include <string.h>
#include "m68k.h"
#include "ql_internal.h"

extern int m68ki_remaining_cycles;
extern int m68ki_initial_cycles;

#define BYTE_CYCLE      4
#define WAIT(n)         (m68ki_remaining_cycles -= (n))

#define TRUMP_ROM       0x10000
#define TRUMP_MIRROR    0xC0000
#define QUBIDE_BASE     0x0C000

/* ---- QubIDE ATA/IDE hard disk controller ($0C000 ROM, $0FF00-$0FFFF regs) ---- */

static struct {
    FILE *file;
    char path[256];
    bool read_only;
    uint32_t total_sectors;
    uint16_t cyls;
    uint8_t heads, spt;
    uint8_t err, feat, scount, snum, clow, chigh, dev_head, status;
    uint16_t data_latch;
    uint8_t buf[512];
    int pos, len;
    int mode;                   /* 0=idle, 1=read_data, 2=write_data */
    uint32_t cur_lba, rem_sectors;
} s_hd;

static void hd_reset(void)
{
    s_hd.err = 0x01;
    s_hd.scount = 1;
    s_hd.snum = 1;
    s_hd.clow = 0;
    s_hd.chigh = 0;
    s_hd.dev_head = 0;
    s_hd.status = s_hd.file ? 0x50 : 0x00;  /* DRDY | DSC */
    s_hd.pos = s_hd.len = 0;
    s_hd.mode = 0;
    s_hd.rem_sectors = 0;
}

bool ql_hd_insert(const char *path)
{
    if (!path || strlen(path) >= sizeof(s_hd.path)) {
        return false;
    }
    FILE *f = fopen(path, "r+b");
    bool ro = f == NULL;
    if (ro) {
        f = fopen(path, "rb");
    }
    if (!f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 512) {
        fclose(f);
        return false;
    }
    ql_hd_eject();
    s_hd.file = f;
    s_hd.read_only = ro;
    s_hd.total_sectors = (uint32_t)(sz / 512);
    s_hd.heads = 16;
    s_hd.spt = 63;
    uint32_t cyls = s_hd.total_sectors / (16u * 63u);
    if (cyls < 1) cyls = 1;
    if (cyls > 16383) cyls = 16383;
    s_hd.cyls = (uint16_t)cyls;
    snprintf(s_hd.path, sizeof(s_hd.path), "%s", path);
    hd_reset();
    return true;
}

void ql_hd_eject(void)
{
    if (s_hd.file) {
        fclose(s_hd.file);
        s_hd.file = NULL;
    }
    s_hd.path[0] = 0;
    s_hd.total_sectors = 0;
    s_hd.read_only = false;
    hd_reset();
}

const char *ql_hd_path(void)
{
    return s_hd.file ? s_hd.path : NULL;
}

bool ql_hd_write_protected(void)
{
    return !s_hd.file || s_hd.read_only;
}

bool ql_hd_create(const char *path, uint32_t bytes)
{
    if (bytes < 512 || (bytes % 512) != 0) {
        return false;
    }
    FILE *f = fopen(path, "wbx");
    if (!f) {
        return false;
    }
    static const uint8_t zero[512];
    bool ok = true;
    for (uint32_t i = 0; ok && i < bytes / 512; i++) {
        ok = fwrite(zero, 512, 1, f) == 1;
    }
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        remove(path);
    }
    return ok;
}

static uint32_t hd_lba(void)
{
    if (s_hd.dev_head & 0x40) {
        return (uint32_t)s_hd.snum | ((uint32_t)s_hd.clow << 8) |
               ((uint32_t)s_hd.chigh << 16) | ((uint32_t)(s_hd.dev_head & 0x0F) << 24);
    }
    uint32_t cyl = (uint32_t)s_hd.clow | ((uint32_t)s_hd.chigh << 8);
    uint32_t head = s_hd.dev_head & 0x0F;
    uint32_t sec = s_hd.snum ? (uint32_t)(s_hd.snum - 1) : 0;
    return (cyl * s_hd.heads + head) * s_hd.spt + sec;
}

static void hd_put_id_word(int w, uint16_t v)
{
    s_hd.buf[w * 2] = (uint8_t)(v & 0xFF);
    s_hd.buf[w * 2 + 1] = (uint8_t)(v >> 8);
}

static void hd_put_id_str(int w, int words, const char *s)
{
    size_t n = strlen(s);
    for (int i = 0; i < words; i++) {
        uint8_t a = (size_t)(i * 2) < n ? (uint8_t)s[i * 2] : ' ';
        uint8_t b = (size_t)(i * 2 + 1) < n ? (uint8_t)s[i * 2 + 1] : ' ';
        hd_put_id_word(w + i, (uint16_t)((a << 8) | b));
    }
}

static bool hd_read_next_sector(void)
{
    if (!s_hd.file || s_hd.cur_lba >= s_hd.total_sectors) {
        s_hd.err = 0x10;        /* IDNF */
        s_hd.status = 0x51;     /* DRDY | DSC | ERR */
        s_hd.mode = 0;
        return false;
    }
    if (fseek(s_hd.file, (long)s_hd.cur_lba * 512L, SEEK_SET) != 0 ||
        fread(s_hd.buf, 1, 512, s_hd.file) != 512) {
        s_hd.err = 0x40;
        s_hd.status = 0x51;
        s_hd.mode = 0;
        return false;
    }
    s_hd.pos = 0;
    s_hd.len = 512;
    s_hd.status = 0x58;         /* DRDY | DSC | DRQ */
    return true;
}

static void hd_command(uint8_t cmd)
{
    if (!s_hd.file || (s_hd.dev_head & 0x10)) {     /* only master drive 0 */
        s_hd.err = 0x04;
        s_hd.status = 0x51;
        return;
    }
    s_hd.err = 0;
    s_hd.mode = 0;
    switch (cmd) {
    case 0xEC:                  /* IDENTIFY DEVICE */
        memset(s_hd.buf, 0, 512);
        hd_put_id_word(0, 0x0040);
        hd_put_id_word(1, s_hd.cyls);
        hd_put_id_word(3, s_hd.heads);
        hd_put_id_word(6, s_hd.spt);
        hd_put_id_str(10, 10, "QL0001");
        hd_put_id_str(23, 4, "1.0");
        hd_put_id_str(27, 20, "esp32ql QubIDE HDD");
        hd_put_id_word(49, 0x0200);                 /* LBA supported */
        hd_put_id_word(54, s_hd.cyls);
        hd_put_id_word(55, s_hd.heads);
        hd_put_id_word(56, s_hd.spt);
        hd_put_id_word(57, (uint16_t)(s_hd.total_sectors & 0xFFFF));
        hd_put_id_word(58, (uint16_t)(s_hd.total_sectors >> 16));
        hd_put_id_word(60, (uint16_t)(s_hd.total_sectors & 0xFFFF));
        hd_put_id_word(61, (uint16_t)(s_hd.total_sectors >> 16));
        s_hd.pos = 0;
        s_hd.len = 512;
        s_hd.rem_sectors = 1;
        s_hd.mode = 1;
        s_hd.status = 0x58;     /* DRDY | DSC | DRQ */
        break;
    case 0x20: case 0x21:       /* READ SECTORS */
        s_hd.cur_lba = hd_lba();
        s_hd.rem_sectors = s_hd.scount ? s_hd.scount : 256;
        s_hd.mode = 1;
        hd_read_next_sector();
        break;
    case 0x30: case 0x31:       /* WRITE SECTORS */
        if (s_hd.read_only) {
            s_hd.err = 0x04;
            s_hd.status = 0x51;
            break;
        }
        s_hd.cur_lba = hd_lba();
        s_hd.rem_sectors = s_hd.scount ? s_hd.scount : 256;
        s_hd.pos = 0;
        s_hd.len = 512;
        s_hd.mode = 2;
        s_hd.status = 0x58;     /* DRDY | DSC | DRQ */
        break;
    case 0x91:                  /* INITIALIZE DEVICE PARAMETERS */
        s_hd.heads = (uint8_t)((s_hd.dev_head & 0x0F) + 1);
        s_hd.spt = s_hd.scount ? s_hd.scount : 63;
        s_hd.status = 0x50;
        break;
    case 0x10: case 0x40: case 0x70: case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xEF:
        s_hd.status = 0x50;     /* DRDY | DSC */
        break;
    default:
        s_hd.err = 0x04;        /* ABRT */
        s_hd.status = 0x51;
        break;
    }
}

static uint16_t hd_read_data16(void)
{
    if (s_hd.mode != 1 || s_hd.pos + 2 > s_hd.len) {
        return 0;
    }
    uint16_t w = (uint16_t)s_hd.buf[s_hd.pos] | ((uint16_t)s_hd.buf[s_hd.pos + 1] << 8);
    s_hd.pos += 2;
    if (s_hd.pos >= s_hd.len) {
        s_hd.cur_lba++;
        if (--s_hd.rem_sectors > 0) {
            hd_read_next_sector();
        } else {
            s_hd.mode = 0;
            s_hd.status = 0x50;
        }
    }
    return w;
}

static void hd_write_data16(uint16_t w)
{
    if (s_hd.mode != 2 || s_hd.pos + 2 > s_hd.len) {
        return;
    }
    s_hd.buf[s_hd.pos] = (uint8_t)(w & 0xFF);
    s_hd.buf[s_hd.pos + 1] = (uint8_t)(w >> 8);
    s_hd.pos += 2;
    if (s_hd.pos >= s_hd.len) {
        if (s_hd.file && !s_hd.read_only && s_hd.cur_lba < s_hd.total_sectors &&
            fseek(s_hd.file, (long)s_hd.cur_lba * 512L, SEEK_SET) == 0 &&
            fwrite(s_hd.buf, 1, 512, s_hd.file) == 512) {
            fflush(s_hd.file);
            s_hd.cur_lba++;
            if (--s_hd.rem_sectors > 0) {
                s_hd.pos = 0;
                s_hd.status = 0x58;
            } else {
                s_hd.mode = 0;
                s_hd.status = 0x50;
            }
        } else {
            s_hd.err = 0x10;
            s_hd.status = 0x51;
            s_hd.mode = 0;
        }
    }
}

static uint8_t qubide_read8(uint32_t a)
{
    if ((a & 0x3F00) != 0x3F00) {
        return ql.qubide_rom[a & 0x3FFF];
    }
    switch (a & 0x0F) {
    case 0x00: return 0x00;
    case 0x01: return s_hd.err;
    case 0x02: return s_hd.scount;
    case 0x03: return s_hd.snum;
    case 0x04: return s_hd.clow;
    case 0x05: return s_hd.chigh;
    case 0x06: return s_hd.dev_head;
    case 0x07: case 0x0E: case 0x0F: return s_hd.status;
    case 0x08: case 0x0A: case 0x0C:
        s_hd.data_latch = hd_read_data16();
        return (uint8_t)(s_hd.data_latch >> 8);
    case 0x09: case 0x0B: case 0x0D:
        return (uint8_t)(s_hd.data_latch & 0xFF);
    default: return 0xFF;
    }
}

static void qubide_write8(uint32_t a, uint8_t v)
{
    if ((a & 0x3F00) != 0x3F00) {
        return;
    }
    switch (a & 0x0F) {
    case 0x00: case 0x0E: case 0x0F:
        if (v & 0x04) hd_reset();
        break;
    case 0x01: s_hd.feat = v; break;
    case 0x02: s_hd.scount = v; break;
    case 0x03: s_hd.snum = v; break;
    case 0x04: s_hd.clow = v; break;
    case 0x05: s_hd.chigh = v; break;
    case 0x06: s_hd.dev_head = v; break;
    case 0x07: hd_command(v); break;
    case 0x08: case 0x0A: case 0x0C:
        s_hd.data_latch = (uint16_t)((v << 8) | (s_hd.data_latch & 0xFF));
        break;
    case 0x09: case 0x0B: case 0x0D:
        s_hd.data_latch = (uint16_t)((s_hd.data_latch & 0xFF00) | v);
        hd_write_data16(s_hd.data_latch);
        break;
    default: break;
    }
}

/* The Trump Card's ROM at $C0000 or not: while it is, its pages at $10000
 * take the slow path, where a read turns the mirror off
 */
static void trump_map(bool rom_en)
{
    ql.trump_rom_en = rom_en;
    for (uint32_t p = 0; p < QL_TRUMP_ROM_SIZE >> QL_PAGE_SHIFT; p++) {
        ql.rmap[(TRUMP_ROM >> QL_PAGE_SHIFT) + p] = rom_en ? NULL : ql.trump_rom - TRUMP_ROM;
        ql.rmap[(TRUMP_MIRROR >> QL_PAGE_SHIFT) + p] = rom_en ? ql.trump_rom - TRUMP_MIRROR : NULL;
    }
}

static uint8_t slow_read8(uint32_t a)
{
    a &= QL_ADDR_MASK;
    if (a >= 0x18000 && a < 0x1C000) {
        return ql_io_read8(a);
    }
    if (ql.qubide_rom && a >= QUBIDE_BASE && a < QUBIDE_BASE + QL_QUBIDE_ROM_SIZE) {
        return qubide_read8(a);
    }
    if (ql.trump_rom) {
        if (a >= 0x1C000 && a < 0x1C004) {
            return ql_flp_read8(a);
        }
        if (a >= 0x0C000 && a < TRUMP_ROM) {
            if (!ql.trump_rom_en) {
                trump_map(true);
            }
        } else if (a >= TRUMP_ROM && a < TRUMP_ROM + QL_TRUMP_ROM_SIZE) {
            trump_map(false);
            return ql.trump_rom[a - TRUMP_ROM];
        }
    }
    return 0;
}

static void slow_write8(uint32_t a, uint8_t v)
{
    a &= QL_ADDR_MASK;
    if (a >= 0x18000 && a < 0x1C000) {
        ql_io_write8(a, v);
    } else if (ql.qubide_rom && a >= QUBIDE_BASE && a < QUBIDE_BASE + QL_QUBIDE_ROM_SIZE) {
        qubide_write8(a, v);
    } else if (ql.trump_rom && ((a >= 0x1C000 && a < 0x1C004) || a == 0x1E000)) {
        ql_flp_write8(a, v);
    }
}

static inline uint8_t read8(uint32_t a)
{
    const uint8_t *p = ql.rmap[(a & QL_ADDR_MASK) >> QL_PAGE_SHIFT];
    return p ? p[a & QL_ADDR_MASK] : slow_read8(a);
}

static inline void write8(uint32_t a, uint8_t v)
{
    uint8_t *p = ql.wmap[(a & QL_ADDR_MASK) >> QL_PAGE_SHIFT];
    if (p) {
        p[a & QL_ADDR_MASK] = v;
    } else {
        slow_write8(a, v);
    }
}

/* The displayed screen written: the picture changes */
static inline void screen_write(uint32_t a)
{
    uint32_t base = (ql.mode & 0x80) ? 0x28000 : 0x20000;
    if ((a & QL_ADDR_MASK) - base < 0x8000) {
        ql.screen_dirty = true;
    }
}

void ql_mem_init(void)
{
    memset(ql.rmap, 0, sizeof(ql.rmap));
    memset(ql.wmap, 0, sizeof(ql.wmap));
    for (uint32_t a = 0; a < QL_ROM_SIZE; a += 1u << QL_PAGE_SHIFT) {
        ql.rmap[a >> QL_PAGE_SHIFT] = ql.rom;
    }
    for (uint32_t a = QL_RAM_BASE; a < ql.ram_end; a += 1u << QL_PAGE_SHIFT) {
        ql.rmap[a >> QL_PAGE_SHIFT] = ql.ram - QL_RAM_BASE;
        ql.wmap[a >> QL_PAGE_SHIFT] = ql.ram - QL_RAM_BASE;
    }
    ql_mem_reset();
}

void ql_mem_reset(void)
{
    if (ql.trump_rom) {
        trump_map(false);
    }
    hd_reset();
}

uint8_t ql_peek8(uint32_t a)
{
    return read8(a & QL_ADDR_MASK);
}

void ql_poke8(uint32_t a, uint8_t v)
{
    write8(a & QL_ADDR_MASK, v);
}

/* ---- Musashi callbacks ---- */

#define CHUNK           12      /* CPU clocks: 24 of the ZX8301's */
#define CONTENDED       8       /* a byte access in a busy chunk: 12 clocks, not 4 */

/* bytes accesses to address a: in the on-board RAM, each waits if the
 * ZX8301 is reading a chunk of the screen where the CPU is in the line
 */
static inline void contend(uint32_t a, int bytes)
{
    if (((a & QL_ADDR_MASK) >> QL_PAGE_SHIFT) - (0x20000 >> QL_PAGE_SHIFT) >= (0x20000 >> QL_PAGE_SHIFT)) {
        return;
    }
    for (int i = 0; i < bytes; i++) {
        int pos = ql.cycle_in_line + (m68ki_initial_cycles - m68ki_remaining_cycles);
        if (pos >= QL_LINE_CYCLES) {
            pos -= QL_LINE_CYCLES;              /* (into the next line: about the same) */
        }
        if (pos / CHUNK < ql.busy_chunks) {
            WAIT(CONTENDED);
        }
    }
}

unsigned int QL_HOT m68k_read_memory_8(unsigned int a)
{
    contend(a, 1);
    return read8(a);
}

unsigned int QL_HOT m68k_read_memory_16(unsigned int a)
{
    WAIT(BYTE_CYCLE);
    contend(a, 2);
    return (read8(a) << 8) | read8(a + 1);
}

unsigned int QL_HOT m68k_read_memory_32(unsigned int a)
{
    WAIT(2 * BYTE_CYCLE);
    contend(a, 4);
    return ((uint32_t)read8(a) << 24) | (read8(a + 1) << 16) | (read8(a + 2) << 8) | read8(a + 3);
}

void QL_HOT m68k_write_memory_8(unsigned int a, unsigned int v)
{
    contend(a, 1);
    write8(a, v);
    screen_write(a);
}

void QL_HOT m68k_write_memory_16(unsigned int a, unsigned int v)
{
    WAIT(BYTE_CYCLE);
    contend(a, 2);
    write8(a, v >> 8);
    write8(a + 1, v);
    screen_write(a);
}

void QL_HOT m68k_write_memory_32(unsigned int a, unsigned int v)
{
    WAIT(2 * BYTE_CYCLE);
    contend(a, 4);
    write8(a, v >> 24);
    write8(a + 1, v >> 16);
    write8(a + 2, v >> 8);
    write8(a + 3, v);
    screen_write(a);
    screen_write(a + 3);
}

/* The disassembler reads without side effects */
unsigned int m68k_read_disassembler_8(unsigned int a)
{
    a &= QL_ADDR_MASK;
    const uint8_t *p = ql.rmap[a >> QL_PAGE_SHIFT];
    if (p == NULL && ql.trump_rom && a >= TRUMP_ROM && a < TRUMP_ROM + QL_TRUMP_ROM_SIZE) {
        return ql.trump_rom[a - TRUMP_ROM];
    }
    return p ? p[a] : 0;
}

unsigned int m68k_read_disassembler_16(unsigned int a)
{
    return (m68k_read_disassembler_8(a) << 8) | m68k_read_disassembler_8(a + 1);
}

unsigned int m68k_read_disassembler_32(unsigned int a)
{
    return ((uint32_t)m68k_read_disassembler_16(a) << 16) | m68k_read_disassembler_16(a + 2);
}
