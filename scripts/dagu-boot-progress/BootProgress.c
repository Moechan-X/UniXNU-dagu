// SPDX-License-Identifier: MIT
/*
 * dagu bring-up boot-progress diagnostic (self-contained).
 *
 * No legacy-GOP display personality: the only kernel services used are
 * ml_io_map_unmappable() and a read of virtual_space_start. Everything the
 * panel needs is painted by this file, from its own glyph table, under its
 * own lock. If preparation fails the file goes silent and every entry point
 * reduces to bounded BSS stores, so the diagnostic can never crash the boot
 * it observes.
 *
 * Framebuffer facts (inputs/board-facts-dagu.md): Xiaomi ABL scanout,
 * 1600x2560, BGRX8, pitch 1600*4, Display Reserved 0x9C000000+0x2300000.
 *
 * Mapping life cycle (bp11, learned the hard way):
 *  - start.s (dagu-bootpt-fb.patch) identity-maps the panel into the boot
 *    page tables as Normal non-cacheable, so the earliest C code paints at
 *    PA == VA. The stock block template is Write-Back: pixels stayed dirty in
 *    the data cache and scanout never saw them (the "dashed text" of
 *    bp6..bp10).
 *  - arm_vm_init() then switches TTBR0 off the bootstrap tables. From that
 *    instruction on the identity address is a translation fault: every hook
 *    that touched it killed the kernel. So the identity view is tied to the
 *    TTBR0 root it was created under, checked by register compare only, and
 *    dropped the moment that root is gone. The next stage hook re-maps with
 *    io_map(), legal once pmap_bootstrap() has set virtual_space_start.
 *  - A death inside arm_vm_init() (no legal mapping exists yet) is painted
 *    by borrowing the bootstrap tables for the duration of the paint.
 */
#include <stdint.h>
#include <stddef.h>
#include <machine/machine_routines.h>
#include <kern/boot_progress.h>
#if !defined(__aarch64__)
#define __builtin_arm_yield() ((void)0)
#endif

#define GLYPH_W 6
#define GLYPH_H 14
#define SCALE 4u
#define CELL_W (GLYPH_W * SCALE)
#define CELL_H (GLYPH_H * SCALE)

#define FB_PA   0x9C000000ULL
#define FB_SIZE 0x02300000ULL
#define FB_W    1600u
#define FB_H    2560u
#define FB_ROW  (1600u * 4u)

#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 6 /* osfmk/arm/memory_types.h: Normal, non-cacheable */
#endif

/* Set by pmap_bootstrap() inside arm_vm_init(): non-zero means io_map() may take its booter branch. */
extern vm_offset_t virtual_space_start;

/*
 * Register access. The host smoke harness (BP_HOST_TEST) supplies stand-ins
 * so the TTBR0 hand-off can be walked on x86; a plain host build reads zero.
 */
#if defined(BP_HOST_TEST)
extern uint64_t bp_host_tcr, bp_host_ttbr0;
extern unsigned bp_host_ttbr0_writes;
#define BP_TCR_GET()    (bp_host_tcr)
#define BP_TTBR0_GET()  (bp_host_ttbr0)
#define BP_TTBR0_SET(v) ((void)((bp_host_ttbr0 = (v)), bp_host_ttbr0_writes++))
#elif defined(__aarch64__)
#define BP_TCR_GET()    __builtin_arm_rsr64("tcr_el1")
#define BP_TTBR0_GET()  __builtin_arm_rsr64("ttbr0_el1")
#define BP_TTBR0_SET(v) __builtin_arm_wsr64("ttbr0_el1", (v))
#else
#define BP_TCR_GET()    0ULL
#define BP_TTBR0_GET()  0ULL
#define BP_TTBR0_SET(v) ((void)(v))
#endif

/* Publish a TTBR0 change: instruction barrier, local TLB flush, completion. */
static inline void
bp_mmu_barrier(void)
{
#if defined(__aarch64__)
	__builtin_arm_isb(15);
	__asm__ volatile("tlbi vmalle1" ::: "memory");
	__builtin_arm_dsb(15);
	__builtin_arm_isb(15);
#endif
}

/*
 * One painter at a time (bp10): the black cell box of one line must not
 * erase the ink of another. A caller that cannot take it gives up instead of
 * wedging a panel whose last owner may have died mid-stroke.
 */
static volatile int gBusy;
#define BP_SPINS       4000000u
#define BP_DEATH_SPINS 100000u

static int
bp_acquire(unsigned spins)
{
	unsigned n = 0;
	while (__atomic_exchange_n(&gBusy, 1, __ATOMIC_ACQUIRE)) {
		if (++n > spins) {
			return 0;
		}
		__builtin_arm_yield();
	}
	return 1;
}

static void
bp_release(void)
{
	__atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
}

/*
 * Transcript mailbox in kernel BSS: every stage line and every console
 * character the hooks see, newest 48 lines. Nothing outside this file reads
 * it; a panic uses its last line, which by then holds the panic message
 * (consdebug_putc ran the format string through the console hook).
 */
