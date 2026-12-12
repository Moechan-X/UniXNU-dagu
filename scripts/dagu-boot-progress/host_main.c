/* Host smoke test for BootProgress.c (bp12).
 *
 * The renderer maps nothing: every paint goes through the identity mapping
 * in the fake start.s bootstrap tables, switching TTBR0 to their root for
 * the paint when it is on some other root. Built with -DBP_HOST_TEST=1 the
 * stand-in TTBR0/TCR walk the whole life cycle on x86: boot root -> kernel's
 * own root -> user pmap roots, a view that goes away and comes back, a held
 * lock, deaths on either side. The panel is real memory at 0x9C000000, so
 * the text is read back glyph by glyph. Without the define it is the
 * no-register build: no root is ever recorded and no hook may paint.
 *
 * usage: smoke.exe <scenario> */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef far /* windows.h: the renderer names a parameter "far" */
#undef near

#include <machine/machine_routines.h>

#if defined(BP_HOST_TEST)
uint64_t bp_host_tcr = 0, bp_host_ttbr0 = 0;
unsigned bp_host_ttbr0_writes = 0;
#endif

/* pexpert/arm/pe_kprintf.c owns this; the renderer arms it in boot_progress_init() */
void (*PE_kputc)(char);

#define BOOT_ROOT_EXTRA 1ULL /* CnP-style low bits: masked off by the renderer */
#define KERNEL_ROOT     (0x31415000ULL | 1ULL)
#define USER_ROOT       0x002A000012341000ULL /* an ASID in the upper half */

#include "BootProgress.c"

/* ---- fake start.s bootstrap tables and the panel ---- */
static __declspec(align(4096)) uint64_t fakeL1[512];
static __declspec(align(4096)) uint64_t fakeL2[512];
static unsigned char *fb; /* the identity view */
static int fails, checks;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void
setup(void)
{
	unsigned i;
	fb = VirtualAlloc((LPVOID)(uintptr_t)0x9C000000ULL, (SIZE_T)FB_SIZE,
	    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!fb) {
		printf("FAIL: VirtualAlloc error %lu\n", GetLastError());
		exit(2);
	}
	memset(fb, 0, (size_t)FB_SIZE);
	/* L1[2] -> L2, then eighteen 2MB blocks from 0x9C000000 (dagu-bootpt-fb.patch) */
	fakeL1[(FB_PA >> 30) & 511] = (uint64_t)(uintptr_t)fakeL2 | 3; /* third gigabyte */
	for (i = 0; i < 18; i++) {
		fakeL2[224 + i] = (FB_PA + ((uint64_t)i << 21)) | 1 | (1ULL << 10) | (1ULL << 6);
	}
#if defined(BP_HOST_TEST)
	bp_host_tcr = 25; /* T0SZ=25: 39-bit VA, 4K granule, TTBR0 on */
	bp_host_ttbr0 = (uint64_t)(uintptr_t)fakeL1 | BOOT_ROOT_EXTRA;
#endif
}

static int
px(unsigned x, unsigned y)
{
	uint32_t v;
	memcpy(&v, fb + (size_t)y * FB_ROW + (size_t)x * 4, 4);
	return v != 0;
}

/* Read one cell back through the glyph table: renders and decodes share the
 * table, so a '?' means ink that is not a glyph (a torn cell). */
static char
decode_cell(unsigned x0, unsigned y0, unsigned scale)
{
	unsigned long long bits = 0;
	unsigned gy, gx, i;
	for (gy = 0; gy < 12; gy++) {
		for (gx = 0; gx < 5; gx++) {
			if (px(x0 + gx * scale + scale / 2, y0 + gy * scale + scale / 2)) {
				bits |= 1ULL << ((gy < 6 ? 32u : 0u) + (gy % 6) * 5 + gx); /* same layout as bp_draw_cell_s */
			}
		}
	}
	if (!bits) {
		return ' ';
	}
	for (i = 1; i < 96; i++) {
		if (bpDiagFont[i] == bits) {
			return (char)(0x20 + i);
		}
	}
	return '?';
}

static char rows[44][80];
static char echo[80];

