
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include "hakios_board.h"
#include "nt36525b_djn.h"
#define NVT_TOUCH_HAS_FIRMWARE 1
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
/* set by MiniIOMobileFramebuffer.cpp when boot-arg fb_zero=1 is in use (the panel shows this part of a surface) */
extern uint32_t hakios_fb_zero_w, hakios_fb_zero_h, hakios_fb_zero_crop_x, hakios_fb_zero_crop_y;

#define SPI_PA              0x11013000u
#define GPIO_PA             0x10005000u
#define TOPCK_PA            0x10000000u
#define INFRA_PA            0x10001000u
#define MMIO_SIZE           0x1000u

#define SPI_CFG0            0x00u
#define SPI_CFG1            0x04u
#define SPI_TX_DATA         0x10u
#define SPI_RX_DATA         0x14u
#define SPI_CMD             0x18u
#define SPI_STATUS0         0x1cu
#define SPI_PAD_SEL         0x24u
#define SPI_CFG2            0x28u

#define CMD_ACT             (1u << 0)
#define CMD_RESUME          (1u << 1)
#define CMD_RST             (1u << 2)
#define CMD_PAUSE_EN        (1u << 4)
#define CMD_DEASSERT        (1u << 5)
#define CMD_SAMPLE          (1u << 6)
#define CMD_CS_POL          (1u << 7)
#define CMD_CPHA            (1u << 8)
#define CMD_CPOL            (1u << 9)
#define CMD_RX_DMA          (1u << 10)
#define CMD_TX_DMA          (1u << 11)
#define CMD_TXMSBF          (1u << 12)
#define CMD_RXMSBF          (1u << 13)
#define CMD_RX_END          (1u << 14)
#define CMD_TX_END          (1u << 15)
#define CMD_FIN_IE          (1u << 16)
#define CMD_PAU_IE          (1u << 17)
#define ST_FINISH           1u
#define ST_PAUSE            2u
#define FIFO_MAX            32u

#define NVT_ENG_RST         0x7fff80u
#define NVT_SWRST_N8        0x03f0feu
#define NVT_SPI_RD_FAST     0x03f310u
#define NVT_TRIM_ID_ADDR    0x01f64eu
#define EVT_HOST_CMD        0x50u
#define EVT_RESET_DONE      0x60u
#define EVT_FWINFO          0x78u
#define ST_INIT             0xa0u
#define ST_REK_FINISH       0xa2u
#define ST_MAX              0xafu

#define NVT_BUF             136u
#define NVT_WR_CHUNK        30u
#define NVT_SPI_RETRIES     5u
#define MAX_PART            40u
#define TOUCH_FINGERS       10u
#define TOUCH_POLL_MS       10u
#define TOUCH_MAX_ERRORS    8u
#define TOUCH_SCREEN_X      719u
#define TOUCH_SCREEN_Y      1599u

struct nvt_idmap {
	uint8_t id[6];
	uint8_t mask[6];
	uint32_t event_base;
};

static const struct nvt_idmap g_idmap[] = {
	{{0x0b,0xff,0xff,0x72,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0b,0xff,0xff,0x82,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0b,0xff,0xff,0x25,0x65,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0a,0xff,0xff,0x72,0x65,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0a,0xff,0xff,0x72,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0a,0xff,0xff,0x82,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0a,0xff,0xff,0x70,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0b,0xff,0xff,0x70,0x66,0x03},{1,0,0,1,1,1},0x21c00},
	{{0x0a,0xff,0xff,0x72,0x67,0x03},{1,0,0,1,1,1},0x21c00},
	{{0xff,0xff,0xff,0x25,0x65,0x03},{0,0,0,1,1,1},0x11a00},
	{{0xff,0xff,0xff,0x76,0x66,0x03},{0,0,0,1,1,1},0x11a00},
};

struct nvt_cfg {
	uint32_t event_base;
	uint32_t boot_ready;
	uint32_t por_cd;
	uint32_t ilm_checksum;
	uint32_t ilm_dest;
	uint32_t ilm_length;
	uint32_t dlm_dest;
	uint32_t dlm_length;
	uint32_t golden_ilm;
	uint32_t golden_dlm;
	uint32_t boot_crc_enable;
	bool hw_crc;
};

static const struct nvt_cfg g_cfg_36525 = {
	0x11a00, 0x1f141, 0x1f61c, 0x1bf00,
	0, 0, 0, 0, 0, 0, 0, false
};

static const struct nvt_cfg g_cfg_36672a = {
	0x21c00, 0x3f10d, 0, 0x3f120,
	0x3f128, 0x3f118, 0x3f12c, 0x3f130,
	0x3f100, 0x3f104, 0x3f30e, true
};

struct nvt_binmap {
	uint32_t bin;
	uint32_t sram;
	uint32_t size;
	uint32_t crc;
};

