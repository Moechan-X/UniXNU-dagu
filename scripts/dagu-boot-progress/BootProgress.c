// SPDX-License-Identifier: MIT
/*
 * dagu bring-up boot-progress diagnostic (self-contained).
 *
 * Unlike the upstream sheng BootProgress layer this file needs no legacy-GOP
 * display personality: the only kernel services it uses are ml_io_map_unmappable
 * (to map the inherited UEFI GOP scanout at 0x9C000000) and the console TU's
 * global iso_font glyph table. Everything logged before the mapping exists is
 * queued in kernel BSS and painted at boot_progress_start(), which runs on the
 * kernel bootstrap thread once VM/kalloc are definitely live. If any of the
 * preparation fails the file goes silent and every entry point reduces to a
 * bounded store, so the diagnostic can never crash the boot it observes.
 *
 * Framebuffer facts (inputs/board-facts-dagu.md): Xiaomi ABL scanout,
 * 1600x2560, BGRX8, pitch 1600*4, Display Reserved 0x9C000000+0x2300000.
 * The same values travel to the kernel in boot_args+0x28 Video[6] written by
 * our DarwinBoot; bind() from video_console.c overrides them when the console
 * ever establishes its own mapping.
 */
#include <stdint.h>
#include <stddef.h>
#include <machine/machine_routines.h>
#include <kern/boot_progress.h>
#if !defined(__aarch64__)
#define __builtin_arm_yield() ((void)0)
#endif

/* iso_font kept only for the sanity probe; painting uses bpDiagFont below. */
extern unsigned char iso_font[256 * 16];
#define GLYPH_W 6
#define GLYPH_H 14
#define SCALE 4u

#define FB_PA   0x9C000000ULL
#define FB_SIZE 0x02300000ULL
#define FB_W    1600u
#define FB_H    2560u
#define FB_ROW  (1600u * 4u)
/*
 * Crash telemetry mailbox: inside Display Reserved (0x9C000000+0x2300000) but
 * past the 0xFA0000 bytes of active scanout rows, so the panel never shows it
 * and arm_vm_init never reserves it. Survives warm reset; DarwinBoot prints it
 * at the top of the next hand-off screen. Same identity window as the panel:
 * anywhere the screen is writable, the mailbox is too.
 */
#ifndef MAILBOX_PA
#define MAILBOX_PA 0x9E100000ULL
#endif
#define MB_MAGIC   0x3150424455ULL /* 'DBP1' plus guard */
#define MB_LINES   40
#define MB_LINELEN 96

static volatile uint64_t *gMb;
static unsigned gMbLines;

static void
bp_mb_reset(void)
{
	volatile uint64_t *mb = (volatile uint64_t *)(uintptr_t)MAILBOX_PA;
	mb[0] = MB_MAGIC;
	mb[1] = 0;              /* seq */
	mb[2] = 0; mb[3] = 0; mb[4] = 0; /* esr elr far */
	mb[5] = 0;              /* line count */
	gMb = mb;
	gMbLines = 0;
}

static void
bp_mb_line(const char *s)
{
	volatile unsigned char *row;
	unsigned i, n;
	if (gMb == 0) return;
	n = (unsigned)gMb[5];
	if (n >= MB_LINES) {
		/* shift out the oldest line, keep the newest */
		volatile unsigned char *base = (volatile unsigned char *)(gMb + 6);
		for (i = 0; i < (MB_LINES - 1) * MB_LINELEN; i++)
			base[i] = base[i + MB_LINELEN];
		n = MB_LINES - 1;
		gMb[5] = n;
	}
	row = (volatile unsigned char *)(gMb + 6) + (size_t)n * MB_LINELEN;
	for (i = 0; i + 1 < MB_LINELEN && s[i]; i++) row[i] = (unsigned char)s[i];
	row[i] = 0;
	gMb[5] = n + 1;
	gMb[1] = gMb[1] + 1;
	__builtin_arm_dsb(3);
}

