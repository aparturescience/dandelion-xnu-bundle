/*
 * The first phone's eMMC as a block device: the "xnusys" partition, where the system image lives, read
 * when the kernel asks for it rather than held in memory. Boot-arg emmc_root=1 makes it the root
 * (iokit/bsddev/IOKitBSDInit.cpp asks mtk_emmc_root for it); /dev/emmc0 and /dev/remmc0 are its
 * nodes once devfs is up.
 *
 * Until now the loader read the whole image -- 2.4 GB of it -- into DRAM as the RAM disk md0,
 * in the 4 GB the kernel has: 2.5 GB wired before the first program ran, the rest too little for
 * The system with its wallpaper (run 320: 10-26 MB free, the system "unhealthy", jetsam at work), and
 * three and a half minutes of every boot spent reading it (11 MB/s).
 *
 * Nothing is set up here: LK has powered the card, set its bus up and left it in the transfer
 * state, and mtkloader has read the GPT through it the same way (mtkloader/msdc.h) -- MSDC0 in PIO
 * mode, plain block reads (CMD17, or CMD18 then CMD12). Registers as Linux's
 * drivers/mmc/host/mtk-sd.c has them.
 *
 * The root partition is read only: the strategy routine refuses writes and opening for writing is
 * refused. The only writes are the kernel log in a separate partition (emmc_log_partition, default
 * xnulog), in the emmc_log_* functions below; tools/xnulog.py reads it back.
 * One request at a time, under a mutex, in pieces of EMMC_MAX_BLOCKS.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mtk_emmc.h>
#include "hakios_board.h"
#include <sys/sysctl.h>
#include <sys/systm.h>


extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define MSDC0_PHYS              ((vm_offset_t)hakios_board()->blocks.msdc0)
static char emmc_part_name[36];
#define EMMC_PART        emmc_part_name
#define EMMC_MAX_BLOCKS  256                /* 128 KB a command */

#define MSDC_CFG         0x00
#define MSDC_CFG_PIO     (1u << 3)
#define MSDC_INT         0x0c
#define MSDC_FIFOCS      0x14
#define MSDC_FIFOCS_CLR  (1u << 31)
#define MSDC_RXDATA      0x1c
#define SDC_CMD          0x34
#define SDC_ARG          0x38
#define SDC_STS          0x3c
#define SDC_STS_BUSY     3u                 /* SDCBUSY, CMDBUSY */
#define SDC_BLK_NUM      0x50

#define INT_CMDRDY       (1u << 8)
#define INT_CMDTMO       (1u << 9)
#define INT_RSPCRCERR    (1u << 10)
#define INT_XFER_COMPL   (1u << 12)
#define INT_DATTMO       (1u << 14)
#define INT_DATCRCERR    (1u << 15)

#define CMD_RSP_R1       (1u << 7)
#define CMD_RSP_R1B      (6u << 7)
#define CMD_DTYPE_SINGLE (1u << 11)
#define CMD_DTYPE_MULTI  (2u << 11)
#define CMD_STOP         (1u << 14)
#define CMD_BLKLEN(n)    (((n) & 0xfffu) << 16)
#define MSDC_INTEN       0x10
#define MSDC_TXDATA      0x18
#define MSDC_RESP0       0x40
#define MSDC_CFG_CKSTB   (1u << 7)
#define FIFO_TXCNT(x)    (((x) >> 16) & 0xffu)
#define CMD_WRITE        (1u << 13)
#define R1_FATAL         0xFFFFA080u
#define R1_READY         (1u << 8)
#define R1_STATE(s)      (((s) >> 9) & 0xfu)
#define R1_TRAN          4u
#define CMD13_WORD       (13 | CMD_RSP_R1)
#define CMD24_WORD       (24 | CMD_RSP_R1 | CMD_DTYPE_SINGLE | CMD_WRITE | CMD_BLKLEN(512))
#define CMD25_WORD       (25 | CMD_RSP_R1 | CMD_DTYPE_MULTI  | CMD_WRITE | CMD_BLKLEN(512))

/*
 * Persistent /private/var archive store (/dev/rufs_darwin, used by /hakios/bin/var_store):
 * var_store reads/writes two 2 GiB slots at virtual offsets [8 GiB .. 12 GiB).
 * On dandelion's 11.9 GiB xnusys partition (where system.apfs uses [0 .. 2.36 GiB)),
 * we map virtual [8 GiB .. 12 GiB) -> physical xnusys [4 GiB .. 8 GiB).
 */
#define VARSTORE_VIRT_BASE   0x200000000ULL  /* 8 GiB (var_store.c STORE_AT) */
#define VARSTORE_SIZE        0x100000000ULL  /* 4 GiB (2 x 2 GiB slots) */
#define VARSTORE_PHYS_BASE   0x100000000ULL  /* 4 GiB inside xnusys (safely past 2.36 GiB APFS) */