struct angelican_touch_state {
	vm_offset_t spi;
	vm_offset_t gpio;
	vm_offset_t topck;
	vm_offset_t infra;
	const struct nvt_cfg *cfg;
	uint32_t page;
	uint32_t abs_x;
	uint32_t abs_y;
	uint32_t active_mask;
	uint32_t last_x[TOUCH_FINGERS];
	uint32_t last_y[TOUCH_FINGERS];
	unsigned consecutive_errors;
	unsigned wdt_cnt;
	unsigned logged_touches;
	unsigned spi_tick;
	unsigned spi_sample;
	bool spi_mode3;
	bool mapped;
	bool started;
};

static struct angelican_touch_state g_touch = {
	.page = 0xffffffffu,
	.abs_x = 719u,
	.abs_y = 1599u,
};
static int g_touch_wait_channel;
static uint8_t g_tx[NVT_BUF];
static uint8_t g_rx[NVT_BUF];
static uint32_t g_parts;
static struct nvt_binmap g_binmap[MAX_PART];
static uint32_t g_fail_addr;
static uint32_t g_fail_phase;
static uint32_t g_spi_status;
static uint32_t g_spi_cmd;
static uint32_t g_spi_length;

static inline uint32_t
ang_touch_read(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
ang_touch_write(vm_offset_t base, uint32_t offset, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
ang_touch_wait_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&g_touch_wait_channel, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
ang_touch_delay_us(unsigned us)
{
	delay((int)us);
}

static int
ang_touch_map_registers(void)
{
	if (g_touch.mapped) {
		return 0;
	}
	g_touch.spi = ml_io_map(SPI_PA, MMIO_SIZE);
	g_touch.gpio = ml_io_map(GPIO_PA, MMIO_SIZE);
	g_touch.topck = ml_io_map(TOPCK_PA, MMIO_SIZE);
	g_touch.infra = ml_io_map(INFRA_PA, MMIO_SIZE);
	if (g_touch.spi == 0 || g_touch.gpio == 0 ||
	    g_touch.topck == 0 || g_touch.infra == 0) {
		printf("NVT TOUCH: failed to map controller registers\n");
		return -1;
	}
	g_touch.mapped = true;
	return 0;
}

static void
ang_touch_gpio_mode(unsigned pin, unsigned mode)
{
	uint32_t offset = 0x300u + 0x10u * (pin / 8u);
	uint32_t shift = (pin % 8u) * 4u;
	uint32_t value = ang_touch_read(g_touch.gpio, offset);
	ang_touch_write(g_touch.gpio, offset,
	    (value & ~(0xfu << shift)) | ((mode & 0xfu) << shift));
}

static void
ang_touch_gpio_input(unsigned pin)
{
	uint32_t offset = 0x10u * (pin / 32u);
	uint32_t value = ang_touch_read(g_touch.gpio, offset);
	ang_touch_write(g_touch.gpio, offset, value & ~(1u << (pin % 32u)));
}

static void
ang_touch_pins_init(void)
{
	ang_touch_gpio_mode(21, 1);
	ang_touch_gpio_mode(22, 1);
	ang_touch_gpio_mode(23, 1);
	ang_touch_gpio_mode(24, 1);
	ang_touch_gpio_mode(0, 0);
	ang_touch_gpio_input(0);
}

static void
ang_touch_clock_init(void)
{
	/* Ungate TOPCKGEN CLK_TOP_SPI_SEL (CLK_CFG_2 bit 31 PDN, update bit 11). */
	ang_touch_write(g_touch.topck, 0x68u, 1u << 31);
	ang_touch_write(g_touch.topck, 0x04u, 1u << 11);
	ang_touch_delay_us(10);

	/* Ungate INFRACFG CLK_IFR_SPI3 (bit 10 at 0xa8/0xac). */
	uint32_t status = ang_touch_read(g_touch.infra, 0xacu);
	if (status & (1u << 10)) {
		ang_touch_write(g_touch.infra, 0xa8u, 1u << 10);
		ang_touch_delay_us(10);
		if (ang_touch_read(g_touch.infra, 0xacu) & (1u << 10)) {
			printf("NVT TOUCH: SPI3 clock remained gated\n");
		}
	}
}

static void
ang_touch_spi_reset(void)
{
	uint32_t command = ang_touch_read(g_touch.spi, SPI_CMD);
	ang_touch_write(g_touch.spi, SPI_CMD, command | CMD_RST);
	command = ang_touch_read(g_touch.spi, SPI_CMD);
	ang_touch_write(g_touch.spi, SPI_CMD, command & ~CMD_RST);
}

static void
ang_touch_spi_init(unsigned tick, unsigned sample, bool mode3)
{
	uint32_t command = ang_touch_read(g_touch.spi, SPI_CMD);
	command &= ~(CMD_CPHA | CMD_CPOL | CMD_CS_POL | CMD_RX_END |
	    CMD_TX_END | CMD_RX_DMA | CMD_TX_DMA | CMD_DEASSERT |
	    CMD_PAUSE_EN | CMD_SAMPLE);
	command |= CMD_TXMSBF | CMD_RXMSBF | CMD_FIN_IE | CMD_PAU_IE;
	if (mode3) {
		command |= CMD_CPOL | CMD_CPHA;
	}
	if (sample != 0) {
		command |= CMD_SAMPLE;
	}
	ang_touch_write(g_touch.spi, SPI_CMD, command);
	ang_touch_write(g_touch.spi, SPI_PAD_SEL, 0);
	ang_touch_write(g_touch.spi, SPI_CFG0, (0x20u << 16) | 0x20u);
	ang_touch_write(g_touch.spi, SPI_CFG2, (31u << 16) | 31u);
	ang_touch_write(g_touch.spi, SPI_CFG1, (tick << 29) | 0x20u);
	ang_touch_spi_reset();
}

static void
ang_touch_fifo_put(const uint8_t *data, uint32_t length)
{
	uint32_t i = 0;
	while (i + 4u <= length) {
		uint32_t word = (uint32_t)data[i] |
		    ((uint32_t)data[i + 1] << 8) |
		    ((uint32_t)data[i + 2] << 16) |
		    ((uint32_t)data[i + 3] << 24);
		ang_touch_write(g_touch.spi, SPI_TX_DATA, word);
		i += 4;
	}
	if ((length & 3u) != 0) {
		uint32_t word = 0;
		for (uint32_t k = 0; k < (length & 3u); k++) {
			word |= (uint32_t)data[i + k] << (8u * k);
		}
		ang_touch_write(g_touch.spi, SPI_TX_DATA, word);
	}
}

static void
ang_touch_fifo_get(uint8_t *data, uint32_t length)
{
	uint32_t i = 0;
	while (i + 4u <= length) {
		uint32_t word = ang_touch_read(g_touch.spi, SPI_RX_DATA);
		data[i] = (uint8_t)word;
		data[i + 1] = (uint8_t)(word >> 8);
		data[i + 2] = (uint8_t)(word >> 16);
		data[i + 3] = (uint8_t)(word >> 24);
		i += 4;
	}
	if ((length & 3u) != 0) {
		uint32_t word = ang_touch_read(g_touch.spi, SPI_RX_DATA);
		for (uint32_t k = 0; k < (length & 3u); k++) {
			data[i + k] = (uint8_t)(word >> (8u * k));
		}
	}
}

static int
ang_touch_spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t offset = 0;
	uint32_t command = ang_touch_read(g_touch.spi, SPI_CMD);
	bool paused = false;

	g_spi_length = length;
	ang_touch_write(g_touch.spi, SPI_CMD, command & ~CMD_PAUSE_EN);
	ang_touch_spi_reset();
	while (offset < length) {
		uint32_t count = length - offset;
		uint32_t cfg1;
		uint32_t status = 0;
		unsigned elapsed;
		bool more;
		if (count > FIFO_MAX) {
			count = FIFO_MAX;
		}
		more = (offset + count) < length;
		cfg1 = ang_touch_read(g_touch.spi, SPI_CFG1);
		cfg1 &= ~(0x03ff0000u | 0x0000ff00u);
		cfg1 |= (count - 1u) << 16;
		ang_touch_write(g_touch.spi, SPI_CFG1, cfg1);
		ang_touch_fifo_put(tx + offset, count);
		__asm__ volatile("dsb sy" ::: "memory");
		(void)ang_touch_read(g_touch.spi, SPI_STATUS0);
		command = ang_touch_read(g_touch.spi, SPI_CMD);
		if (more) {
			command |= CMD_PAUSE_EN;
		} else {
			command &= ~CMD_PAUSE_EN;
		}
		ang_touch_write(g_touch.spi, SPI_CMD,
		    command | (paused ? CMD_RESUME : CMD_ACT));
		__asm__ volatile("dsb sy" ::: "memory");
		for (elapsed = 0; elapsed < 20000; elapsed++) {
			status = ang_touch_read(g_touch.spi, SPI_STATUS0);
			if ((status & (ST_FINISH | ST_PAUSE)) != 0) {
				break;
			}
			ang_touch_delay_us(1);
		}
		g_spi_status = status;
		g_spi_cmd = ang_touch_read(g_touch.spi, SPI_CMD);
		if ((status & (ST_FINISH | ST_PAUSE)) == 0) {
			g_spi_length = length;
			command = ang_touch_read(g_touch.spi, SPI_CMD);
			ang_touch_write(g_touch.spi, SPI_CMD, command & ~CMD_PAUSE_EN);
			ang_touch_spi_reset();
			return -1;
		}
		paused = (status & ST_PAUSE) != 0;
		ang_touch_fifo_get(rx + offset, count);
		offset += count;
	}
	command = ang_touch_read(g_touch.spi, SPI_CMD);
	ang_touch_write(g_touch.spi, SPI_CMD, command & ~CMD_PAUSE_EN);
	ang_touch_delay_us(20);
	return 0;
}

static int
ang_touch_spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	int result = -1;
	for (unsigned attempt = 0; attempt < NVT_SPI_RETRIES; attempt++) {
		result = ang_touch_spi_transfer(tx, rx, length);
		if (result == 0) {
			return 0;
		}
	}
	return result;
}