#define MB_MAGIC   0x3150424455ULL
#define MB_LINES   48u
#define MB_LINELEN 96u
static volatile uint64_t gMb[6 + (MB_LINES * MB_LINELEN + 7) / 8];
static unsigned gMbLines;
static volatile int gMbOn;
static volatile int gMbOpen; /* newest line has no newline yet (mid-emission) */

static volatile unsigned char *
bp_mb_row(unsigned n)
{
	return (volatile unsigned char *)(gMb + 6) + (size_t)n * MB_LINELEN;
}

static void
bp_mb_reset(void)
{
	unsigned i;
	for (i = 0; i < 6; i++) {
		gMb[i] = 0;
	}
	gMb[0] = MB_MAGIC;
	gMbLines = 0;
	__atomic_store_n(&gMbOpen, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&gMbOn, 1, __ATOMIC_RELEASE);
}

static void
bp_mb_line(const char *s)
{
	volatile unsigned char *row;
	unsigned i, n;
	if (!__atomic_load_n(&gMbOn, __ATOMIC_ACQUIRE)) {
		return;
	}
	n = gMbLines;
	if (n >= MB_LINES) {
		/* shift out the oldest line, keep the newest */
		row = bp_mb_row(0);
		for (i = 0; i < (MB_LINES - 1) * MB_LINELEN; i++) {
			row[i] = row[i + MB_LINELEN];
		}
		n = MB_LINES - 1;
	}
	row = bp_mb_row(n);
	for (i = 0; i + 1 < MB_LINELEN && s[i]; i++) {
		row[i] = (unsigned char)s[i];
	}
	for (; i < MB_LINELEN; i++) {
		row[i] = 0;
	}
	gMbLines = n + 1;
	gMb[1] = gMb[1] + 1;
	__atomic_store_n(&gMbOpen, 0, __ATOMIC_RELEASE);
}

/* append one console character to the newest transcript line */
static void
bp_mb_putc(char c)
{
	volatile unsigned char *row;
	unsigned i;
	if (!gMbOn) {
		return;
	}
	if (gMbLines == 0) {
		bp_mb_line("");
	} else {
		row = bp_mb_row(gMbLines - 1);
		/* Never append to a completed line (a stage line, or text that ended
		 * in a newline): console text opens its own line, so the still-open
		 * newest line is exactly the text of the last emission. */
		if (!gMbOpen && row[0]) {
			bp_mb_line("");
		}
	}
	row = bp_mb_row(gMbLines - 1);
	for (i = 0; i + 1 < MB_LINELEN && row[i]; i++) {
		;
	}
	if (c >= 0x20 && c < 0x7F) {
		row[i] = (unsigned char)c;
		row[i + 1] = 0;
		__atomic_store_n(&gMbOpen, 1, __ATOMIC_RELEASE);
	}
}

static void
bp_mb_note(uint64_t esr, uint64_t elr, uint64_t far)
{
	if (!gMbOn) {
		return;
	}
	gMb[2] = esr;
	gMb[3] = elr;
	gMb[4] = far;
}

#define COLOR_BG 0x000000u
#define COLOR_FG 0xE8E8E8u
#define COLOR_EX 0xFF4040u /* exceptions */
#define COLOR_OK 0x40FF80u /* banner and milestones */

#define QUEUE_LINES 160
#define QUEUE_LEN   100

static volatile uint32_t *gFb;
static unsigned gWidth = FB_W, gHeight = FB_H, gRowBytes = FB_ROW;
static volatile int gActive; /* the hooks may paint */
static volatile int gDead;   /* death certificate painted: the panel is frozen */
static unsigned gCol, gRow;  /* cell cursor */
static int gWrapped;         /* the log has wrapped past the last row */
static char gQueue[QUEUE_LINES][QUEUE_LEN];
static unsigned gQueueLines;

enum { BP_MAP_NONE = 0, BP_MAP_IDENTITY = 1, BP_MAP_IO = 2 };

#define BP_TTBR_BADDR 0x0000FFFFFFFFF000ULL

static unsigned gMapKind;
static uint64_t gBootTtep;     /* TTBR0 root the identity view lives under */
static volatile int gDropped;  /* identity view lost: re-map at the next stage hook */
static unsigned gMapTried;
static int gFramed;
static unsigned gIrqs; /* interrupts seen by sleh_irq since init */