static vm_offset_t msdc;
static uint64_t emmc_lba, emmc_blocks, emmc_part_blocks;
static int emmc_bmajor = -1, emmc_cmajor = -1, varstore_cmajor = -1;
static int var_save_state = 0;
static int var_busy_state = 0;
static uint32_t emmc_int_seen;              /* MSDC_INT bits read (reading clears them) but not yet used */
static const char *emmc_failed;
static uint32_t emmc_failed_status;
static uint64_t emmc_reads, emmc_read_blocks, emmc_errors;
static LCK_GRP_DECLARE(emmc_lck_grp, "hakios-emmc");
static LCK_MTX_DECLARE(emmc_lock, &emmc_lck_grp);

static inline uint32_t
rd(uint32_t reg)
{
	return *(volatile uint32_t *)(msdc + reg);
}

static inline void
wr(uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(msdc + reg) = value;
}

static bool
fail(const char *what, uint32_t status)
{
	emmc_failed = what;
	emmc_failed_status = status;
	return false;
}

/* (spins are counted in register reads, as the loader does: about a microsecond each, give or take) */
static bool
wait_idle(void)
{
	for (uint32_t i = 0; i < 2000000; i++) {
		if (!(rd(SDC_STS) & SDC_STS_BUSY)) {
			return true;
		}
	}
	return fail("controller busy", rd(SDC_STS));
}

static bool
wait_int(uint32_t want, uint32_t bad, const char *what)
{
	for (uint32_t i = 0; i < 20000000; i++) {
		uint32_t status = rd(MSDC_INT);

		if (status) {
			wr(MSDC_INT, status);
			emmc_int_seen |= status;
		}
		if (emmc_int_seen & bad) {
			status = emmc_int_seen;
			emmc_int_seen = 0;
			return fail(what, status);
		}
		if (emmc_int_seen & want) {
			emmc_int_seen &= ~want;
			return true;
		}
	}
	return fail(what, emmc_int_seen);
}

static void
pio_mode(void)
{
	wr(MSDC_CFG, rd(MSDC_CFG) | MSDC_CFG_PIO);
	wr(MSDC_INT, rd(MSDC_INT));
	emmc_int_seen = 0;
	wr(MSDC_FIFOCS, rd(MSDC_FIFOCS) | MSDC_FIFOCS_CLR);
	for (uint32_t i = 0; i < 100000 && (rd(MSDC_FIFOCS) & MSDC_FIFOCS_CLR); i++) {
	}
}

static bool
stop(void)
{
	wr(SDC_ARG, 0);
	wr(SDC_CMD, 12 | CMD_RSP_R1B | CMD_STOP);
	return wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "stop") && wait_idle();
}

/* blocks of 512 bytes from the card's block lba into dst (4-aligned) */
static bool
read_blocks(uint64_t lba, uint32_t blocks, uint32_t *dst)
{
	if (!wait_idle()) {
		return false;
	}
	pio_mode();
	wr(SDC_BLK_NUM, blocks);
	wr(SDC_ARG, (uint32_t)lba);                 /* high capacity: the unit is a block */
	wr(SDC_CMD, (blocks == 1 ? 17 : 18) | CMD_RSP_R1 | (blocks == 1 ? CMD_DTYPE_SINGLE : CMD_DTYPE_MULTI) | CMD_BLKLEN(512));
	if (!wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "command")) {
		return false;
	}
	for (uint32_t left = blocks * 512 / 4; left;) {
		uint32_t fifo = rd(MSDC_FIFOCS) & 0xff, spin = 0, words;

		while (fifo < 4) {
			uint32_t status = rd(MSDC_INT);

			if (status & (INT_DATTMO | INT_DATCRCERR)) {
				wr(MSDC_INT, status);
				if (blocks > 1) {
					(void)stop();
				}
				return fail("data", status);
			}
			if (++spin > 20000000) {
				return fail("data stalled", rd(MSDC_FIFOCS));
			}
			fifo = rd(MSDC_FIFOCS) & 0xff;
		}
		words = fifo / 4 < left ? fifo / 4 : left;
		for (uint32_t i = 0; i < words; i++) {
			*dst++ = rd(MSDC_RXDATA);
		}
		left -= words;
	}
	if (!wait_int(INT_XFER_COMPL, INT_DATTMO | INT_DATCRCERR, "transfer end")) {
		return false;
	}
	return blocks == 1 || stop();
}

/* the same, tried again once after a failure (the controller cleared and the card told to stop) */
static bool
read_retrying(uint64_t lba, uint32_t blocks, uint32_t *dst)
{
	if (read_blocks(lba, blocks, dst)) {
		return true;
	}
	emmc_errors++;
	printf("emmc: reading %u blocks at %llu: %s (%#x); trying again\n", blocks, lba, emmc_failed, emmc_failed_status);
	pio_mode();
	(void)stop();
	return read_blocks(lba, blocks, dst);
}

/* ---- writes: only the log partition, one 512-byte block per CMD24 ---- */