static void
decode_all(void)
{
	unsigned r, col, n, i;
	for (r = 0; r <= LAST_ROW; r++) {
		n = 0;
		for (col = 0; col < FB_W / CELL_W && n + 1 < sizeof rows[r]; col++) {
			rows[r][n++] = decode_cell(col * CELL_W, r * CELL_H, SCALE);
		}
		while (n && rows[r][n - 1] == ' ') {
			n--;
		}
		rows[r][n] = 0;
	}
	n = 0;
	for (r = 0; r < ECHO_ROWS; r++) {
		for (i = 0; i < ECHO_COLS && n + 1 < sizeof echo; i++) {
			echo[n++] = decode_cell(8 + i * GLYPH_W * ECHO_SCALE,
			    ECHO_Y + r * GLYPH_H * ECHO_SCALE, ECHO_SCALE);
		}
	}
	while (n && echo[n - 1] == ' ') {
		n--;
	}
	echo[n] = 0;
}

static void
dump(void)
{
	unsigned r;
	decode_all();
	for (r = 0; r <= LAST_ROW; r++) {
		if (rows[r][0]) {
			printf("  row %2u |%s|\n", r, rows[r]);
		}
	}
	printf("  echo    |%s|\n", echo);
}

#define ROW(r, want)     CHECK(strcmp(rows[r], (want)) == 0, "row %u is |%s|, want |%s|", (r), rows[r], (want))
#define ECHO(want)       CHECK(strcmp(echo, (want)) == 0, "echo is |%s|, want |%s|", echo, (want))

static const char *const panic_msg = "Unsupported memory configuration 100000000";

static void
feed_panic(void)
{
	/* consdebug_putc() hands the formatted message to the console hook and
	 * to PE_kputc: both are ours, so the transcript sees it twice. */
	unsigned pass;
	for (pass = 0; pass < 2; pass++) {
		const char *p;
		for (p = panic_msg; *p; p++) {
			boot_progress_putc(*p);
		}
	}
}

/* The first hooks: frame, "DAGU-BP init", two arm_vm_init() lines. */
static void
early_lines(void)
{
	boot_progress_init();
	boot_progress_stage("arm_vm_init enter");
	boot_progress_stage("arm_vm_init: kernel tables built");
}