/* append one char to the newest mailbox line, opening a fresh one as needed */
static void
bp_mb_putc(char c)
{
	volatile unsigned char *base, *row;
	unsigned n, i;
	if (gMb == 0) return;
	n = (unsigned)gMb[5];
	if (n == 0) {
		if (gMb == 0) return;
		bp_mb_line("");
		n = (unsigned)gMb[5];
		if (n == 0) return;
	}
	base = (volatile unsigned char *)(gMb + 6);
	row = base + (size_t)(n - 1) * MB_LINELEN;
	for (i = 0; i + 1 < MB_LINELEN && row[i]; i++) ;
	if (c >= 0x20 && c < 0x7F) { row[i] = (unsigned char)c; row[i + 1] = 0; }
}

static void
bp_mb_note(uint64_t esr, uint64_t elr, uint64_t far)
{
	if (gMb == 0) return;
	gMb[2] = esr;
	gMb[3] = elr;
	gMb[4] = far;
	__builtin_arm_dsb(3);
}

#ifndef VM_WIMG_IO
#define VM_WIMG_IO 7 /* osfmk/arm/memory_types.h */
#endif

#define COLOR_BG 0x000000u
#define COLOR_FG 0xE8E8E8u
#define COLOR_EX 0xFF4040u /* exceptions */
#define COLOR_OK 0x40FF80u /* banner */

#define QUEUE_LINES 160
#define QUEUE_LEN   100

static volatile uint32_t *gFb;
static unsigned gWidth = FB_W, gHeight = FB_H, gRowBytes = FB_ROW;
static volatile int gActive;
/*
 * Reentrancy shield: if an exception arrives while we are mid-draw (for
 * example a fault through a booter mapping that did not survive the static
 * handover), the diagnostic must bail instead of faulting inside the handler.
 */
static volatile int gBusy;

static int
bp_acquire(void)
{
	unsigned spins = 0;
	while (__atomic_exchange_n(&gBusy, 1, __ATOMIC_ACQUIRE)) {
		if (++spins > 4000000u) return -1;
		__builtin_arm_yield();
	}
	return 1;
}

static void
bp_release(void)
{
	__atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
}

static volatile int gDrawing;
static unsigned gCol, gRow;          /* cell cursor */
static char gQueue[QUEUE_LINES][QUEUE_LEN];
static unsigned gQueueLines, gQueueCol;
static volatile unsigned gMapTried;

static void
bp_copy(char *dst, const char *src, unsigned cap)
{
	unsigned i = 0;
	while (i + 1 < cap && src[i]) { dst[i] = src[i]; i++; }
	dst[i] = 0;
}

static void
bp_puts(char *dst, unsigned cap, unsigned *pos, const char *s)
{
	while (*s && *pos + 1 < cap) dst[(*pos)++] = *s++;
}

static int
bp_str_eq(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return *a == *b;
}

static void
bp_put_hex(char *dst, unsigned cap, unsigned *pos, uint64_t v, int width)
{
	static const char digits[] = "0123456789abcdef";
	int i;
	for (i = width - 1; i >= 0; i--) {
		if (*pos + 1 < cap) dst[(*pos)++] = digits[(v >> (4 * i)) & 0xF];
	}
}

static void
bp_put_dec(char *dst, unsigned cap, unsigned *pos, uint64_t v)
{
	char tmp[21];
	int n = 0;
	if (v == 0) tmp[n++] = '0';
	while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
	while (n && *pos + 1 < cap) dst[(*pos)++] = tmp[--n];
}

/* Queue an entry before the framebuffer exists. */
static void
bp_queue(const char *line)
{
	unsigned pos = 0;
	if (gQueueLines >= QUEUE_LINES) {
		/* Circular overwrite, keeping the newest entries. */
		unsigned i;
		for (i = 1; i < QUEUE_LINES; i++) bp_copy(gQueue[i - 1], gQueue[i], QUEUE_LEN);
		gQueueLines = QUEUE_LINES - 1;
	}
	bp_puts(gQueue[gQueueLines], QUEUE_LEN, &pos, line);
	gQueue[gQueueLines][pos] = 0;
	gQueueLines++;
	gQueueCol = 0;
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
	if (ch >= 0x20 && (ch - 0x20) < (sizeof bpDiagFont / sizeof bpDiagFont[0]))
		bits = bpDiagFont[ch - 0x20];
	for (j2 = 0; j2 < GLYPH_H * scale; j2++) {
		line = (volatile uint32_t *)((uintptr_t)gFb +
		    (uintptr_t)(y0 + j2) * gRowBytes + (uintptr_t)x0 * 4);
		for (gx = 0; gx < GLYPH_W * scale; gx++) line[gx] = COLOR_BG;
	}
	for (gy = 0; gy < 12; gy++) {
		unsigned long long data = (gy < 6) ? ((bits >> 32) >> (gy * 5))
		                                   : ((bits & 0xFFFFFFFFULL) >> ((gy - 6) * 5));
		if (!data) continue;
		for (gx = 0; gx < 5; gx++) {
			if (!((data >> gx) & 1ULL)) continue;
			for (dy = 0; dy < scale; dy++) {
				line = (volatile uint32_t *)((uintptr_t)gFb +
				    (uintptr_t)(y0 + gy * scale + dy) * gRowBytes +
				    (uintptr_t)(x0 + gx * scale) * 4);
				for (dx = 0; dx < scale; dx++) line[dx] = color;
			}
		}
	}
}