static bool
clock_ready(void)
{
	uint32_t cfg, div;

	if (rd(MSDC_CFG) & MSDC_CFG_CKSTB) {
		return true;
	}
	cfg = rd(MSDC_CFG);
	div = (cfg >> 8) & 0xfffu;
	if (div == 0) {
		div = 260;
	}
	wr(MSDC_CFG, (cfg & ~0xfff00u) | (div << 8) | 1u | MSDC_CFG_PIO);
	for (uint32_t i = 0; i < 1000000; i++) {
		if (rd(MSDC_CFG) & MSDC_CFG_CKSTB) {
			return true;
		}
	}
	return fail("clock not ready", rd(MSDC_CFG));
}

/* The card tells us, through CMD13, that its programming is done and it is back in the transfer state. */
static bool
write_wait_ready(void)
{
	uint32_t response, spin;

	for (uint32_t attempt = 0; attempt < 10000; attempt++) {
		if (!wait_idle()) {
			return false;
		}
		wr(MSDC_INT, INT_CMDRDY | INT_CMDTMO | INT_RSPCRCERR);
		emmc_int_seen = 0;
		wr(SDC_ARG, 1u << 16);          /* RCA 1: the address LK and UEFI left the card with */
		wr(SDC_CMD, CMD13_WORD);
		if (!wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "status")) {
			return false;
		}
		response = rd(MSDC_RESP0);
		if (response & R1_FATAL) {
			return fail("card status", response);
		}
		if (R1_STATE(response) == R1_TRAN && (response & R1_READY)) {
			return true;
		}
		for (spin = 0; spin < 10000; spin++) {
		}
	}
	return fail("card busy", rd(MSDC_RESP0));
}

static bool
write_block_once(uint64_t lba, const uint32_t *src)
{
	uint32_t sent = 0, done = 0, spin, status, response;

	if (!wait_idle() || !clock_ready()) {
		return false;
	}
	wr(MSDC_INTEN, 0);
	pio_mode();
	wr(SDC_BLK_NUM, 1);
	wr(MSDC_INT, INT_CMDRDY | INT_CMDTMO | INT_RSPCRCERR | INT_XFER_COMPL | INT_DATTMO | INT_DATCRCERR);
	wr(SDC_ARG, (uint32_t)lba);
	wr(SDC_CMD, CMD24_WORD);
	__asm__ volatile("dsb sy" ::: "memory");
	if (!wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "write command")) {
		return false;
	}
	response = rd(MSDC_RESP0);
	if (response & R1_FATAL) {
		return fail("write refused", response);
	}
	for (spin = 0; spin < 50000000 && !done; spin++) {
		status = rd(MSDC_INT);
		if (status) {
			wr(MSDC_INT, status);
			if (status & (INT_DATTMO | INT_DATCRCERR)) {
				return fail("write data", status);
			}
			if (status & INT_XFER_COMPL) {
				done = 1;
				break;
			}
		}
		if (sent < 512 && FIFO_TXCNT(rd(MSDC_FIFOCS)) == 0) {
			uint32_t burst = 512 - sent;

			if (burst > 128) {
				burst = 128;        /* 32 words at a time, as the old eMMC console did */
			}
			for (uint32_t i = 0; i < burst; i += 4) {
				wr(MSDC_TXDATA, src[(sent + i) / 4]);
			}
			__asm__ volatile("dsb sy" ::: "memory");
			sent += burst;
		}
	}
	if (!done) {
		return fail("write timeout", rd(MSDC_INT));
	}
	for (spin = 0; spin < 5000000; spin++) {
		if (FIFO_TXCNT(rd(MSDC_FIFOCS)) == 0) {
			break;
		}
	}
	if (FIFO_TXCNT(rd(MSDC_FIFOCS)) != 0) {
		return fail("write fifo stuck", rd(MSDC_FIFOCS));
	}
	emmc_int_seen = 0;
	return write_wait_ready();
}

static bool
write_block(uint64_t lba, const void *block)
{
	const uint32_t *src = (const uint32_t *)block;

	for (uint32_t attempt = 0; attempt < 3; attempt++) {
		if (write_block_once(lba, src)) {
			return true;
		}
		emmc_errors++;
		pio_mode();
		(void)stop();
		pio_mode();
		(void)write_wait_ready();
	}
	return false;
}