static void
bp_copy(char *dst, const char *src, unsigned cap)
{
	unsigned i = 0;
	while (i + 1 < cap && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = 0;
}

static void
bp_puts(char *dst, unsigned cap, unsigned *pos, const char *s)
{
	while (*s && *pos + 1 < cap) {
		dst[(*pos)++] = *s++;
	}
}

static void
bp_put_hex(char *dst, unsigned cap, unsigned *pos, uint64_t v, int width)
{
	static const char digits[] = "0123456789abcdef";
	int i;
	for (i = width - 1; i >= 0; i--) {
		if (*pos + 1 < cap) {
			dst[(*pos)++] = digits[(v >> (4 * i)) & 0xF];
		}
	}
}

static void
bp_put_dec(char *dst, unsigned cap, unsigned *pos, uint64_t v)
{
	char tmp[21];
	int n = 0;
	if (v == 0) {
		tmp[n++] = '0';
	}
	while (v) {
		tmp[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (n && *pos + 1 < cap) {
		dst[(*pos)++] = tmp[--n];
	}
}

/* Queue a line for the first (or next) moment the panel is paintable. */
static void
bp_queue(const char *line)
{
	unsigned pos = 0;
	if (gQueueLines >= QUEUE_LINES) {
		/* Circular overwrite, keeping the newest entries. */
		unsigned i;
		for (i = 1; i < QUEUE_LINES; i++) {
			bp_copy(gQueue[i - 1], gQueue[i], QUEUE_LEN);
		}
		gQueueLines = QUEUE_LINES - 1;
	}
	bp_puts(gQueue[gQueueLines], QUEUE_LEN, &pos, line);
	gQueue[gQueueLines][pos] = 0;
	gQueueLines++;
	bp_mb_line(line);
}

/*
 * Proven on-panel 5x12 glyph set (AOSP static12, same table DiagDraw uses at
 * scale 4 on this exact GOP mode). One uint64 per character from 0x20:
 * rows 0..5 in bits 63..34 (5 bits/row), rows 6..11 in bits 31..2; bit0 of a
 * row is the leftmost column.
 */
static const unsigned long long bpDiagFont[] = {
  0x0000000000000000, 0x0842108000020084,
  0x0005294000000000, 0x15F528000000295F,
  0x1C52F88000023E94, 0x088556400004D542,
  0x04528800000B2725, 0x0002108000000000,
  0x0421108800821042, 0x1084108200221108,
  0x0957548000000000, 0x3E42000000000084,
  0x0000000000223000, 0x3E00000000000000,
  0x0000000000471000, 0x0884420000008442,
  0x2318A88000022A31, 0x08429880000F9084,
  0x1108C5C0000F8444, 0x1C4443E000074610,
  0x14A62100000423E9, 0x26D087E000074610,
  0x1E10C5C000074631, 0x088443E000010844,
  0x1D18C5C000074631, 0x3D18C5C000074610,
  0x08E2000000471000, 0x08E2000000223000,
  0x0222220000082082, 0x01F00000000003E0,
  0x2082082000008888, 0x1108C5C000020084,
  0x2B98C5C0000F05B5, 0x2318A8800008C63F,
  0x1D2949E00007CA52, 0x0210C5C000074421,
  0x252949E00007CA52, 0x1E1087E0000F8421,
  0x1E1087E000008421, 0x0210C5C000074639,
  0x3F18C6200008C631, 0x084211C000071084,
  0x1084238000032508, 0x0654C6200008C525,
  0x02108420000F8421, 0x2B5DC6200008C631,
  0x2B59CE200008C739, 0x2318C5C000074631,
  0x1F18C5E000008421, 0x2318C5C001075631,
  0x1F18C5E00008C525, 0x1C10C5C000074610,
  0x084213E000021084, 0x2318C62000074631,
  0x1518C6200002114A, 0x2B18C620000556B5,
  0x08A546200008C54A, 0x08A5462000021084,
  0x088443E0000F8442, 0x0421084E00E10842,
  0x0821042000084108, 0x1084210E00E42108,
  0x0008A88000000000, 0x0000000001F00000,
  0x0000010400000000, 0x20E00000000B663E,
  0x22F084200007C631, 0x22E0000000074421,
  0x23E84200000F4631, 0x22E000000007443F,
  0x1E21498000010842, 0x22E000001D187A31,
  0x26D084200008C631, 0x0860100000071084,
  0x10C020000C94A108, 0x0A9084200008A4A3,
  0x084210C000071084, 0x2AB000000008D6B5,
  0x26D000000008C631, 0x22E0000000074631,
  0x22F000000210BE31, 0x23E0000021087A31,
  0x26D0000000008421, 0x22E0000000074506,
  0x04F1080000064842, 0x23100000000B6631,
  0x2310000000022951, 0x23100000000556B5,
  0x151000000008A884, 0x231000001D185B31,
  0x11F00000000F8444, 0x0642109801821084,
  0x0842108000021084, 0x3042108300321084,
  0x0004D64000000000, 0x0000000000000000,
};

/* Row-major paint; kept branch-cheap. */
static void
bp_draw_cell_s(unsigned x0, unsigned y0, unsigned char ch, unsigned color, unsigned scale)
{
	unsigned long long bits = 0;
	unsigned gy, gx, dy, dx, j2;
	volatile uint32_t *line;
	if (ch >= 0x20 && (ch - 0x20) < (sizeof bpDiagFont / sizeof bpDiagFont[0])) {
		bits = bpDiagFont[ch - 0x20];
	}
	for (j2 = 0; j2 < GLYPH_H * scale; j2++) {
		line = (volatile uint32_t *)((uintptr_t)gFb +
		    (uintptr_t)(y0 + j2) * gRowBytes + (uintptr_t)x0 * 4);
		for (gx = 0; gx < GLYPH_W * scale; gx++) {
			line[gx] = COLOR_BG;
		}
	}
	for (gy = 0; gy < 12; gy++) {
		unsigned long long data = (gy < 6) ? ((bits >> 32) >> (gy * 5))
		                                   : ((bits & 0xFFFFFFFFULL) >> ((gy - 6) * 5));
		if (!data) {
			continue;
		}
		for (gx = 0; gx < 5; gx++) {
			if (!((data >> gx) & 1ULL)) {
				continue;
			}
			for (dy = 0; dy < scale; dy++) {
				line = (volatile uint32_t *)((uintptr_t)gFb +
				    (uintptr_t)(y0 + gy * scale + dy) * gRowBytes +
				    (uintptr_t)(x0 + gx * scale) * 4);
				for (dx = 0; dx < scale; dx++) {
					line[dx] = color;
				}
			}
		}
	}
}

static void
bp_fill_rows(unsigned y0, unsigned nrows)
{
	unsigned y, x;
	volatile uint32_t *line;
	for (y = 0; y < nrows; y++) {
		line = (volatile uint32_t *)((uintptr_t)gFb + (uintptr_t)(y0 + y) * gRowBytes);
		for (x = 0; x < gWidth; x++) {
			line[x] = COLOR_BG;
		}
	}
}

/*
 * Photo-proof channel: the most recent line is re-echoed at scale 9 in a
 * fixed bottom band, so whichever line the boot dies on, that line occupies
 * the biggest glyphs on the panel. The text log stops above it.
 */
#define ECHO_SCALE 9u
#define ECHO_ROWS  2u
#define ECHO_COLS  28u
#define ECHO_H     (ECHO_ROWS * GLYPH_H * ECHO_SCALE)
#define ECHO_Y     (FB_H - ECHO_H - 4u)

#define FIRST_ROW 1u /* row 0 is the banner */
#define LAST_ROW  ((ECHO_Y / CELL_H) - 1u)

static void
bp_newline(void)
{
	gCol = 0;
	gRow++;
	if (gRow > LAST_ROW) {
		/* Wrap to the top: the newest line always wins a row. */
		gRow = FIRST_ROW;
		gWrapped = 1;
	}
}

static void
bp_draw_text(const char *s, unsigned color)
{
	unsigned x, y;
	for (; *s; s++) {
		char c = *s;
		if (c == '\n') {
			bp_newline();
			continue;
		}
		if (c < 0x20 || c == 0x7F) {
			c = '.';
		}
		if ((gCol + 1) * CELL_W > gWidth) {
			bp_newline();
		}
		x = gCol * CELL_W;
		y = gRow * CELL_H;
		bp_draw_cell_s(x, y, (unsigned char)c, color, SCALE);
		gCol++;
	}
}

static void
bp_echo(const char *text)
{
	unsigned r, i, x, y, j, k;
	for (j = 0; j < ECHO_H; j++) {
		volatile uint32_t *ln = (volatile uint32_t *)((uintptr_t)gFb +
		    (uintptr_t)(ECHO_Y + j) * gRowBytes);
		for (k = 0; k < gWidth; k++) {
			ln[k] = COLOR_BG;
		}
	}
	for (r = 0; r < ECHO_ROWS; r++) {
		y = ECHO_Y + r * GLYPH_H * ECHO_SCALE;
		for (i = 0; i < ECHO_COLS; i++) {
			char c = text[r * ECHO_COLS + i];
			if (!c) {
				return;
			}
			x = 8 + i * GLYPH_W * ECHO_SCALE;
			bp_draw_cell_s(x, y, (unsigned char)c, COLOR_EX, ECHO_SCALE);
		}
	}
}

/*
 * The identity view is the only one that could ever be cacheable (it is
 * non-cacheable since bp11, but the stock bootstrap block template is
 * Write-Back): push those rows to the point of coherency so scanout sees
 * them. No-op for the io_map view, which is device-class memory.
 */
static void
bp_clean(unsigned y0, unsigned nrows)
{
#if defined(__aarch64__)
	uintptr_t va, end;
	uint64_t line;
	if (gMapKind != BP_MAP_IDENTITY) {
		return;
	}
	line = 4ULL << ((__builtin_arm_rsr64("ctr_el0") >> 16) & 0xFu);
	va = ((uintptr_t)gFb + (uintptr_t)y0 * gRowBytes) & ~(line - 1);
	end = (uintptr_t)gFb + (uintptr_t)(y0 + nrows) * gRowBytes;
	for (; va < end; va += line) {
		__asm__ volatile("dc cvac, %0" :: "r"(va) : "memory");
	}
	__builtin_arm_dsb(15);
#else
	(void)y0;
	(void)nrows;
#endif
}

/* ---- mapping life cycle ---- */

/*
 * Read-only walk of the bootstrap tables looking for the panel's identity
 * mapping. Valid only while TTBR0 is the root recorded at init: those tables
 * identity-map the kernel window they live in, so table PAs may be read as
 * VAs. 4K granule only; bounded to 8 table hops; never dereferences a root
 * that is not the recorded one.
 */
static int
bp_walk_identity(uintptr_t pa)
{
	uint64_t tcr = BP_TCR_GET();
	uint64_t ttbr = BP_TTBR0_GET();
	uint64_t desc;
	unsigned t0sz, va_bits, n, level, shift, i;
	volatile uint64_t *table;
	if (tcr == 0) {
		return 0; /* host smoke without stand-ins */
	}
	if (((tcr >> 7) & 1u) != 0) {
		return 0; /* EPD0: TTBR0 disabled */
	}
	if (((tcr >> 14) & 3u) != 0) {
		return 0; /* TG0 != 4K */
	}
	t0sz = (unsigned)(tcr & 0x3Fu);
	if (t0sz > 39 || t0sz < 16) {
		return 0;
	}
	va_bits = 64 - t0sz;
	if (pa >> va_bits) {
		return 0;
	}
	n = (va_bits - 12 + 8) / 9; /* levels in use */
	if (n < 1 || n > 4) {
		return 0;
	}
	level = 4 - n;
	desc = ttbr & BP_TTBR_BADDR;
	if (desc == 0) {
		return 0; /* no root table: never deref */
	}
	for (i = 0; i < 8 && level <= 3; i++) {
		shift = (level == 0) ? 39u : (30u - 9u * (level - 1));
		table = (volatile uint64_t *)(uintptr_t)desc;
		desc = table[(pa >> shift) & 511u];
		if ((desc & 1u) == 0) {
			return 0; /* invalid */
		}
		if ((desc & 2u) != 0) { /* table: descend */
			desc &= BP_TTBR_BADDR;
			level++;
			continue;
		}
		/* block/page leaf: it must resolve to pa itself, not merely exist */
		return ((((desc & BP_TTBR_BADDR) ^ (uint64_t)pa)) & ~((1ULL << shift) - 1)) == 0;
	}
	return 0;
}

static int
bp_identity_live(void)
{
	return gMapKind == BP_MAP_IDENTITY && (BP_TTBR0_GET() & BP_TTBR_BADDR) == gBootTtep;
}

/*
 * Call before anything dereferences gFb. Register compare only, so it can
 * never fault: once arm_vm_init() has moved TTBR0 off the bootstrap tables
 * the identity address is a translation fault.
 */
static int
bp_fb_ready(void)
{
	if (gMapKind == BP_MAP_IDENTITY && !bp_identity_live()) {
		gFb = 0;
		gMapKind = BP_MAP_NONE;
		__atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&gDropped, 1, __ATOMIC_RELEASE);
		bp_mb_line("!! bootstrap tables gone: identity view dropped");
		return 0;
	}
	return gFb != 0;
}

/*
 * io_map() takes its booter branch (virtual_space_start + pmap_map_bd, no
 * kmem dependency) while startup_phase < STARTUP_SUB_KMEM, and needs
 * pmap_bootstrap() to have run. Before that the only view is the bootstrap
 * identity mapping. Two io_map attempts at most, to stay side-effect free.
 */
static int
bp_map_fb(int allow_iomap)
{
	vm_offset_t va;
	if (gFb != 0 && gMapKind != BP_MAP_NONE) {
		return 1;
	}
	if ((BP_TTBR0_GET() & BP_TTBR_BADDR) == gBootTtep && bp_walk_identity((uintptr_t)FB_PA)) {
		gFb = (volatile uint32_t *)(uintptr_t)FB_PA;
		gMapKind = BP_MAP_IDENTITY;
		return 1;
	}
	if (!allow_iomap || gMapTried >= 2 || virtual_space_start == 0) {
		return 0;
	}
	gMapTried++;
	va = ml_io_map_unmappable((vm_offset_t)FB_PA, (vm_size_t)FB_SIZE, VM_WIMG_WCOMB);
	if (va == 0) {
		bp_mb_line("!! io_map returned 0");
		return 0;
	}
	gFb = (volatile uint32_t *)va;
	gMapKind = BP_MAP_IO;
	return 1;
}

/* ---- painting ---- */

/* One log line plus its echo. Caller holds nothing; the lock is taken here. */
static void
bp_line(const char *text, unsigned color)
{
	unsigned row0, rows;
	if (gDead) {
		return;
	}
	if (!bp_fb_ready()) {
		bp_queue(text);
		return;
	}
	row0 = gRow;
	if (!bp_acquire(BP_SPINS)) {
		return;
	}
	if (gWrapped) {
		/* stale text of an older lap in this row and in the row after ours */
		bp_fill_rows(gRow * CELL_H, CELL_H);
	}
	bp_draw_text(text, color);
	bp_newline();
	if (gWrapped) {
		bp_fill_rows(gRow * CELL_H, CELL_H);
	}
	rows = (gRow >= row0) ? (gRow - row0) : (LAST_ROW + 1 - row0);
	bp_clean(row0 * CELL_H, rows * CELL_H);
	bp_echo(text);
	bp_clean(ECHO_Y, ECHO_H);
	bp_release();
}

static void
bp_flush_queue(void)
{
	unsigned i, lines = gQueueLines;
	if (lines == 0) {
		return;
	}
	/* Detach first: a line queued meanwhile waits for the next flush. */
	gQueueLines = 0;
	if (!bp_acquire(BP_SPINS)) {
		return;
	}
	for (i = 0; i < lines; i++) {
		bp_draw_text(gQueue[i], COLOR_FG);
		bp_newline();
	}
	if (gWrapped) {
		bp_fill_rows(gRow * CELL_H, CELL_H);
	}
	bp_clean(0, gHeight);
	bp_echo(gQueue[lines - 1]);
	bp_release();
}

/*
 * Make the panel paintable and paint anything queued meanwhile. The first
 * success paints the frame (banner, log from row 1); a later success follows
 * a dropped identity view and continues the log.
 */
static int
bp_bring_up(const char *tag, int allow_iomap)
{
	if (gDead) {
		return 0;
	}
	if (!bp_fb_ready() && !bp_map_fb(allow_iomap)) {
		return 0;
	}
	if (gMapKind == BP_MAP_NONE) {
		return 0;
	}
	if (!gFramed) {
		if (!bp_acquire(BP_SPINS)) {
			return 0;
		}
		bp_fill_rows(0, gHeight);
		gCol = 0;
		gRow = 0;
		gWrapped = 0;
		bp_draw_text("XNU DAGU BOOT PROGRESS\n", COLOR_OK);
		gRow = FIRST_ROW;
		bp_clean(0, gHeight);
		gFramed = 1;
		bp_release();
	}
	__atomic_store_n(&gDropped, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&gActive, 1, __ATOMIC_RELEASE);
	if (tag && tag[0]) {
		bp_line(tag, COLOR_OK);
	}
	bp_flush_queue();
	return 1;
}

/*
 * Death certificate. Freezes the panel, then paints one line at a fixed row
 * near the top (the top of the log is the least valuable screen estate) and
 * echoes it in the giant band. Up to four lines: a kernel abort, then the
 * panic header and message the panic path adds afterwards.
 */
#define DEATH_LINES 4u

static int gDeathBusy;
static unsigned gDeathLines;
static uint64_t gDeathSavedTtbr;

/*
 * Make gFb dereferenceable for a certificate. Returns 1 when the caller must
 * call bp_death_unmap(): that is a death inside arm_vm_init(), where no
 * legal mapping exists yet, painted by borrowing the bootstrap tables for
 * the duration. Returns -1 when nothing can be painted.
 */
static int
bp_death_map(void)
{
	uint64_t cur;
	if (gFb != 0 && gMapKind != BP_MAP_NONE) {
		(void)bp_fb_ready();
		if (gFb != 0) {
			return 0;
		}
	}
	if (gBootTtep == 0) {
		return -1;
	}
	cur = BP_TTBR0_GET();
	BP_TTBR0_SET(gBootTtep);
	bp_mmu_barrier();
	if (bp_walk_identity((uintptr_t)FB_PA)) {
		gDeathSavedTtbr = cur;
		gFb = (volatile uint32_t *)(uintptr_t)FB_PA;
		gMapKind = BP_MAP_IDENTITY;
		return 1;
	}
	BP_TTBR0_SET(cur);
	bp_mmu_barrier();
	return -1;
}

static void
bp_death_unmap(void)
{
	/* Put the kernel's own tables back so the panic path proceeds normally. */
	BP_TTBR0_SET(gDeathSavedTtbr);
	bp_mmu_barrier();
	gFb = 0;
	gMapKind = BP_MAP_NONE;
	__atomic_store_n(&gDropped, 1, __ATOMIC_RELEASE);
}

static void
bp_death_line(const char *text, unsigned color)
{
	int borrowed;
	if (gDeathBusy || gDeathLines >= DEATH_LINES) {
		return;
	}
	gDeathBusy = 1;
	/* Stop every other painter before touching anything. */
	__atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
	borrowed = bp_death_map();
	if (borrowed >= 0) {
		/*
		 * The lock may be held by the very context that just died in a
		 * paint; a certificate outranks a stroke that will never finish.
		 */
		__atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
		if (bp_acquire(BP_DEATH_SPINS)) {
			gCol = 0;
			gRow = FIRST_ROW + gDeathLines;
			bp_draw_text(text, color);
			bp_clean(gRow * CELL_H, CELL_H);
			bp_echo(text);
			bp_clean(ECHO_Y, ECHO_H);
			bp_release();
		}
		gDeathLines++;
		__atomic_store_n(&gDead, 1, __ATOMIC_RELEASE);
	}
	if (borrowed > 0) {
		bp_death_unmap();
	}
	gDeathBusy = 0;
}

/* ---- kernel hooks ---- */

/*
 * Resume painting. The identity view can only be lost by arm_vm_init(), so
 * every hook that runs after the drop is past pmap_bootstrap() and io_map()
 * is legal there; before the first mapping only the bootstrap tables can
 * help and io_map() would panic.
 */
static int
bp_resume(void)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	if (gDead) {
		return 0;
	}
	if (__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
		return 1;
	}
	if (!__atomic_load_n(&gDropped, __ATOMIC_ACQUIRE)) {
		return bp_bring_up(NULL, 0);
	}
	if (!bp_bring_up(NULL, 1)) {
		return 0;
	}
	bp_puts(buf, sizeof buf, &pos, "VM HANDOFF: io_map ");
	bp_put_hex(buf, sizeof buf, &pos, (uint64_t)(uintptr_t)gFb, 16);
	bp_puts(buf, sizeof buf, &pos, " irqs ");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)gIrqs);
	buf[pos] = 0;
	bp_line(buf, COLOR_OK);
	return 1;
}