static void
bp_draw_cell(unsigned x0, unsigned y0, unsigned char ch, unsigned color)
{
	bp_draw_cell_s(x0, y0, ch, color, SCALE);
}

static void
bp_fill_row_band(unsigned y0, unsigned height)
{
	unsigned y, x;
	int owner = 0;
	if (gDrawing) return; /* called from a guarded path already */
	__atomic_store_n(&gDrawing, 1, __ATOMIC_RELAXED);
	owner = 1;
	for (y = 0; y < height; y++) {
		volatile uint32_t *line = (volatile uint32_t *)((uintptr_t)gFb + (uintptr_t)(y0 + y) * gRowBytes);
		for (x = 0; x < gWidth; x++) line[x] = COLOR_BG;
	}
	__builtin_arm_dsb(3);
	if (owner) __atomic_store_n(&gDrawing, 0, __ATOMIC_RELAXED);
}

static void
bp_newline(void)
{
	static int capped;
	gCol = 0;
	gRow++;
	if ((gRow + 1) * GLYPH_H * SCALE >= gHeight) {
		/*
		 * Freeze at the bottom row: the last painted line is the death
		 * marker and must never be overwritten by a wrap cycle.
		 */
		if (!capped) { capped = 1; bp_mb_line("!! SCREEN CAP HIT"); }
		gRow = (gHeight - GLYPH_H * SCALE - 2) / (GLYPH_H * SCALE);
	}
}

static void
bp_draw_text(const char *s, unsigned color)
{
	unsigned x, y;
	if (!gActive || !gFb || gDrawing) return;
	__atomic_store_n(&gDrawing, 1, __ATOMIC_RELAXED);
	for (; *s; s++) {
		char c = *s;
		if (c == '\n') { bp_newline(); continue; }
		if (c < 0x20 || c == 0x7F) c = '.';
		x = gCol * GLYPH_W * SCALE;
		y = gRow * GLYPH_H * SCALE;
		if (x + GLYPH_W * SCALE >= gWidth) bp_newline();
		x = gCol * GLYPH_W * SCALE;
		y = gRow * GLYPH_H * SCALE;
		bp_draw_cell(x, y, (unsigned char)c, color);
		gCol++;
	}
	__builtin_arm_dsb(3);
	__atomic_store_n(&gDrawing, 0, __ATOMIC_RELAXED);
}

/*
 * Photo-proof channel: the most recent line is re-echoed twice as large in a
 * fixed bottom band, so whichever line the boot dies on, that line occupies
 * the biggest glyphs on the panel (readable even from a blurry photo).
 */
#define ECHO_SCALE 9u
#define ECHO_ROWS  2u
#define ECHO_COLS  28u
#define ECHO_Y     (FB_H - ECHO_ROWS * GLYPH_H * ECHO_SCALE - 4u)

static void
bp_echo(const char *text)
{
	unsigned r, i, x, y;
	if (!gActive || !gFb) return;
	{
		unsigned j, k;
		for (j = 0; j < ECHO_ROWS * GLYPH_H * ECHO_SCALE; j++) {
			volatile uint32_t *ln = (volatile uint32_t *)((uintptr_t)gFb +
			    (uintptr_t)(ECHO_Y + j) * gRowBytes);
			for (k = 0; k < gWidth; k++) ln[k] = COLOR_BG;
		}
	}
	for (r = 0; r < ECHO_ROWS; r++) {
		y = ECHO_Y + r * GLYPH_H * ECHO_SCALE;
		for (i = 0; i < ECHO_COLS; i++) {
			unsigned idx = r * ECHO_COLS + i;
			char c = (idx < 60 && text[idx]) ? text[idx] : 0;
			if (!c) break;
			x = 8 + i * GLYPH_W * ECHO_SCALE;
			bp_draw_cell_s(x, y, (unsigned char)c, COLOR_EX, ECHO_SCALE);
		}
	}
	__builtin_arm_dsb(3);
}