static bool
write_blocks_once(uint64_t lba, uint32_t blocks, const uint32_t *src)
{
	uint32_t total = blocks * 512u;
	uint32_t sent = 0, done = 0, spin, status, response;

	if (blocks == 1) {
		return write_block_once(lba, src);
	}
	if (!wait_idle() || !clock_ready()) {
		return false;
	}
	wr(MSDC_INTEN, 0);
	pio_mode();
	wr(SDC_BLK_NUM, blocks);
	wr(MSDC_INT, INT_CMDRDY | INT_CMDTMO | INT_RSPCRCERR | INT_XFER_COMPL | INT_DATTMO | INT_DATCRCERR);
	wr(SDC_ARG, (uint32_t)lba);
	wr(SDC_CMD, CMD25_WORD);
	__asm__ volatile("dsb sy" ::: "memory");
	if (!wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "mwrite command")) {
		return false;
	}
	response = rd(MSDC_RESP0);
	if (response & R1_FATAL) {
		return fail("mwrite refused", response);
	}
	for (spin = 0; spin < 200000000u && !done; spin++) {
		status = rd(MSDC_INT);
		if (status) {
			wr(MSDC_INT, status);
			if (status & (INT_DATTMO | INT_DATCRCERR)) {
				(void)stop();
				return fail("mwrite data", status);
			}
			if (status & INT_XFER_COMPL) {
				done = 1;
				break;
			}
		}
		if (sent < total && FIFO_TXCNT(rd(MSDC_FIFOCS)) == 0) {
			uint32_t burst = total - sent;
			if (burst > 128u) {
				burst = 128u;
			}
			for (uint32_t i = 0; i < burst; i += 4) {
				wr(MSDC_TXDATA, src[(sent + i) / 4]);
			}
			__asm__ volatile("dsb sy" ::: "memory");
			sent += burst;
		}
	}
	if (!done) {
		(void)stop();
		return fail("mwrite timeout", rd(MSDC_INT));
	}
	for (spin = 0; spin < 5000000u; spin++) {
		if (FIFO_TXCNT(rd(MSDC_FIFOCS)) == 0) {
			break;
		}
	}
	emmc_int_seen = 0;
	return stop() && write_wait_ready();
}

static bool
write_blocks_retrying(uint64_t lba, uint32_t blocks, const void *buf)
{
	const uint32_t *src = (const uint32_t *)buf;

	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		if (write_blocks_once(lba, blocks, src)) {
			return true;
		}
		emmc_errors++;
		pio_mode();
		(void)stop();
		pio_mode();
		(void)write_wait_ready();
	}
	/* Fallback to proven single-block CMD24 if multi-block write ever fails. */
	const uint8_t *p = (const uint8_t *)buf;
	for (uint32_t i = 0; i < blocks; i++) {
		if (!write_block(lba + i, p + (size_t)i * 512u)) {
			return false;
		}
	}
	return true;
}

/* ---- the partitions ---- */

static uint32_t sector[128] __attribute__((aligned(16)));
static uint32_t entries[128 * 128 / 4] __attribute__((aligned(16)));

/* Finds the GPT entry called `name`: its first block and its length in blocks. */
static bool
gpt_find(const char *name, uint64_t *first_out, uint64_t *blocks_out)
{
	const uint8_t *s = (const uint8_t *)sector;
	uint64_t entries_lba;
	uint32_t count, size;

	if (!read_retrying(1, 1, sector)) {
		printf("emmc: no GPT (%s)\n", emmc_failed ? emmc_failed : "read failed");
		return false;
	}
	if (memcmp(s, "EFI PART", 8) != 0) {
		printf("emmc: no GPT signature\n");
		return false;
	}
	memcpy(&entries_lba, s + 72, 8);
	memcpy(&count, s + 80, 4);
	memcpy(&size, s + 84, 4);
	if (count > 128 || size != 128) {
		printf("emmc: unsupported GPT entries: %u of %u bytes\n", count, size);
		return false;
	}
	if (!read_retrying(entries_lba, count * size / 512, entries)) {
		printf("emmc: GPT entries read failed: %u of %u bytes\n", count, size);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = (const uint8_t *)entries + i * size;
		size_t k;
		uint64_t first, last;

		for (k = 0; name[k] && e[56 + 2 * k] == (uint8_t)name[k] && e[57 + 2 * k] == 0; k++) {
		}
		if (name[k] != 0 || e[56 + 2 * k] != 0 || e[57 + 2 * k] != 0) {
			continue;
		}
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (first == 0 || last < first) {
			return false;
		}
		*first_out = first;
		*blocks_out = last - first + 1;
		return true;
	}
	return false;
}

static bool
find_partition(void)
{
	const uint8_t *s = (const uint8_t *)sector;
	uint64_t at;

	if (!gpt_find(EMMC_PART, &emmc_lba, &emmc_blocks)) {
		printf("emmc: no %s partition\n", EMMC_PART);
		return false;
	}
	emmc_part_blocks = emmc_blocks;
	/* as long as its APFS containers, back to back, as the loader measured it for md0 */
	for (at = 0; at < emmc_blocks * 512;) {
		uint32_t bs;
		uint64_t n;

		if (!read_retrying(emmc_lba + at / 512, 1, sector) || sector[8] != 0x4253584eu) {   /* "NXSB" */
			break;
		}
		bs = sector[9];
		memcpy(&n, s + 40, 8);
		if (bs < 512 || bs > 65536 || n == 0 || n * bs > emmc_blocks * 512 - at) {
			break;
		}
		at += n * bs;
	}
	if (at == 0) {
		printf("emmc: no APFS container in %s (tools/system-flash.sh writes it)\n", EMMC_PART);
		return false;
	}
	printf("emmc: %s at block %llu, %llu MB of %llu MB in its APFS containers\n", EMMC_PART, emmc_lba, at >> 20,
	    (emmc_blocks * 512) >> 20);
	emmc_blocks = at / 512;
	return true;
}