void
boot_progress_init(void)
{
	/*
	 * arm_init.c, before arm_vm_init(): io_map() would hit pmap.c's
	 * panic("pmap_map_bd") here, so only the bootstrap identity view is
	 * tried. TTBR0 is by definition the bootstrap root at this point.
	 */
	gBootTtep = BP_TTBR0_GET() & BP_TTBR_BADDR;
	bp_mb_reset();
	bp_queue("DAGU-BP init");
	(void)bp_bring_up(NULL, 0);
}

void
boot_progress_start(void)
{
	/* kernel_bootstrap_thread: VM is up, io_map() is legal from here on. */
	if (gDead) {
		return;
	}
	(void)bp_fb_ready();
	if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE) && !bp_bring_up(NULL, 1)) {
		bp_queue("DAGU-BP start");
		return;
	}
	bp_line("DAGU-BP start", COLOR_OK);
}

int
boot_progress_active(void)
{
	/* The panel stays ours after a death so video_console never repaints it. */
	return __atomic_load_n(&gActive, __ATOMIC_ACQUIRE) || __atomic_load_n(&gDead, __ATOMIC_ACQUIRE);
}

void
boot_progress_bind(uintptr_t base, unsigned width, unsigned height,
    unsigned rowbytes, unsigned depth)
{
	/*
	 * video_console.c after initialize_screen(): it owns its own mapping and
	 * may release it again, so only the geometry is of interest, and the fact
	 * that its io_map() succeeding proves ours is legal.
	 */
	(void)base;
	if (gDead || width != FB_W || height != FB_H || rowbytes != FB_ROW || depth != 32) {
		return;
	}
	(void)bp_fb_ready();
	if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
		(void)bp_resume();
	}
}