static int
ang_touch_write_raw(const uint8_t *data, uint32_t length)
{
	if (length == 0 || length > NVT_BUF) {
		return -1;
	}
	for (uint32_t i = 0; i < length; i++) {
		g_tx[i] = data[i];
		g_rx[i] = 0;
	}
	g_tx[0] |= 0x80u;
	return ang_touch_spi_xfer(g_tx, g_rx, length);
}

static int
ang_touch_set_page(uint32_t address)
{
	uint32_t key = (address >> 7) & 0xffffu;
	uint8_t data[3] = {
		0xffu, (uint8_t)(address >> 15), (uint8_t)(address >> 7)
	};
	if (g_touch.page == key) {
		return 0;
	}
	if (ang_touch_write_raw(data, sizeof(data)) != 0) {
		g_touch.page = 0xffffffffu;
		g_fail_addr = address;
		g_fail_phase = 1;
		return -1;
	}
	g_touch.page = key;
	return 0;
}

static int
ang_touch_write_abs(uint32_t address, const uint8_t *data, uint32_t length)
{
	uint8_t packet[NVT_WR_CHUNK + 1];
	while (length != 0) {
		uint32_t count = length;
		uint32_t left = 128u - (address & 0x7fu);
		if (count > NVT_WR_CHUNK) {
			count = NVT_WR_CHUNK;
		}
		if (count > left) {
			count = left;
		}
		if (ang_touch_set_page(address) != 0) {
			return -1;
		}
		packet[0] = (uint8_t)(address & 0x7fu);
		for (uint32_t i = 0; i < count; i++) {
			packet[i + 1] = data[i];
		}
		if (ang_touch_write_raw(packet, count + 1u) != 0) {
			g_touch.page = 0xffffffffu;
			g_fail_addr = address;
			g_fail_phase = 3;
			return -2;
		}
		address += count;
		data += count;
		length -= count;
	}
	return 0;
}