/* ---- the kernel log partition ----
 *
 * A small GPT partition (default name xnulog) holds a byte ring of the console log. The first two
 * sectors are two alternating headers (magic XLOG0001, sequence, ring position, CRC32); the rest is
 * the ring, written in 512-byte blocks by a timer every second and at panic. tools/xnulog.py reads
 * a raw dump of the partition back into text.
 *
 * boot-arg emmc_log=0 turns the log off (it is on when the log partition exists).
 * boot-arg emmc_log_partition=<GPT name> names the log partition (default xnulog).
 * boot-arg emmc_log_clear=1 starts this boot at the beginning of the ring, hiding earlier boots.
 */
#define EMMC_LOG_HEADER_SECTORS 2
#define EMMC_LOG_MAGIC          "XLOG0001"
#define EMMC_LOG_VERSION        1
#define EMMC_LOG_CRC_OFF        48
#define EMMC_LOG_FLUSH_BLOCKS   128      /* 64 KB a second at most */

extern size_t hakios_log_stream_read(uint64_t *cursor, char *dst, size_t cap);

static bool     emmc_log_ready;
static bool     emmc_log_dirty;
static bool     emmc_log_warned;
static bool     emmc_log_call_armed;
static uint64_t emmc_log_lba;
static uint64_t emmc_log_data_sectors;
static uint64_t emmc_log_sector;
static uint64_t emmc_log_total_blocks;
static uint64_t emmc_log_cursor;
static uint32_t emmc_log_seq;
static uint32_t emmc_log_used;
static uint8_t  emmc_log_block[512] __attribute__((aligned(64)));
static thread_call_t emmc_log_call;

static uint32_t
log_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
log_get64(const uint8_t *p)
{
	return (uint64_t)log_get32(p) | ((uint64_t)log_get32(p + 4) << 32);
}