void
boot_progress_putc(char c)
{
	/*
	 * Every console character, at any interrupt level from any CPU, including
	 * the panic message (the panic path formats it through consdebug_putc).
	 * Transcript only: a kprintf flood must not drown the stage lines.
	 */
	if (c == '\n') {
		bp_mb_line("");
	} else {
		bp_mb_putc(c);
	}
}

void
boot_progress_stage(const char *msg)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	if (gDead) {
		return;
	}
	(void)bp_fb_ready(); /* may drop the identity view */
	if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
		/* Off the air: keep the line, and show it (with the rest of the
		 * queue) if this hook can bring the panel back. */
		bp_queue(msg ? msg : "");
		(void)bp_resume();
		return;
	}
	bp_mb_line(msg ? msg : "");
	if (msg) {
		bp_puts(buf, sizeof buf, &pos, msg);
	}
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

void
boot_progress_process_stage(int pid, const char *name, const char *msg)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	if (gDead) {
		return;
	}
	bp_puts(buf, sizeof buf, &pos, "proc ");
	bp_puts(buf, sizeof buf, &pos, name ? name : "?");
	bp_puts(buf, sizeof buf, &pos, "[");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)(unsigned)pid);
	bp_puts(buf, sizeof buf, &pos, "] ");
	if (msg) {
		bp_puts(buf, sizeof buf, &pos, msg);
	}
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