static int
ang_touch_write_addr(uint32_t address, uint8_t value)
{
	return ang_touch_write_abs(address, &value, 1);
}

static int
ang_touch_read_abs(uint32_t address, uint8_t *output, uint32_t length)
{
	while (length != 0) {
		uint32_t count = length;
		uint32_t left = 128u - (address & 0x7fu);
		if (count > left) {
			count = left;
		}
		if (count > NVT_BUF - 2u) {
			count = NVT_BUF - 2u;
		}
		if (ang_touch_set_page(address) != 0) {
			return -1;
		}
		for (uint32_t i = 0; i < count + 2u; i++) {
			g_tx[i] = 0;
			g_rx[i] = 0;
		}
		g_tx[0] = (uint8_t)(address & 0x7fu);
		g_spi_length = count + 2u;
		if (ang_touch_spi_xfer(g_tx, g_rx, count + 2u) != 0) {
			g_touch.page = 0xffffffffu;
			g_fail_addr = address;
			g_fail_phase = 2;
			return -2;
		}
		for (uint32_t i = 0; i < count; i++) {
			output[i] = g_rx[i + 2u];
		}
		address += count;
		output += count;
		length -= count;
	}
	return 0;
}

static int
ang_touch_engine_reset(void)
{
	int result = ang_touch_write_addr(NVT_ENG_RST, 0x5a);
	ang_touch_delay_us(1000);
	g_touch.page = 0xffffffffu;
	return result;
}

static int
ang_touch_bootloader_reset(void)
{
	int result = ang_touch_write_addr(NVT_SWRST_N8, 0x69);
	ang_touch_delay_us(5000);
	g_touch.page = 0xffffffffu;
	if (result != 0) {
		return result;
	}
	return ang_touch_write_addr(NVT_SPI_RD_FAST, 0x00);
}

static uint32_t
ang_touch_pick_event_base(const uint8_t *id)
{
	for (size_t m = 0; m < sizeof(g_idmap) / sizeof(g_idmap[0]); m++) {
		bool matches = true;
		for (size_t i = 0; i < 6; i++) {
			if (g_idmap[m].mask[i] && id[i] != g_idmap[m].id[i]) {
				matches = false;
				break;
			}
		}
		if (matches) {
			return g_idmap[m].event_base;
		}
	}
	return 0;
}

static const struct nvt_cfg *
ang_touch_config_for_base(uint32_t event_base)
{
	if (event_base == g_cfg_36525.event_base) {
		return &g_cfg_36525;
	}
	if (event_base == g_cfg_36672a.event_base) {
		return &g_cfg_36672a;
	}
	return NULL;
}