static void
log_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void
log_put64(uint8_t *p, uint64_t v)
{
	log_put32(p, (uint32_t)v);
	log_put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t
log_crc32(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;

	for (size_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}
static bool
log_header_valid(const uint8_t *h)
{
	if (memcmp(h, EMMC_LOG_MAGIC, 8) != 0 || log_get32(h + 8) != EMMC_LOG_VERSION) {
		return false;
	}
	if (log_get32(h + 16) != EMMC_LOG_HEADER_SECTORS ||
	    log_get32(h + 20) != (uint32_t)emmc_log_data_sectors ||
	    log_get32(h + 24) >= (uint32_t)emmc_log_data_sectors) {
		return false;
	}
	return log_get32(h + EMMC_LOG_CRC_OFF) == log_crc32(h, EMMC_LOG_CRC_OFF);
}

static bool
log_write_header_locked(void)
{
	uint8_t h[512] __attribute__((aligned(64)));
	uint32_t seq = emmc_log_seq + 1;

	memset(h, 0, sizeof(h));
	memcpy(h, EMMC_LOG_MAGIC, 8);
	log_put32(h + 8, EMMC_LOG_VERSION);
	log_put32(h + 12, seq);
	log_put32(h + 16, EMMC_LOG_HEADER_SECTORS);
	log_put32(h + 20, (uint32_t)emmc_log_data_sectors);
	log_put32(h + 24, (uint32_t)emmc_log_sector);
	log_put32(h + 28, 0);
	log_put64(h + 32, emmc_log_total_blocks);
	log_put64(h + 40, 0);
	log_put32(h + EMMC_LOG_CRC_OFF, log_crc32(h, EMMC_LOG_CRC_OFF));
	if (!write_block(emmc_log_lba + (seq & 1u), h)) {
		return false;
	}
	emmc_log_seq = seq;
	emmc_log_dirty = false;
	return true;
}

static bool
log_write_data_locked(void)
{
	uint64_t lba = emmc_log_lba + EMMC_LOG_HEADER_SECTORS + emmc_log_sector;

	if (!write_block(lba, emmc_log_block)) {
		return false;
	}
	if (++emmc_log_sector == emmc_log_data_sectors) {
		emmc_log_sector = 0;
	}
	emmc_log_total_blocks++;
	emmc_log_dirty = true;
	return true;
}

static bool
log_stage_locked(const char *src, size_t len)
{
	while (len > 0) {
		size_t room = sizeof(emmc_log_block) - emmc_log_used;
		size_t n = len < room ? len : room;

		memcpy(emmc_log_block + emmc_log_used, src, n);
		emmc_log_used += (uint32_t)n;
		src += n;
		len -= n;
		if (emmc_log_used == sizeof(emmc_log_block)) {
			if (!log_write_data_locked()) {
				return false;
			}
			emmc_log_used = 0;
		}
	}
	return true;
}

static bool
log_flush_locked(bool final, uint32_t max_blocks)
{
	uint32_t blocks = 0;

	for (;;) {
		if (emmc_log_used == sizeof(emmc_log_block)) {
			if (!log_write_data_locked()) {
				return false;
			}
			emmc_log_used = 0;
			if (++blocks % 8 == 0 && !log_write_header_locked()) {
				return false;
			}
			if (max_blocks != 0 && blocks >= max_blocks) {
				break;
			}
			continue;
		}
		size_t room = sizeof(emmc_log_block) - emmc_log_used;
		size_t got = hakios_log_stream_read(&emmc_log_cursor, (char *)emmc_log_block + emmc_log_used, room);

		if (got == 0) {
			if (final && emmc_log_used > 0) {
				memset(emmc_log_block + emmc_log_used, 0, sizeof(emmc_log_block) - emmc_log_used);
				if (!log_write_data_locked()) {
					return false;
				}
				emmc_log_used = 0;
				blocks++;
			}
			break;
		}
		emmc_log_used += (uint32_t)got;
	}
	if (emmc_log_dirty && !log_write_header_locked()) {
		return false;
	}
	return true;
}
static void
emmc_log_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;
	bool ok = true;

	if (emmc_log_ready) {
		lck_mtx_lock(&emmc_lock);
		ok = log_flush_locked(false, EMMC_LOG_FLUSH_BLOCKS);
		lck_mtx_unlock(&emmc_lock);
		if (!ok && !emmc_log_warned) {
			emmc_log_warned = true;
			printf("emmc: log write failed: %s (%#x)\n", emmc_failed ? emmc_failed : "?", emmc_failed_status);
		}
	}
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(emmc_log_call, deadline);
}

static void
emmc_log_arm(void)
{
	uint64_t deadline;

	if (!emmc_log_ready || emmc_log_call_armed) {
		return;
	}
	if (emmc_log_call == NULL) {
		emmc_log_call = thread_call_allocate(emmc_log_tick, NULL);
	}
	if (emmc_log_call == NULL) {
		return;
	}
	emmc_log_call_armed = true;
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(emmc_log_call, deadline);
}
static void
emmc_log_init(void)
{
	static const char marker[] = "\n\n===== XNU boot: eMMC log =====\n";
	uint8_t hdr[512] __attribute__((aligned(64)));
	uint8_t best[512] __attribute__((aligned(64)));
	uint32_t enabled = 1, best_seq = 0, clear = 0;
	char name[36];
	uint64_t lba = 0, blocks = 0;
	bool have = false;

	if (emmc_log_ready) {
		return;
	}
	if (PE_parse_boot_argn("emmc_log", &enabled, sizeof(enabled)) && enabled == 0) {
		printf("emmc: log off (emmc_log=0)\n");
		return;
	}
	strlcpy(name, "xnulog", sizeof(name));
	(void)PE_parse_boot_argn("emmc_log_partition", name, sizeof(name));
	if (name[0] == 0) {
		return;
	}
	if (!gpt_find(name, &lba, &blocks)) {
		printf("emmc: no %s partition; eMMC log off\n", name);
		return;
	}
	if (blocks <= EMMC_LOG_HEADER_SECTORS + 1) {
		printf("emmc: %s is too small for the log (%llu blocks)\n", name, blocks);
		return;
	}
	emmc_log_lba = lba;
	emmc_log_data_sectors = blocks - EMMC_LOG_HEADER_SECTORS;
	for (uint32_t slot = 0; slot < EMMC_LOG_HEADER_SECTORS; slot++) {
		if (!read_retrying(lba + slot, 1, (uint32_t *)(void *)hdr)) {
			continue;
		}
		if (!log_header_valid(hdr)) {
			continue;
		}
		uint32_t seq = log_get32(hdr + 12);
		if (!have || seq > best_seq) {
			have = true;
			best_seq = seq;
			memcpy(best, hdr, sizeof(best));
		}
	}
	if (have) {
		emmc_log_seq = best_seq;
		emmc_log_sector = log_get32(best + 24);
		emmc_log_total_blocks = log_get64(best + 32);
	}
	if (PE_parse_boot_argn("emmc_log_clear", &clear, sizeof(clear)) && clear != 0) {
		emmc_log_sector = 0;
		emmc_log_total_blocks = 0;
	}
	emmc_log_ready = true;
	emmc_log_dirty = true;
	(void)log_stage_locked(marker, sizeof(marker) - 1);
	extern void hakios_keep_replay(void);
	hakios_keep_replay();
	lck_mtx_lock(&emmc_lock);
	(void)log_flush_locked(false, 64);
	lck_mtx_unlock(&emmc_lock);
	printf("emmc: log on %s (%llu MB) at block %llu%s; tools/xnulog.py reads it\n", name,
	    (blocks * 512) >> 20, lba, clear ? " (cleared for this boot)" : "");
}

void
mtk_emmc_log_panic(void)
{
	if (!emmc_log_ready) {
		return;
	}
	if (!lck_mtx_try_lock(&emmc_lock)) {
		return;
	}
	(void)log_flush_locked(true, 0);
	lck_mtx_unlock(&emmc_lock);
}

/* ---- the devices ---- */

static int
emmc_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	return (flags & FWRITE) ? EROFS : 0;
}