/*
 * Kernel-mode synchronous abort (the handle_kernel_abort funnel in sleh.c).
 * During the bring-up window this is the single most likely death site.
 * Fault address first: it names what was touched.
 */
void
boot_progress_kabort(uint32_t esr, uint64_t elr, uint64_t far)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	bp_puts(buf, sizeof buf, &pos, "!! KABORT far ");
	bp_put_hex(buf, sizeof buf, &pos, far, 16);
	bp_puts(buf, sizeof buf, &pos, " esr ");
	bp_put_hex(buf, sizeof buf, &pos, esr, 8);
	buf[pos] = 0;
	bp_mb_line(buf);
	bp_mb_note(esr, elr, far);
	bp_death_line(buf, COLOR_EX);

	pos = 0;
	bp_puts(buf, sizeof buf, &pos, "!! KABORT pc ");
	bp_put_hex(buf, sizeof buf, &pos, elr, 16);
	buf[pos] = 0;
	bp_death_line(buf, COLOR_EX);
}

/*
 * panic_trap_to_debugger() once the panic header is in the log and the
 * formatted message has gone out through consdebug_putc. `format` is the raw
 * format string, `log`/`used` the panic log so far.
 */
void
boot_progress_panic(const char *format, char *log, unsigned long used)
{
	char buf[QUEUE_LEN];
	const char *msg = format;
	volatile unsigned char *row;
	unsigned long i, start = 0;
	unsigned pos, n = 0, half;
	int b;

	/* header: the last line of the log, "panic(cpu N caller 0x…): " */
	while (log && used > 0 && log[used - 1] == '\n') {
		used--;
	}
	for (i = 0; log && i < used; i++) {
		if (log[i] == '\n') {
			start = i + 1;
		}
	}
	if (log && used > start) {
		if (used - start > 84) {
			start = used - 84; /* keep the end: that is where the caller is */
		}
		pos = 0;
		bp_puts(buf, sizeof buf, &pos, "!! ");
		for (i = start; i < used && pos + 1 < sizeof buf; i++) {
			b = (unsigned char)log[i];
			buf[pos++] = (char)((b >= 0x20 && b < 0x7F) ? b : '.');
		}
		buf[pos] = 0;
		bp_death_line(buf, COLOR_EX);
	}

	/*
	 * message: consdebug_putc feeds both the console and PE_kputc, and each
	 * may deliver it to the transcript, so the still-open newest line is the
	 * text, possibly twice.
	 */
	if (gMbOpen && gMbLines > 0) {
		row = bp_mb_row(gMbLines - 1);
		while (n + 1 < MB_LINELEN && row[n]) {
			n++;
		}
		half = n / 2;
		if (n > 0 && (n & 1u) == 0) {
			for (i = 0; i < half && row[i] == row[i + half]; i++) {
				;
			}
			if (i == half) {
				n = half;
			}
		}
		if (n > 0) {
			for (i = 0; i < n && i + 1 < sizeof buf; i++) {
				buf[i] = (char)row[i];
			}
			buf[i] = 0;
			msg = buf;
		}
	}
	bp_mb_line(msg ? msg : "");
	bp_death_line(msg ? msg : "(null panic string)", COLOR_EX);
}