static int
ang_touch_identify(uint8_t *id)
{
	/* Try SPI_MODE_3 first (matches Linux novatek-nt36525-spi.c), then SPI_MODE_0. */
	for (unsigned m = 0; m < 2; m++) {
		bool mode3 = (m == 0);
		for (unsigned sample = 0; sample < 2; sample++) {
			for (unsigned tick = 0; tick < 8; tick++) {
				ang_touch_spi_init(tick, sample, mode3);
				g_touch.page = 0xffffffffu;
				(void)ang_touch_engine_reset();
				for (unsigned attempt = 0; attempt < 2; attempt++) {
					int result = 0;
					if (attempt != 0) {
						result = ang_touch_bootloader_reset();
					}
					if (result == 0) {
						result = ang_touch_read_abs(NVT_TRIM_ID_ADDR, id, 6);
					}
					if (result == 0 && ang_touch_pick_event_base(id) != 0) {
						g_touch.spi_mode3 = mode3;
						g_touch.spi_tick = tick;
						g_touch.spi_sample = sample;
						printf("NVT TOUCH: trim ID %02x %02x %02x %02x %02x %02x (mode=%u tick=%u sample=%u)\n",
						    id[0], id[1], id[2], id[3], id[4], id[5],
						    mode3 ? 3u : 0u, tick, sample);
						return 0;
					}
				}
			}
		}
	}
	return -1;
}

static uint32_t
ang_touch_le32(const uint8_t *data)
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	    ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint32_t
ang_touch_fw_checksum(const uint8_t *data, uint32_t length)
{
	uint32_t sum = 0;
	for (uint32_t i = 0; i <= length; i++) {
		sum += data[i];
	}
	sum += length;
	return ~sum + 1u;
}

static int
ang_touch_parse_firmware(const uint8_t *firmware, uint32_t firmware_size)
{
	uint32_t end;
	uint32_t pos;
	uint32_t info = 0;
	uint32_t overlays;

	if (firmware == NULL || firmware_size < 0x30u) {
		return -1;
	}
	end = ang_touch_le32(firmware);
	if (end < 0x30u || end > firmware_size) {
		return -2;
	}
	for (pos = 0x30u; pos < end; pos += 0x10u) {
		if (pos + 0x10u > firmware_size) {
			return -3;
		}
		info++;
	}
	overlays = (firmware[0x28] & 0x10u) ?
	    (firmware[0x28] & 0x0fu) : 0u;
	g_parts = 2u + overlays + info;
	if (g_parts > MAX_PART) {
		return -4;
	}
	for (uint32_t part = 0; part < g_parts; part++) {
		struct nvt_binmap *map = &g_binmap[part];
		if (part < 2u) {
			map->bin = ang_touch_le32(&firmware[part * 12u]);
			map->sram = ang_touch_le32(&firmware[4u + part * 12u]);
			map->size = ang_touch_le32(&firmware[8u + part * 12u]);
			if (g_touch.cfg->hw_crc) {
				map->crc = ang_touch_le32(&firmware[0x18u + part * 4u]);
			}
		} else if (part < 2u + info) {
			pos = 0x30u + 0x10u * (part - 2u);
			map->sram = ang_touch_le32(&firmware[pos]);
			map->size = ang_touch_le32(&firmware[pos + 4u]);
			map->bin = ang_touch_le32(&firmware[pos + 8u]);
			if (g_touch.cfg->hw_crc) {
				map->crc = ang_touch_le32(&firmware[pos + 12u]);
			}
		} else {
			uint32_t base = g_binmap[1].bin;
			uint32_t offset = 0x10u * (part - 2u - info);
			if (base > firmware_size || offset > firmware_size - base ||
			    firmware_size - base - offset < 16u) {
				return -5;
			}
			pos = base + offset;
			map->sram = ang_touch_le32(&firmware[pos]);
			map->size = ang_touch_le32(&firmware[pos + 4u]);
			map->bin = ang_touch_le32(&firmware[pos + 8u]);
			if (g_touch.cfg->hw_crc) {
				map->crc = ang_touch_le32(&firmware[pos + 12u]);
			}
		}
		if (map->bin > firmware_size ||
		    map->size > firmware_size - map->bin) {
			return -6;
		}
		if (!g_touch.cfg->hw_crc) {
			if (map->size == firmware_size - map->bin) {
				return -7;
			}
			map->crc = ang_touch_fw_checksum(&firmware[map->bin], map->size);
		}
	}
	return 0;
}

static int
ang_touch_write_firmware(const uint8_t *firmware, uint32_t firmware_size)
{
	for (uint32_t part = 0; part < g_parts; part++) {
		uint32_t length;
		uint32_t remaining;
		if (g_binmap[part].size == 0) {
			continue;
		}
		remaining = firmware_size - g_binmap[part].bin;
		length = g_binmap[part].size >= remaining ?
		    remaining : g_binmap[part].size + 1u;
		if (ang_touch_write_abs(g_binmap[part].sram,
		    &firmware[g_binmap[part].bin], length) != 0) {
			printf("NVT TOUCH: SRAM write failed part=%u addr=%#x phase=%u status=%#x cmd=%#x len=%u\n",
			    part, g_fail_addr, g_fail_phase, g_spi_status,
			    g_spi_cmd, g_spi_length);
			return -1;
		}
	}
	return 0;
}