static void
bp_line(const char *text, unsigned color)
{
	if (gActive) {
		int got = bp_acquire();
		bp_draw_text(text, color);
		bp_newline();
		bp_echo(text);
		if (got > 0) bp_release();
	} else {
		bp_queue(text);
	}
}

#if defined(__aarch64__)
#define BP_RSR64(name) __builtin_arm_rsr64(name)
#else
#define BP_RSR64(name) 0ULL
#endif

/*
 * Read-only walk of the live TTBR0 regime looking for an identity mapping of
 * the framebuffer PA. Zero side effects: on a donor boot PT (iBoot style,
 * low PA identity-mapped) this finds 0x9C000000 directly and we never need
 * io_map at all. 4K granule only; bounded to 8 table hops.
 */
static int
bp_walk_identity(uintptr_t pa)
{
	uint64_t tcr = BP_RSR64("tcr_el1");
	uint64_t ttbr = BP_RSR64("ttbr0_el1");
	unsigned t0sz, va_bits, n, level, shift, i;
	uint64_t desc, *table;
	if (tcr == 0) return 0;                    /* host smoke or unreadable */
	if (((tcr >> 23) & 1u) != 0) return 0;     /* EPD0: TTBR0 disabled */
	if (((tcr >> 22) & 3u) != 0) return 0;     /* TG0 != 4K */
	t0sz = (unsigned)(tcr & 0x3F);
	if (t0sz > 39 || t0sz < 16) return 0;
	va_bits = 64 - t0sz;
	if (pa >> va_bits) return 0;
	n = (va_bits - 12 + 8) / 9;                /* levels in use */
	if (n < 1 || n > 4) return 0;
	level = 4 - n;
	desc = ttbr & 0x0000FFFFFFFFFFFFULL & ~0xFFFULL;
	if (desc == 0) return 0;                    /* no root table: never deref */
	for (i = 0; i < 8 && level <= 3; i++) {
		shift = (level == 0) ? 39u : (30u - 9u * (level - 1));
		table = (uint64_t *)(uintptr_t)desc;
		desc = table[(pa >> shift) & 511u];
		if ((desc & 1u) == 0) return 0;        /* invalid */
		if ((desc & 2u) != 0) {                /* table: descend */
			desc &= 0x0000FFFFFFFFF000ULL;
			level++;
			continue;
		}
		return 1;                              /* block/page leaf: mapped */
	}
	return 0;
}

/*
 * io_map() takes its booter branch (virtual_space_start + pmap_map_bd, no kmem
 * dependency) while startup_phase < STARTUP_SUB_KMEM, and its kmem branch
 * after; ml_io_map_unmappable wraps both. Two attempts total (init and start);
 * never retried after failure to stay side-effect free.
 */
static int
bp_map_fb(int allow_iomap)
{
	vm_offset_t va;
	if (gFb != 0) return 1;
	if (bp_walk_identity((uintptr_t)FB_PA)) {
		/* boot PT (dagu-bootpt-fb.patch) already maps the panel 1:1 */
		gFb = (volatile uint32_t *)(uintptr_t)FB_PA;
		return 1;
	}
	if (!allow_iomap) return 0;   /* pmap_bootstrap not done: io_map would panic */
	if (gMapTried >= 2) return 0;
	gMapTried++;
	va = ml_io_map_unmappable((vm_offset_t)FB_PA, (vm_size_t)FB_SIZE, VM_WIMG_IO);
	if (va == 0) return 0;
	gFb = (volatile uint32_t *)va;
	return 1;
}

static void
bp_flush_queue(void)
{
	unsigned i;
	unsigned lines = gQueueLines;
	for (i = 0; i < lines; i++) { bp_draw_text(gQueue[i], COLOR_FG); bp_newline(); }
	/* Re-queue nothing; the log is now live. */
	gQueueLines = 0;
	gQueueCol = 0;
}