void
boot_progress_irq(uint64_t pc, uint64_t cpsr, uint64_t sp)
{
	(void)pc;
	(void)cpsr;
	(void)sp;
	/* sleh_irq: an interrupt is not a stage. Counted for the VM HANDOFF line; never painted. */
	__atomic_add_fetch(&gIrqs, 1u, __ATOMIC_RELAXED);
}

void
boot_progress_user_abort(void *state, unsigned type, uint64_t esr)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	(void)state;
	if (gDead) {
		return;
	}
	bp_puts(buf, sizeof buf, &pos, "!! USERABORT t");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)type);
	bp_puts(buf, sizeof buf, &pos, " esr ");
	bp_put_hex(buf, sizeof buf, &pos, esr, 16);
	buf[pos] = 0;
	bp_line(buf, COLOR_EX);
}

void
boot_progress_user_breakpoint(void *state, unsigned type)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	(void)state;
	if (gDead) {
		return;
	}
	bp_puts(buf, sizeof buf, &pos, "UBP t");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)type);
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

void
boot_progress_exit(int code, const char *name, int signal, unsigned status, uint64_t when)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	(void)when;
	if (gDead) {
		return;
	}
	bp_puts(buf, sizeof buf, &pos, "exit ");
	bp_puts(buf, sizeof buf, &pos, name ? name : "?");
	bp_puts(buf, sizeof buf, &pos, " code ");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)(unsigned)code);
	bp_puts(buf, sizeof buf, &pos, " sig ");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)(unsigned)signal);
	bp_puts(buf, sizeof buf, &pos, " st ");
	bp_put_hex(buf, sizeof buf, &pos, status, 8);
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

void
boot_progress_critical_exit(int pid, char *text, unsigned long capacity)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	(void)pid;
	if (gDead) {
		return;
	}
	bp_puts(buf, sizeof buf, &pos, "!! CRITICAL EXIT ");
	if (text && capacity) {
		bp_puts(buf, sizeof buf, &pos, text);
	}
	buf[pos] = 0;
	bp_line(buf, COLOR_EX);
}

void
boot_progress_poll(void)
{
	/* Nothing periodic to do in the self-contained renderer. */
}