static int
ang_touch_check_state(uint8_t minimum, unsigned retries)
{
	uint8_t state[6] = {0};
	for (unsigned i = 0; i <= retries; i++) {
		if (ang_touch_read_abs(g_touch.cfg->event_base + EVT_RESET_DONE,
		    state, sizeof(state)) == 0 &&
		    state[0] >= minimum && state[0] <= ST_MAX) {
			return 0;
		}
		ang_touch_wait_ms(10);
	}
	printf("NVT TOUCH: firmware state timeout (%#x)\n", state[0]);
	return -1;
}

static int
ang_touch_check_firmware_checksum(void)
{
	uint8_t checksums[MAX_PART * 4u];
	if (ang_touch_read_abs(g_touch.cfg->ilm_checksum, checksums,
	    g_parts * 4u) != 0) {
		return -1;
	}
	for (uint32_t part = 0; part < g_parts; part++) {
		uint32_t actual;
		if (g_binmap[part].size == 0) {
			continue;
		}
		actual = ang_touch_le32(&checksums[part * 4u]);
		if (actual != g_binmap[part].crc) {
			printf("NVT TOUCH: firmware checksum mismatch part=%u expected=%#x actual=%#x\n",
			    part, g_binmap[part].crc, actual);
			return -1;
		}
	}
	return 0;
}

static int
ang_touch_set_boot_bank(uint32_t dest, uint32_t sram, uint32_t length_addr,
    uint32_t size, uint32_t golden_addr, uint32_t crc)
{
	uint8_t data[5];
	if (ang_touch_set_page(dest) != 0) {
		return -1;
	}
	data[0] = (uint8_t)(dest & 0x7fu);
	data[1] = (uint8_t)sram;
	data[2] = (uint8_t)(sram >> 8);
	data[3] = (uint8_t)(sram >> 16);
	if (ang_touch_write_raw(data, 4) != 0) {
		return -2;
	}
	data[0] = (uint8_t)(length_addr & 0x7fu);
	data[1] = (uint8_t)size;
	data[2] = (uint8_t)(size >> 8);
	if (ang_touch_write_raw(data, 3) != 0) {
		return -3;
	}
	data[0] = (uint8_t)(golden_addr & 0x7fu);
	data[1] = (uint8_t)crc;
	data[2] = (uint8_t)(crc >> 8);
	data[3] = (uint8_t)(crc >> 16);
	data[4] = (uint8_t)(crc >> 24);
	return ang_touch_write_raw(data, 5);
}

static int
ang_touch_enable_boot_crc(void)
{
	uint8_t value;
	if (ang_touch_read_abs(g_touch.cfg->boot_crc_enable, &value, 1) != 0) {
		return -1;
	}
	value |= 0x80u;
	return ang_touch_write_addr(g_touch.cfg->boot_crc_enable, value);
}

static int
ang_touch_download_firmware(const uint8_t *firmware, uint32_t firmware_size)
{
	int result = ang_touch_parse_firmware(firmware, firmware_size);
	if (result != 0) {
		printf("NVT TOUCH: firmware parse failed (%d)\n", result);
		return -1;
	}

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (g_touch.cfg->hw_crc) {
			result = ang_touch_bootloader_reset();
		} else {
			result = ang_touch_engine_reset();
			if (result == 0) {
				result = ang_touch_bootloader_reset();
			}
			if (result == 0) {
				result = ang_touch_write_addr(
				    g_touch.cfg->event_base + EVT_RESET_DONE, 0);
			}
		}
		if (result != 0) {
			continue;
		}
		if (ang_touch_write_firmware(firmware, firmware_size) != 0) {
			g_touch.page = 0xffffffffu;
			continue;
		}

		if (g_touch.cfg->hw_crc) {
			result = ang_touch_set_boot_bank(g_touch.cfg->ilm_dest,
			    g_binmap[0].sram, g_touch.cfg->ilm_length,
			    g_binmap[0].size, g_touch.cfg->golden_ilm,
			    g_binmap[0].crc);
			if (result == 0) {
				result = ang_touch_set_boot_bank(g_touch.cfg->dlm_dest,
				    g_binmap[1].sram, g_touch.cfg->dlm_length,
				    g_binmap[1].size, g_touch.cfg->golden_dlm,
				    g_binmap[1].crc);
			}
			if (result == 0) {
				result = ang_touch_enable_boot_crc();
			}
			if (result == 0) {
				result = ang_touch_write_addr(
				    g_touch.cfg->event_base + EVT_RESET_DONE, 0);
			}
			if (result == 0) {
				result = ang_touch_write_addr(
				    g_touch.cfg->event_base + EVT_HOST_CMD, 0xae);
			}
			if (result != 0) {
				continue;
			}
		}
		result = ang_touch_write_addr(g_touch.cfg->boot_ready, 1);
		if (result != 0) {
			continue;
		}
		ang_touch_wait_ms(5);
		if (!g_touch.cfg->hw_crc) {
			if (ang_touch_write_addr(g_touch.cfg->boot_ready, 0) != 0 ||
			    ang_touch_write_addr(g_touch.cfg->por_cd, 0xa0) != 0) {
				continue;
			}
		}
		if (ang_touch_check_state(ST_INIT, 25) == 0 &&
		    (g_touch.cfg->hw_crc || ang_touch_check_firmware_checksum() == 0)) {
			printf("NVT TOUCH: firmware download complete\n");
			return 0;
		}
	}
	printf("NVT TOUCH: firmware download failed after retries\n");
	return -1;
}