static void
bp_bring_up(const char *tag, int allow_iomap)
{
	if (gActive) return;
	if (!bp_map_fb(allow_iomap)) {
		bp_queue("DAGU-BP fb map failed (both windows)");
		return;
	}
	__atomic_store_n(&gActive, 1, __ATOMIC_RELEASE);
	bp_mb_reset();
	bp_mb_line(tag && tag[0] ? tag : "bring_up");
	bp_acquire();
	bp_fill_row_band(0, gHeight);
	/*
	 * Geometry self-test: three saturated horizontal bands. If the identity
	 * mapping and the 6400-byte pitch are right, the screen shows clean
	 * red/green/blue stripes stacked at the top; anything else (offset
	 * diagonals, wrong colors, no bands) localises the addressing bug.
	 */
	bp_fill_row_band(0, 200);            /* keep black baseline */
	{
		static const unsigned bands[3] = {0xFF0000u, 0x00FF00u, 0x0000FFu};
		unsigned b, y, x;
		for (b = 0; b < 3; b++) {
			for (y = 220 + b * 200; y < 220 + b * 200 + 180 && y < gHeight; y++) {
				volatile uint32_t *line = (volatile uint32_t *)
				    ((uintptr_t)gFb + (uintptr_t)y * gRowBytes);
				for (x = 0; x < gWidth; x++) line[x] = bands[b];
			}
		}
		__builtin_arm_dsb(3);
	}
	gCol = 0; gRow = 760 / (GLYPH_H * SCALE);
	bp_draw_text("XNU DAGU BOOT PROGRESS\n", COLOR_OK);
	if (tag && tag[0]) { bp_draw_text(tag, COLOR_FG); bp_newline(); }
	{
		/* iso_font sanity: a zero glyph table would clear-and-show-nothing,
		 * exactly the bp5 symptom; report it to the mailbox either way. */
		unsigned i, nonzero = 0;
		for (i = 0; i < 256 * 16; i++) nonzero |= iso_font[i];
		bp_mb_line(nonzero ? "iso_font ok" : "iso_font ALL ZERO");
		bp_draw_text(nonzero ? "[iso_font ok]\n" : "[iso_font ZERO]\n", COLOR_FG);
	}
	bp_flush_queue();
	bp_release();
}

void
boot_progress_init(void)
{
	/*
	 * arm_init.c:371 context: BEFORE arm_vm_init, so pmap_bootstrap has not
	 * run yet (virtual_space_start/ttep are set by it) and io_map's booter
	 * branch would hit pmap.c's panic("pmap_map_bd") on a NULL pte. bp2 died
	 * exactly this way. Queue only; the first legal map point is the
	 * arm_vm_init-returned stage hook below.
	 */
	bp_queue("DAGU-BP init");
	bp_bring_up("init: identity walk", 0);
}

void
boot_progress_start(void)
{
	bp_queue("DAGU-BP start");
	bp_bring_up("start: kernel bootstrap", 1);
}

int
boot_progress_active(void)
{
	return __atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
}

void
boot_progress_bind(uintptr_t base, unsigned width, unsigned height,
    unsigned rowbytes, unsigned depth)
{
	/*
	 * video_console hands us its own view of the console framebuffer. Only
	 * adopt a BGRX panel with a sane pitch; our own mapping stays otherwise.
	 */
	if (base == 0 || depth != 32 || width < 64 || height < 64 || rowbytes < width * 4) return;
	if (!gActive) {
		if (gFb) gFb = 0; /* VC remapped; drop any earlier attempt */
	}
	gWidth = width; gHeight = height; gRowBytes = rowbytes;
	if (!gActive) {
		gFb = (volatile uint32_t *)base;
		__atomic_store_n(&gActive, 1, __ATOMIC_RELEASE);
		gCol = 0; gRow = 0;
		bp_fill_row_band(0, gHeight);
		bp_draw_text("XNU DAGU BOOT PROGRESS (bind)\n", COLOR_OK);
		bp_flush_queue();
	}
}