static int
emmc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
emmc_strategy(buf_t bp)
{
	uint64_t block = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp), done = 0;
	uint8_t *data = (uint8_t *)buf_dataptr(bp);
	int error = 0;

	if (!(buf_flags(bp) & B_READ)) {
		error = EROFS;                      /* this device never writes */
		goto out;
	}
	if (block >= emmc_blocks) {
		buf_setresid(bp, count);
		error = block == emmc_blocks ? 0 : EINVAL;
		goto out;
	}
	if (count > (emmc_blocks - block) * 512) {
		count = (uint32_t)((emmc_blocks - block) * 512);
	}
	lck_mtx_lock(&emmc_lock);
	while (done < count && error == 0) {
		uint32_t blocks = (count - done) / 512;

		if (blocks == 0 || ((uintptr_t)(data + done) & 3)) {
			/* a part block, or a buffer not 4-aligned: one block at a time through the sector buffer */
			uint32_t n = count - done < 512 ? count - done : 512;

			if (!read_retrying(emmc_lba + block + done / 512, 1, sector)) {
				error = EIO;
				break;
			}
			memcpy(data + done, sector, n);
			done += n;
			continue;
		}
		if (blocks > EMMC_MAX_BLOCKS) {
			blocks = EMMC_MAX_BLOCKS;
		}
		if (!read_retrying(emmc_lba + block + done / 512, blocks, (uint32_t *)(void *)(data + done))) {
			error = EIO;
			break;
		}
		emmc_reads++;
		emmc_read_blocks += blocks;
		done += blocks * 512;
	}
	lck_mtx_unlock(&emmc_lock);
	buf_setresid(bp, buf_count(bp) - done);
	if (error) {
		printf("emmc: block %llu, %u bytes: %s (%#x)\n", block, count, emmc_failed, emmc_failed_status);
	}
out:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
emmc_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = 512;
		return 0;
	case DKIOCSETBLOCKSIZE:
		/* (spec_open sets 512 and back again, and takes a refusal for a broken device) */
		return *(uint32_t *)data == 512 ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = emmc_blocks;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = EMMC_MAX_BLOCKS;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
emmc_size(__unused dev_t dev)
{
	return 512;
}

static int
emmc_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(emmc_strategy, NULL, dev, B_READ, (u_int (*)(buf_t))emmc_size, uio, 512);
}

static int
varstore_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	if (emmc_part_blocks * 512ULL < VARSTORE_PHYS_BASE + VARSTORE_SIZE ||
	    emmc_blocks * 512ULL > VARSTORE_PHYS_BASE) {
		return ENXIO;
	}
	return 0;
}

static int
varstore_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static int
varstore_rdwr(struct uio *uio, bool is_write)
{
	off_t voff = uio_offset(uio);
	user_ssize_t resid = uio_resid(uio);
	uint8_t *buf;
	const uint32_t chunk_bytes = EMMC_MAX_BLOCKS * 512u; /* 128 KiB */
	int error = 0;

	if (voff < (off_t)VARSTORE_VIRT_BASE || resid < 0 ||
	    (uint64_t)voff >= VARSTORE_VIRT_BASE + VARSTORE_SIZE ||
	    (uint64_t)resid > (VARSTORE_VIRT_BASE + VARSTORE_SIZE) - (uint64_t)voff ||
	    (voff & 511) != 0 || (resid & 511) != 0) {
		return is_write ? EROFS : EINVAL;
	}
	if (resid == 0) {
		return 0;
	}
	buf = kalloc_data(chunk_bytes, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0 && error == 0) {
		uint64_t cur_voff = (uint64_t)uio_offset(uio);
		uint64_t poff = (cur_voff - VARSTORE_VIRT_BASE) + VARSTORE_PHYS_BASE;
		uint64_t lba = emmc_lba + (poff >> 9);
		uint32_t n = (uint32_t)MIN((uint64_t)uio_resid(uio), (uint64_t)chunk_bytes);
		uint32_t blks = n >> 9;

		if (is_write) {
			error = uiomove((caddr_t)buf, (int)n, uio);
			if (error != 0) {
				break;
			}
			lck_mtx_lock(&emmc_lock);
			if (!write_blocks_retrying(lba, blks, buf)) {
				error = EIO;
			}
			lck_mtx_unlock(&emmc_lock);
		} else {
			lck_mtx_lock(&emmc_lock);
			if (!read_retrying(lba, blks, (uint32_t *)(void *)buf)) {
				error = EIO;
			}
			lck_mtx_unlock(&emmc_lock);
			if (error != 0) {
				break;
			}
			error = uiomove((caddr_t)buf, (int)n, uio);
		}
	}
	kfree_data(buf, chunk_bytes);
	return error;
}

static int
varstore_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return varstore_rdwr(uio, false);
}

static int
varstore_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return varstore_rdwr(uio, true);
}