static void
ang_touch_read_firmware_info(void)
{
	uint8_t info[8];
	if (ang_touch_read_abs(g_touch.cfg->event_base + EVT_FWINFO,
	    info, sizeof(info)) != 0) {
		printf("NVT TOUCH: firmware info read failed\n");
		return;
	}
	if ((uint32_t)info[0] + info[1] == 0xffu) {
		uint32_t width = ((uint32_t)info[4] << 8) | info[5];
		uint32_t height = ((uint32_t)info[6] << 8) | info[7];
		if (width >= 2 && width <= 8192) {
			g_touch.abs_x = width - 1u;
		}
		if (height >= 2 && height <= 8192) {
			g_touch.abs_y = height - 1u;
		}
		printf("NVT TOUCH: fw_ver=%#x x_max=%u y_max=%u (abs %u x %u)\n",
		    info[0], width, height, g_touch.abs_x, g_touch.abs_y);
	} else {
		printf("NVT TOUCH: fwinfo invalid (%02x %02x %02x %02x %02x %02x %02x %02x)\n",
		    info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7]);
	}
}

static int
ang_touch_controller_start(void)
{
	uint8_t id[6] = {0};
	uint32_t event_base;

	if (ang_touch_map_registers() != 0) {
		return -1;
	}
	ang_touch_clock_init();
	ang_touch_pins_init();
	g_touch.page = 0xffffffffu;

	if (ang_touch_identify(id) != 0) {
		printf("NVT TOUCH: no supported Novatek controller (spi=%#x status=%#x)\n",
		    g_spi_cmd, g_spi_status);
		return -1;
	}
	event_base = ang_touch_pick_event_base(id);
	g_touch.cfg = ang_touch_config_for_base(event_base);
	if (g_touch.cfg == NULL) {
		printf("NVT TOUCH: unsupported event map %#x\n", event_base);
		return -1;
	}
	printf("NVT TOUCH: identified event map %#x (hw_crc=%u)\n",
	    event_base, g_touch.cfg->hw_crc ? 1u : 0u);
#if NVT_TOUCH_HAS_FIRMWARE
	printf("NVT TOUCH: uploading BOE DIJING firmware (%u bytes)\n",
	    (uint32_t)nt36525b_djn_len);
	if (ang_touch_download_firmware(nt36525b_djn_bin,
	    (uint32_t)nt36525b_djn_len) != 0) {
		return -1;
	}
#else
	printf("NVT TOUCH: nt36525b_djn.h missing; cannot download firmware\n");
	return -1;
#endif

	if (ang_touch_check_state(ST_REK_FINISH, 300) != 0) {
		printf("NVT TOUCH: ReK did not finish; continuing\n");
	}
	ang_touch_read_firmware_info();
	g_touch.active_mask = 0;
	g_touch.consecutive_errors = 0;
	g_touch.wdt_cnt = 0;
	g_touch.page = 0xffffffffu;
	return 0;
}

static void
ang_touch_release_all(void)
{
	for (unsigned finger = 0; finger < TOUCH_FINGERS; finger++) {
		if ((g_touch.active_mask & (1u << finger)) != 0) {
			hakios_touch_post(HAKIOS_TOUCH_UP, finger,
			    g_touch.last_x[finger], g_touch.last_y[finger]);
		}
	}
	g_touch.active_mask = 0;
}

