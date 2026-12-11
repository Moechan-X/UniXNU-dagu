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

/* osfmk/console/iso_font.c, linked through video_console.o. */
extern unsigned char iso_font[256 * 16];
#define GLYPH_W 8
#define GLYPH_H 16
#define SCALE 2u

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

/* Row-major paint; kept branch-cheap. */
static void
bp_draw_cell(unsigned x0, unsigned y0, unsigned char ch, unsigned color)
{
	unsigned row, col, sy, sx;
	for (row = 0; row < GLYPH_H; row++) {
		unsigned char bits = iso_font[(unsigned)ch * GLYPH_H + row];
		if (!bits) continue;
		for (col = 0; col < GLYPH_W; col++) {
			if (!(bits & (0x80 >> col))) continue;
			for (sy = 0; sy < SCALE; sy++) {
				uintptr_t p = (uintptr_t)x0 + (col * SCALE) * 4;
				volatile uint32_t *line;
				for (sx = 0; sx < SCALE; sx++) {
					line = (volatile uint32_t *)((uintptr_t)gFb +
					    (uintptr_t)(y0 + row * SCALE + sy) * gRowBytes + p + (uintptr_t)sx * 4);
					*line = color;
				}
			}
		}
	}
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
	gCol = 0;
	gRow++;
	if (gRow * GLYPH_H * SCALE >= gHeight) {
		gRow = 0; /* wrap over the top instead of a 16MB scroll copy */
		if (gFb) bp_fill_row_band(0, gHeight);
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

static void
bp_line(const char *text, unsigned color)
{
	if (gActive) {
		bp_draw_text(text, color);
		bp_newline();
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
	{
		if (gDrawing) return; /* exception during a draw must not recurse */
		__atomic_store_n(&gDrawing, 1, __ATOMIC_RELAXED);
		{
			char ch = c;
			if (ch < 0x20 || ch == 0x7F) ch = (ch == '\n') ? ch : '.';
			if (ch == '\n') { bp_newline(); }
			else if (ch == '\r') { gCol = 0; }
			else {
				if (gCol * GLYPH_W * SCALE + GLYPH_W * SCALE >= gWidth) bp_newline();
				bp_draw_cell(gCol * GLYPH_W * SCALE, gRow * GLYPH_H * SCALE, (unsigned char)ch, COLOR_FG);
				gCol++;
			}
		}
		__atomic_store_n(&gDrawing, 0, __ATOMIC_RELAXED);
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
	bp_line(buf, COLOR_EX);
	bp_mb_note((uint64_t)esr, elr, far);
	/* A dying kernel keeps scheduling aborts; do not loop the framebuffer. */
	__atomic_store_n(&gActive, 0, __ATOMIC_RELAXED);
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