void
boot_progress_putc(char c)
{
	if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
		char *tail;
		unsigned n;
		if (c == '\n') { bp_queue(""); return; }
		if (gQueueLines == 0) {
			if (gQueueLines < QUEUE_LINES) { gQueue[gQueueLines][0] = 0; gQueueLines++; }
		}
		tail = gQueue[gQueueLines ? gQueueLines - 1 : 0];
		for (n = 0; tail[n]; n++) ;
		if (n + 1 < QUEUE_LEN) { tail[n] = c; tail[n + 1] = 0; }
		return;
	}
	/*
	 * kprintf flood: RAM mailbox only. The panel stays reserved for our own
	 * stage lines (few, readable, frozen at the last one); the full console
	 * text remains recoverable from the 0x9E100000 mailbox transcript.
	 */
	if (gMb != 0) {
		if (c == '\n') bp_mb_line("");
		else bp_mb_putc(c);
	}
}

void
boot_progress_stage(const char *msg)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	/*
	 * First map-legal moment: pmap_bootstrap ran inside arm_vm_init. XNU's
	 * own earliest booter io_maps (serial) happen just after this point.
	 */
	if (gActive) bp_mb_line(msg ? msg : "");
	if (!gActive && msg && (bp_str_eq(msg, "arm_vm_init returned") ||
	    bp_str_eq(msg, "arm_vm_init enter"))) {
		bp_queue(msg);
		bp_bring_up(bp_str_eq(msg, "arm_vm_init enter") ? "enter: identity walk"
		    : "post-vm first map", bp_str_eq(msg, "arm_vm_init enter") ? 0 : 1);
		return;
	}
	if (msg) bp_puts(buf, sizeof buf, &pos, msg);
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

void
boot_progress_process_stage(int pid, const char *name, const char *msg)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	bp_puts(buf, sizeof buf, &pos, "proc ");
	bp_puts(buf, sizeof buf, &pos, name ? name : "?");
	bp_puts(buf, sizeof buf, &pos, "[");
	bp_put_dec(buf, sizeof buf, &pos, (uint64_t)(unsigned)pid);
	bp_puts(buf, sizeof buf, &pos, "] ");
	if (msg) bp_puts(buf, sizeof buf, &pos, msg);
	buf[pos] = 0;
	bp_line(buf, COLOR_FG);
}

/*
 * Kernel-mode synchronous abort (the handle_kernel_abort funnel in sleh.c).
 * During the bring-up window this is the single most likely death site, so
 * the line goes out both queued and, when possible, live on screen.
 */
void
boot_progress_kabort(uint32_t esr, uint64_t elr, uint64_t far)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	bp_puts(buf, sizeof buf, &pos, "!! KABORT esr ");
	bp_put_hex(buf, sizeof buf, &pos, esr, 8);
	bp_puts(buf, sizeof buf, &pos, " pc ");
	bp_put_hex(buf, sizeof buf, &pos, elr, 16);
	bp_puts(buf, sizeof buf, &pos, " far ");
	bp_put_hex(buf, sizeof buf, &pos, far, 16);
	buf[pos] = 0;
	__atomic_store_n(&gActive, 0, __ATOMIC_RELAXED);
	bp_queue(buf);
	bp_mb_note((uint64_t)esr, elr, far);
}

void
boot_progress_irq(uint64_t esr, uint64_t elr, uint64_t far)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	bp_puts(buf, sizeof buf, &pos, "!! SYNC esr ");
	bp_put_hex(buf, sizeof buf, &pos, esr, 16);
	bp_puts(buf, sizeof buf, &pos, " elr ");
	bp_put_hex(buf, sizeof buf, &pos, elr, 16);
	bp_puts(buf, sizeof buf, &pos, " far ");
	bp_put_hex(buf, sizeof buf, &pos, far, 16);
	buf[pos] = 0;
	bp_line(buf, COLOR_EX);
}

void
boot_progress_user_abort(void *state, unsigned type, uint64_t esr)
{
	char buf[QUEUE_LEN];
	unsigned pos = 0;
	(void)state;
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
	bp_puts(buf, sizeof buf, &pos, "CRIT ");
	if (text && capacity) bp_puts(buf, sizeof buf, &pos, text);
	(void)pid;
	buf[pos] = 0;
	bp_line(buf, COLOR_EX);
}

void
boot_progress_poll(void)
{
	/* Nothing periodic to do in the self-contained renderer. */
}