static int
ang_touch_read_report(void)
{
	uint8_t data[65];
	uint32_t seen = 0;
	if (ang_touch_read_abs(g_touch.cfg->event_base, data, sizeof(data)) != 0) {
		return -1;
	}
	/* WDT / ESD reset detection (matches Linux novatek-nt36525-spi.c) */
	{
		unsigned wdt_match = 0;
		for (unsigned k = 0; k < 6; k++) {
			if (data[k] == 0xfdu || data[k] == 0xfeu) {
				wdt_match++;
			}
		}
		if (wdt_match == 6) {
			if (++g_touch.wdt_cnt > 5) {
				printf("NVT TOUCH: WDT/ESD reset (%02x %02x), reloading firmware\n",
				    data[0], data[1]);
				g_touch.wdt_cnt = 0;
				return -2;
			}
			return 0;
		}
		g_touch.wdt_cnt = 0;
	}
	for (unsigned i = 0; i < TOUCH_FINGERS; i++) {
		uint32_t offset = 6u * i;
		uint32_t id = data[offset] >> 3;
		uint32_t state = data[offset] & 7u;
		uint32_t x;
		uint32_t y;
		uint32_t finger;
		uint32_t nx;
		uint32_t ny;
		if (id == 0 || id > TOUCH_FINGERS || (state != 1 && state != 2)) {
			continue;
		}
		x = ((uint32_t)data[offset + 1] << 4) |
		    (data[offset + 3] >> 4);
		y = ((uint32_t)data[offset + 2] << 4) |
		    (data[offset + 3] & 0x0fu);
		if (x > g_touch.abs_x || y > g_touch.abs_y) {
			continue;
		}
		finger = id - 1u;
		if (hakios_fb_zero_w != 0 && hakios_fb_zero_h != 0) {
			/*
			 * Boot-arg fb_zero=1: the panel shows that part of the surface one pixel to a
			 * pixel (MiniIOMobileFramebuffer.cpp), so place the finger on the surface, not
			 * across the whole of it.
			 */
			nx = ((x + hakios_fb_zero_crop_x) * 65535u) / (hakios_fb_zero_w - 1u);
			ny = ((y + hakios_fb_zero_crop_y) * 65535u) / (hakios_fb_zero_h - 1u);
		} else {
			nx = (x * 65535u) / g_touch.abs_x;
			ny = (y * 65535u) / g_touch.abs_y;
		}
		seen |= 1u << finger;
		if ((g_touch.active_mask & (1u << finger)) == 0) {
			if (g_touch.logged_touches < 8) {
				printf("NVT TOUCH: down f=%u raw=(%u,%u) norm=(%u,%u)\n",
				    finger, x, y, nx, ny);
				g_touch.logged_touches++;
			}
			hakios_touch_post(HAKIOS_TOUCH_DOWN, finger, nx, ny);
			g_touch.last_x[finger] = nx;
			g_touch.last_y[finger] = ny;
		} else if (g_touch.last_x[finger] != nx || g_touch.last_y[finger] != ny) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, finger, nx, ny);
			g_touch.last_x[finger] = nx;
			g_touch.last_y[finger] = ny;
		}
	}
	for (unsigned finger = 0; finger < TOUCH_FINGERS; finger++) {
		uint32_t bit = 1u << finger;
		if ((g_touch.active_mask & bit) != 0 && (seen & bit) == 0) {
			hakios_touch_post(HAKIOS_TOUCH_UP, finger,
			    g_touch.last_x[finger], g_touch.last_y[finger]);
		}
	}
	g_touch.active_mask = seen;
	return 0;
}

static void
ang_touch_thread(void *argument, wait_result_t result)
{
	(void)argument;
	(void)result;
	for (;;) {
		if (ang_touch_controller_start() != 0) {
			ang_touch_wait_ms(2000);
			continue;
		}
		while (g_touch.cfg != NULL) {
			int r = ang_touch_read_report();
			if (r == -2) {
				ang_touch_release_all();
				g_touch.cfg = NULL;
				g_touch.page = 0xffffffffu;
				break;
			}
			if (r != 0) {
				g_touch.consecutive_errors++;
				if (g_touch.consecutive_errors == 1 ||
				    (g_touch.consecutive_errors % 4u) == 0) {
					printf("NVT TOUCH: read failed addr=%#x phase=%u status=%#x cmd=%#x len=%u errors=%u\n",
					    g_fail_addr, g_fail_phase, g_spi_status,
					    g_spi_cmd, g_spi_length, g_touch.consecutive_errors);
				}
				if (g_touch.consecutive_errors >= TOUCH_MAX_ERRORS) {
					ang_touch_release_all();
					g_touch.cfg = NULL;
					g_touch.page = 0xffffffffu;
					break;
				}
			} else {
				g_touch.consecutive_errors = 0;
			}
			ang_touch_wait_ms(TOUCH_POLL_MS);
		}
	}
}

void
mtk_touch_nvt_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t which = 3;
	thread_t thread = THREAD_NULL;
	kern_return_t result;
	if (board == NULL || (board->features & HAKIOS_HAS_TOUCH_NT36525B) == 0) {
		return;
	}
	if (PE_parse_boot_argn("touchscreen", &which, sizeof(which)) && which != 3) {
		printf("NVT TOUCH: touchscreen=%u, not starting\n", which);
		return;
	}
	if (g_touch.started) {
		return;
	}
	g_touch.started = true;
	result = kernel_thread_start(ang_touch_thread, NULL, &thread);
	if (result == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		g_touch.started = false;
		printf("NVT TOUCH: kernel_thread_start failed (%d)\n", result);
	}
}