static const struct cdevsw varstore_cdevsw = {
	.d_open       = varstore_open,
	.d_close      = varstore_close,
	.d_read       = varstore_read,
	.d_write      = varstore_write,
	.d_ioctl      = eno_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

void
hakios_var_save_trigger(void)
{
	if (var_save_state == 1) {
		var_save_state = 2; /* VAR_SAVE_WANTED */
		printf("emmc: triggering var_store save of /private/var to xnusys (4..8 GiB)\n");
	}
}

static const struct bdevsw emmc_bdevsw = {
	.d_open     = emmc_open,
	.d_close    = emmc_close,
	.d_strategy = emmc_strategy,
	.d_ioctl    = emmc_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = emmc_size,
	.d_type     = D_DISK,
};

static const struct cdevsw emmc_cdevsw = {
	.d_open       = emmc_open,
	.d_close      = emmc_close,
	.d_read       = emmc_read,
	.d_write      = eno_rdwrt,
	.d_ioctl      = emmc_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

int
mtk_emmc_root(dev_t *root)
{
	uint64_t t0 = mach_absolute_time(), ns;
	uint32_t *probe;

	if (emmc_bmajor >= 0) {
		*root = makedev(emmc_bmajor, 0);
		return 0;
	}
	if (!hakios_board_wants(HAKIOS_HAS_EMMC_MSDC, "emmc_root=1")) {
		return ENXIO;
	}
	if (!PE_parse_boot_argn("emmc_partition", emmc_part_name, sizeof(emmc_part_name))) {
		const struct hakios_board *board = hakios_board();
		if (board == NULL || board->system_partition == NULL) {
			printf("emmc: specify emmc_partition=<GPT name> for this board\n");
			return ENXIO;
		}
		strlcpy(emmc_part_name, board->system_partition, sizeof(emmc_part_name));
	}
	if (emmc_part_name[0] == 0) {
		return ENXIO;
	}
	msdc = ml_io_map(MSDC0_PHYS, 0x1000);
	if (msdc == 0) {
		printf("emmc: could not map MSDC0\n");
		return ENXIO;
	}
	emmc_log_init();
	if (!find_partition()) {
		emmc_log_arm();
		return ENXIO;
	}
	/* how fast: the first 4 MB, which the root's mount reads anyway */
	probe = kalloc_data(EMMC_MAX_BLOCKS * 512, Z_WAITOK);
	if (probe != NULL) {
		for (uint32_t at = 0; at < 4 * 2048 && at + EMMC_MAX_BLOCKS <= emmc_blocks; at += EMMC_MAX_BLOCKS) {
			if (!read_retrying(emmc_lba + at, EMMC_MAX_BLOCKS, probe)) {
				break;
			}
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		printf("emmc: 4 MB in %llu ms\n", ns / 1000000);
		kfree_data(probe, EMMC_MAX_BLOCKS * 512);
	}
	emmc_log_arm();
	emmc_bmajor = bdevsw_add(-1, &emmc_bdevsw);
	if (emmc_bmajor < 0 || (emmc_cmajor = cdevsw_add_with_bdev(-1, &emmc_cdevsw, emmc_bmajor)) < 0) {
		printf("emmc: no room among the devices (%d, %d)\n", emmc_bmajor, emmc_cmajor);
		return ENXIO;
	}
	varstore_cmajor = cdevsw_add(-1, &varstore_cdevsw);
	*root = makedev(emmc_bmajor, 0);
	return 0;
}

void
mtk_emmc_devfs(void)
{
	if (emmc_bmajor < 0 || emmc_cmajor < 0) {
		return;
	}
	if (devfs_make_node(makedev(emmc_bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "emmc0") == NULL ||
	    devfs_make_node(makedev(emmc_cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "remmc0") == NULL) {
		printf("emmc: no /dev nodes\n");
	}
	if (varstore_cmajor >= 0 &&
	    emmc_part_blocks * 512ULL >= VARSTORE_PHYS_BASE + VARSTORE_SIZE &&
	    emmc_blocks * 512ULL <= VARSTORE_PHYS_BASE) {
		if (devfs_make_node(makedev(varstore_cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufs_darwin") != NULL) {
			printf("emmc: /dev/rufs_darwin ready for var_store (4..8 GiB of %s)\n", EMMC_PART);
		}
	}
}

/* sysctl kern.hakios.emmc: how much it has read, and its errors */
static int
emmc_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[160];

	snprintf(line, sizeof(line), "emmc: %llu reads, %llu MB, %llu errors%s%s", emmc_reads, emmc_read_blocks >> 11,
	    emmc_errors, emmc_failed ? "; last: " : "", emmc_failed ? emmc_failed : "");
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, emmc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, emmc_sysctl, "A",
    "the eMMC's reads so far");
SYSCTL_INT(_kern_hakios, OID_AUTO, var_save, CTLFLAG_RW | CTLFLAG_LOCKED, &var_save_state, 0,
    "var_store save handshake (0=none 1=idle 2=wanted 3=done)");
SYSCTL_INT(_kern_hakios, OID_AUTO, var_busy, CTLFLAG_RW | CTLFLAG_LOCKED, &var_busy_state, 0,
    "var_store single-writer claim");