static void
scen_boot(void)
{
	unsigned k;
	early_lines();
	CHECK(gActive == 1, "active after init");
	CHECK(gFramed == 1, "framed by init()");
	CHECK(PE_kputc == boot_progress_putc, "PE_kputc is armed from init() on");
	CHECK(gFb == 0, "the panel address is dropped outside a paint");
	decode_all();
	ROW(0, "XNU DAGU BOOT PROGRESS");
	ROW(1, "DAGU-BP init");
	ROW(2, "arm_vm_init enter");
	ROW(3, "arm_vm_init: kernel tables built");
	ROW(4, "");
	ECHO("arm_vm_init: kernel tables built");
	boot_progress_irq(1, 2, 3);
	boot_progress_irq(1, 2, 3);
	k = gIrqs;
	CHECK(k == 2, "sleh_irq hook counts and does not paint (%u)", k);
	boot_progress_process_stage(1, "launchd", "exec probe"); /* linked from kern_exec.c */
	/* the console flood is transcript only */
	for (k = 0; k < 4000; k++) {
		boot_progress_putc((char)('a' + (k % 26)));
		if (k % 40 == 39) {
			boot_progress_putc('\n');
		}
	}
	boot_progress_bind((uintptr_t)0xdead0000ULL, FB_W, FB_H, FB_ROW, 32);
	decode_all();
	ROW(4, "proc launchd[1] exec probe");
	CHECK(gBorrows == 0, "nothing borrowed while TTBR0 is the bootstrap root (%u)", gBorrows);
	CHECK(gViewFails == 0, "every paint found the view (%u misses)", gViewFails);
#if defined(BP_HOST_TEST)
	CHECK(bp_host_ttbr0_writes == 0, "no TTBR0 write while the root is ours (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_walk_identity(FB_PA), "walk finds the panel block");
	CHECK(!bp_walk_identity(FB_PA + (18ULL << 21)), "walk rejects past the 18 blocks");
	bp_host_tcr |= 1u << 7;
	CHECK(!bp_walk_identity(FB_PA), "walk honours EPD0");
	bp_host_tcr &= ~(1u << 7);
	bp_host_tcr |= 1u << 14;
	CHECK(!bp_walk_identity(FB_PA), "walk honours TG0");
	bp_host_tcr &= ~(uint64_t)(1u << 14);
	/* a paint never trusts a view it did not just walk */
	fakeL2[224] = (0x8C000000ULL) | 1 | (1ULL << 10) | (1ULL << 6);
	boot_progress_stage("bad leaf");
	decode_all();
	ROW(4, "proc launchd[1] exec probe"); /* bad leaf not painted: the walk rejects a leaf that is not identity */
	CHECK(gViewFails == 1, "the miss is counted (%u)", gViewFails);
	fakeL2[224] = FB_PA | 1 | (1ULL << 10) | (1ULL << 6);
	boot_progress_stage("good again");
	decode_all();
	ROW(5, "bad leaf");
	ROW(6, "VM: back on a view after 1 missed paints");
	ROW(7, "good again");
	CHECK(gViewFails == 0, "the miss counter is spent (%u)", gViewFails);
	CHECK(bp_host_ttbr0_writes == 0, "still no TTBR0 write (%u writes)", bp_host_ttbr0_writes);
#endif
}

#if defined(BP_HOST_TEST)
/* arm_vm_init() moves TTBR0 off the bootstrap tables: every paint borrows them. */
static void
scen_borrow(void)
{
	early_lines();
	bp_host_ttbr0 = KERNEL_ROOT;
	bp_host_ttbr0_writes = 0;
	boot_progress_stage("arm_vm_init: TTBR0 dropped");
	CHECK(bp_host_ttbr0_writes == 2, "one borrow: switch and switch back (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	CHECK(gFb == 0, "the panel address is dropped outside a paint");
	CHECK(gBorrows == 1, "one borrowed paint (%u)", gBorrows);
	decode_all();
	ROW(4, "VM: bootstrap tables borrowed");
	ROW(5, "arm_vm_init: TTBR0 dropped");
	ROW(6, "");
	ECHO("arm_vm_init: TTBR0 dropped");
	boot_progress_stage("arm_vm_init: auxkc done");
	boot_progress_stage("arm_vm_init: pmap_bootstrap enter");
	CHECK(bp_host_ttbr0_writes == 6, "one borrow per line, no second tag (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	CHECK(gBorrows == 3, "three borrowed paints (%u)", gBorrows);
	decode_all();
	ROW(6, "arm_vm_init: auxkc done");
	ROW(7, "arm_vm_init: pmap_bootstrap enter");
	/* hooks that never paint */
	boot_progress_irq(1, 2, 3);
	for (unsigned k = 0; k < 400; k++) {
		boot_progress_putc('x');
	}
	boot_progress_bind(0, 0, 0, 0, 0);
	CHECK(bp_host_ttbr0_writes == 6, "transcript hooks do not touch TTBR0 (%u writes)", bp_host_ttbr0_writes);
	boot_progress_start();
	boot_progress_stage("arm_vm_init returned");
	CHECK(bp_host_ttbr0_writes == 10, "start() and the next stage borrow too (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	decode_all();
	ROW(8, "DAGU-BP start");
	ROW(9, "arm_vm_init returned");
	ROW(10, "");
	ECHO("arm_vm_init returned");
	/* back on the bootstrap root: live again, no borrow, no tag */
	bp_host_ttbr0 = (uint64_t)(uintptr_t)fakeL1 | BOOT_ROOT_EXTRA;
	bp_host_ttbr0_writes = 0;
	boot_progress_stage("live again");
	CHECK(bp_host_ttbr0_writes == 0, "no write once the root is ours again (%u writes)", bp_host_ttbr0_writes);
	decode_all();
	ROW(10, "live again");
}

/* A user thread: TTBR0 holds a user pmap root with its ASID. It comes back bit for bit. */
static void
scen_user(void)
{
	early_lines();
	bp_host_ttbr0 = USER_ROOT;
	bp_host_ttbr0_writes = 0;
	boot_progress_stage("bsd_init enter");
	boot_progress_exit(1, "launchd", 9, 2, 0);
	CHECK(bp_host_ttbr0_writes == 4, "one borrow per line (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == USER_ROOT, "the user root, ASID included, is restored exactly");
	decode_all();
	ROW(4, "VM: bootstrap tables borrowed");
	ROW(5, "bsd_init enter");
	ROW(6, "exit launchd code 1 sig 9 st 00000002");
	ECHO("exit launchd code 1 sig 9 st 00000002");
}

/*
 * The view goes away (the tables no longer map the panel): lines wait, are
 * flushed in order, and the gap is accounted for by the next paint.
 */
static void
scen_noview(void)
{
	early_lines();
	bp_host_ttbr0_writes = 0;
	fakeL2[224] = 0; /* the panel block is gone */
	boot_progress_stage("one");
	boot_progress_stage("two");
	boot_progress_stage("three");
	CHECK(gQueueLines == 3, "three lines wait (%u)", gQueueLines);
	CHECK(gViewFails == 3, "three misses (%u)", gViewFails);
	CHECK(bp_host_ttbr0_writes == 0, "a miss on the live root changes nothing (%u writes)", bp_host_ttbr0_writes);
	decode_all();
	ROW(4, "");
	fakeL2[224] = FB_PA | 1 | (1ULL << 10) | (1ULL << 6);
	boot_progress_stage("four");
	CHECK(gQueueLines == 0, "the queue is drained (%u)", gQueueLines);
	CHECK(gBorrows == 0, "no borrow on the live root (%u)", gBorrows);
	decode_all();
	ROW(4, "one");
	ROW(5, "two");
	ROW(6, "three");
	ROW(7, "VM: back on a view after 3 missed paints");
	ROW(8, "four");
	ROW(9, "");
	ECHO("four");
	CHECK(gViewFails == 0, "the miss counter is spent (%u)", gViewFails);
	/* the same on a borrowed view: each miss puts TTBR0 back first */
	bp_host_ttbr0 = KERNEL_ROOT;
	bp_host_ttbr0_writes = 0;
	fakeL2[224] = 0;
	boot_progress_stage("five");
	boot_progress_stage("six");
	CHECK(gQueueLines == 2, "two lines wait (%u)", gQueueLines);
	CHECK(gViewFails == 2, "two misses (%u)", gViewFails);
	CHECK(bp_host_ttbr0_writes == 4, "each miss puts TTBR0 back (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	CHECK(gBorrows == 0, "a failed walk is not a borrow (%u)", gBorrows);
	fakeL2[224] = FB_PA | 1 | (1ULL << 10) | (1ULL << 6);
	boot_progress_stage("seven");
	CHECK(gQueueLines == 0, "the queue is drained (%u)", gQueueLines);
	CHECK(gBorrows == 1, "the first borrow is announced (%u)", gBorrows);
	decode_all();
	ROW(9, "five");
	ROW(10, "six");
	ROW(11, "VM: bootstrap tables borrowed");
	ROW(12, "VM: back on a view after 2 missed paints");
	ROW(13, "seven");
	ROW(14, ""); /* the lines that waited, why they waited, then the new one */
	ECHO("seven");
	CHECK(bp_host_ttbr0_writes == 6, "one more borrow (%u writes)", bp_host_ttbr0_writes);
	CHECK(gViewFails == 0, "the miss counter is spent (%u)", gViewFails);
}

/* The lock is held (a painter died mid-stroke, or another CPU is painting). */
static void
scen_lock(void)
{
	early_lines();
	__atomic_store_n(&gBusy, 1, __ATOMIC_RELEASE);
	boot_progress_stage("held 1");
	boot_progress_stage("held 2");
	CHECK(gQueueLines == 2, "two lines wait for the lock (%u)", gQueueLines);
	decode_all();
	ROW(4, "");
	__atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
	boot_progress_stage("free");
	CHECK(gQueueLines == 0, "drained (%u)", gQueueLines);
	decode_all();
	ROW(4, "held 1");
	ROW(5, "held 2");
	ROW(6, "free");
	ECHO("free");
	/* a death does not wait for the lock */
	__atomic_store_n(&gBusy, 1, __ATOMIC_RELEASE);
	boot_progress_kabort(0x96000005u, 0xfffffff007a1b2c4ULL, 0x9c000123ULL);
	CHECK(gDead == 1, "the certificate was painted over a held lock");
	decode_all();
	ROW(1, "!! KABORT far 000000009c000123 esr 96000005");
	ROW(2, "!! KABORT pc fffffff007a1b2c4");
	__atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
	CHECK(gBusy == 0, "the lock is released after a death");
}

/* The first kernel-mode synchronous exceptions are logged, no more. */
static void
scen_faults(void)
{
	unsigned k;
	early_lines();
	boot_progress_fault(0x96000005u, 0x9c000123ULL, 0xfffffff0073f1234ULL, 0x800003c5ULL);
	boot_progress_fault(0x96000004u, 0xfffffff007400000ULL, 0xfffffff0073f1000ULL, 0x800003c4ULL); /* EL1t */
	boot_progress_fault(0x92000047u, 0x1000ULL, 0x100000000ULL, 0x80000000ULL); /* EL0t: a user fault */
	boot_progress_fault(0x96000005u, 0x1000ULL, 0xfffffff0073f1004ULL, 0x800003c5ULL);
	boot_progress_fault(0x9600004cULL, 0xdead0000ULL, 0xfffffff0073f1008ULL, 0x800003c5ULL);
	boot_progress_fault(0x96000005u, 0x2000ULL, 0xfffffff0073f100cULL, 0x800003c5ULL);
	boot_progress_fault(0x3c0000aaULL, 0, 0xfffffff007275c10ULL, 0x800003c5ULL); /* a brk: the debugger trap */
	CHECK(gFaults == 4, "four faults logged (%u)", gFaults);
	CHECK(gDead == 0, "a fault is not a death");
	decode_all();
	ROW(4, "!! FAULT esr 96000005 far 000000009c000123");
	ROW(5, "!! FAULT pc fffffff0073f1234 ec 25");
	ROW(6, "!! FAULT esr 96000004 far fffffff007400000");
	ROW(7, "!! FAULT pc fffffff0073f1000 ec 25");
	ROW(8, "!! FAULT esr 96000005 far 0000000000001000");
	ROW(9, "!! FAULT pc fffffff0073f1004 ec 25");
	ROW(10, "!! FAULT esr 9600004c far 00000000dead0000");
	ROW(11, "!! FAULT pc fffffff0073f1008 ec 25");
	ROW(12, "");
	ECHO("!! FAULT pc fffffff0073f1008 ec 25");
	for (k = 0; k < 400; k++) {
		boot_progress_fault(0x96000005u, 0x9c000123ULL, 0xfffffff0073f1234ULL, 0x800003c5ULL);
	}
	decode_all();
	ROW(12, ""); /* the flood stops at four */
	boot_progress_stage("after");
	decode_all();
	ROW(12, "after");
	CHECK(gActive == 1, "still on the air after faults");
	/* a fault in the blind window is logged on a borrowed view */
	bp_host_ttbr0 = KERNEL_ROOT;
	bp_host_ttbr0_writes = 0;
	boot_progress_fault(0x96000006u, 0x1000ULL, 0xfffffff0073f2000ULL, 0x800003c5ULL);
	CHECK(gFaults == 4, "the log is full: no borrow for a fifth fault (%u)", gFaults);
	CHECK(bp_host_ttbr0_writes == 0, "no borrow (%u writes)", bp_host_ttbr0_writes);
}

/* The bp11 death, replayed: the first line of a panic goes up on a borrowed view. */
static void
scen_panicbegin(void)
{
	static char log[] = "panic(cpu 0 caller 0xfffffff0073d2b7c): \n";
	early_lines();
	bp_host_ttbr0 = KERNEL_ROOT;
	bp_host_ttbr0_writes = 0;
	boot_progress_panic_begin("pmap_map_bd");
	CHECK(gDead == 1, "frozen by the first panic line");
	CHECK(bp_host_ttbr0_writes == 2, "one borrow (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	decode_all();
	ROW(1, "!! PANIC pmap_map_bd");
	ROW(2, "arm_vm_init enter"); /* the log below the certificate is untouched */
	ECHO("!! PANIC pmap_map_bd");
	boot_progress_fault(0x2000001ULL, 0, 0, 0x800003c5ULL);
	boot_progress_stage("KPRINTF");
	CHECK(gFaults == 0, "a fault after the death is not logged");
	feed_panic();
	boot_progress_panic("pmap_map_bd", log, strlen(log));
	CHECK(bp_host_ttbr0_writes == 6, "one borrow per certificate line (%u writes)", bp_host_ttbr0_writes);
	decode_all();
	ROW(1, "!! PANIC pmap_map_bd");
	ROW(2, "!! panic(cpu 0 caller 0xfffffff0073d2b7c):");
	ROW(3, panic_msg);
	ROW(4, "");
	ROW(5, "");
	ECHO(panic_msg);
	boot_progress_panic_begin("again");
	boot_progress_stage("later");
	CHECK(bp_host_ttbr0_writes == 8, "a fourth certificate line, then nothing (%u writes)", bp_host_ttbr0_writes);
	decode_all();
	ROW(4, "!! PANIC again");
	ROW(5, ""); /* dead: no log line is painted any more */
	CHECK(boot_progress_active() == 1, "the panel stays ours so video_console never repaints");
	CHECK(PE_kputc == boot_progress_putc, "PE_kputc is still ours after the death");
}

/* A kernel abort, then the panic path: the certificate takes six lines, no more. */
static void
scen_abortpanic(void)
{
	static char log[] = "panic(cpu 1 caller 0xfffffff007001234): \n";
	early_lines();
	bp_host_ttbr0 = KERNEL_ROOT;
	bp_host_ttbr0_writes = 0;
	boot_progress_kabort(0x96000004u, 0xfffffff007a0000ULL, 0xdeadbee0ULL);
	boot_progress_panic_begin("Kernel data abort.");
	feed_panic(); /* consdebug_putc() prints the formatted message after the panic string */
	boot_progress_panic(0, log, strlen(log));
	boot_progress_panic_begin("sixth line");
	boot_progress_panic_begin("seventh line");
	CHECK(bp_host_ttbr0_writes == 12, "one borrow per certificate line, six lines (%u writes)", bp_host_ttbr0_writes);
	CHECK(bp_host_ttbr0 == KERNEL_ROOT, "TTBR0 restored to the kernel's root");
	decode_all();
	ROW(1, "!! KABORT far 00000000deadbee0 esr 96000004");
	ROW(2, "!! KABORT pc 0fffffff007a0000");
	ROW(3, "!! PANIC Kernel data abort.");
	ROW(4, "!! panic(cpu 1 caller 0xfffffff007001234):");
	ROW(5, panic_msg);
	ROW(6, "!! PANIC sixth line"); /* the sixth and last certificate line: the seventh is dropped */
	ECHO("!! PANIC sixth line");
}

/* No transcript line is open and there is no format string: still a certificate. */
static void
scen_nulpanic(void)
{
	early_lines();
	boot_progress_panic(0, 0, 0);
	decode_all();
	ROW(1, "(null panic string)");
	ECHO("(null panic string)");
}

/* The panic header line of the log, and the message through the transcript. */
static void
scen_panic(void)
{
	static char log[] = "earlier panic log line\npanic(cpu 0 caller 0xfffffff0076a5c30): \n";
	early_lines();
	feed_panic();
	boot_progress_panic("Unsupported memory configuration %lx", log, strlen(log));
	CHECK(gDead == 1, "frozen after the panic certificate");
	decode_all();
	ROW(1, "!! panic(cpu 0 caller 0xfffffff0076a5c30):");
	ROW(2, panic_msg);
	ROW(3, "arm_vm_init: kernel tables built"); /* the log below the certificate is untouched */
	ROW(4, "");
	ECHO(panic_msg);
}

/* The log wraps past the last row: the newest line always wins a row. */
static void
scen_wrap(void)
{
	char want[80];
	unsigned k, bad = 0;
	early_lines();
	for (k = 0; k < 50; k++) {
		snprintf(want, sizeof want, "line %02u", k);
		boot_progress_stage(want);
	}
	decode_all();
	/* row 1 init, rows 2..40 take line 00..38, then line 39..49 land on rows 1..11 */
	ROW(40, "line 36");
	ROW(1, "line 37");
	ROW(13, "line 49");
	ROW(14, ""); /* the row after the newest line is blank: that is the seam */
	ECHO("line 49");
	for (k = 0; k <= LAST_ROW; k++) {
		for (const char *p = rows[k]; *p; p++) {
			if (*p == '?') {
				bad++;
			}
		}
	}
	CHECK(bad == 0, "no torn cells in a wrapped log (%u)", bad);
}

#endif /* BP_HOST_TEST */

#if !defined(BP_HOST_TEST)
/* The no-register build: no root is ever recorded, so nothing may paint. */
static void
scen_plain(void)
{
	static char log[] = "panic(cpu 0 caller 0x0): \n";
	boot_progress_init();
	boot_progress_stage("arm_vm_init enter");
	boot_progress_start();
	boot_progress_fault(0x96000005u, 0x9c000123ULL, 0xfffffff0073f1234ULL, 0x800003c5ULL);
	boot_progress_kabort(0x96000005u, 0xfffffff007a1b2c4ULL, 0x9c000123ULL);
	boot_progress_panic_begin("pmap_map_bd");
	boot_progress_panic("pmap_map_bd", log, strlen(log));
	boot_progress_irq(1, 2, 3);
	boot_progress_putc('x');
	CHECK(gBootTtep == 0, "no bootstrap root recorded");
	CHECK(gFramed == 0, "nothing framed");
	CHECK(gDead == 0, "no certificate without a view");
	CHECK(gQueueLines == 5, "the lines that found no view are waiting (%u)", gQueueLines);
	for (unsigned k = 0; k < 400; k++) {
		boot_progress_stage("flood");
	}
	CHECK(gQueueLines == 160, "the queue is full and bounded (%u)", gQueueLines);
	for (unsigned k = 0; k < 400; k++) {
		boot_progress_stage("more");
	}
	CHECK(gQueueLines == 160, "the queue stays bounded (%u)", gQueueLines);
	CHECK(boot_progress_active() == 1, "console characters still go to the transcript");
	CHECK(PE_kputc == boot_progress_putc, "PE_kputc is armed");
}
#endif

typedef void (*scen_fn)(void);
static const struct { const char *name; scen_fn run; } scenarios[] = {
	{ "boot", scen_boot },
#if !defined(BP_HOST_TEST)
	{ "plain", scen_plain },
#endif
#if defined(BP_HOST_TEST)
	{ "borrow", scen_borrow },
	{ "user", scen_user },
	{ "noview", scen_noview },
	{ "lock", scen_lock },
	{ "faults", scen_faults },
	{ "panicbegin", scen_panicbegin },
	{ "abortpanic", scen_abortpanic },
	{ "nulpanic", scen_nulpanic },
	{ "panic", scen_panic },
	{ "wrap", scen_wrap },
#endif
};

int
main(int argc, char **argv)
{
	const char *name = argc > 1 ? argv[1] : "boot";
	size_t i;
	int found = 0;
	setup();
	for (i = 0; i < sizeof scenarios / sizeof scenarios[0]; i++) {
		if (strcmp(scenarios[i].name, name) == 0) {
			found = 1;
			scenarios[i].run();
		}
	}
	if (!found) {
		printf("unknown scenario %s\n", name);
		return 2;
	}
	printf("%s: %d checks, %d failed\n", name, checks, fails);
	if (fails) {
		dump();
	}
	VirtualFree(fb, 0, MEM_RELEASE);
	return fails ? 1 : 0;
}
