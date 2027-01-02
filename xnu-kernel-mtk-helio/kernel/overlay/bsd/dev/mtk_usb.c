/*
 * MediaTek MT6765 MUSB Peripheral + USB2 T-PHY driver (dandelion: usb@11200000, usb-phy@11cc0800).
 * Gated on boot-arg mtk_usb=1.
 * Composite IAD device (VID 0x0525 / PID 0xA4AA):
 *   - Function 0 (Ifaces 0,1): CDC-NCM USB Ethernet (en1, MAC 02:48:61:6b:69:01)
 *   - Function 1 (Ifaces 2,3): CDC-ACM USB Serial (COMx / ttyACM0)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void hakios_host_keep_add(const char *format, ...) __printflike(1, 2);

#define MUSB_PA                 0x11200000ULL
#define U2PHY_PA                0x11cc0800ULL
#define TOPCKGEN_PA             0x10000000ULL
#define INFRACFG_AO_PA          0x10001000ULL

/* Mentor MUSB registers */
#define MUSB_FADDR              0x00
#define MUSB_POWER              0x01
#define MUSB_INTRTX             0x02
#define MUSB_INTRRX             0x04
#define MUSB_INTRTXE            0x06
#define MUSB_INTRRXE            0x08
#define MUSB_INTRUSB            0x0A
#define MUSB_INTRUSBE           0x0B
#define MUSB_INDEX              0x0E

#define MUSB_TXMAXP             0x10
#define MUSB_CSR0               0x12
#define MUSB_TXCSR              0x12
#define MUSB_RXMAXP             0x14
#define MUSB_RXCSR              0x16
#define MUSB_COUNT0             0x18
#define MUSB_RXCOUNT            0x18
#define MUSB_FIFO(ep)           (0x20 + ((ep) * 4))
#define MUSB_DEVCTL             0x60
#define MUSB_TXFIFOSZ           0x62
#define MUSB_RXFIFOSZ           0x63
#define MUSB_TXFIFOADD          0x64
#define MUSB_RXFIFOADD          0x66
#define MUSB_HWVERS             0x6C

#define POWER_RESET             (1u << 3)
#define POWER_HSMODE            (1u << 4)
#define POWER_HSENAB            (1u << 5)
#define POWER_SOFTCONN          (1u << 6)

#define INTRUSB_RESET           (1u << 2)

#define CSR0_RXPKTRDY           (1u << 0)
#define CSR0_TXPKTRDY           (1u << 1)
#define CSR0_SENTSTALL          (1u << 2)
#define CSR0_DATAEND            (1u << 3)
#define CSR0_SETUPEND           (1u << 4)
#define CSR0_SENDSTALL          (1u << 5)
#define CSR0_SVCRXPKTRDY        (1u << 6)
#define CSR0_SVCSETUPEND        (1u << 7)

#define TXCSR_TXPKTRDY          (1u << 0)
#define TXCSR_FLUSHFIFO         (1u << 3)
#define TXCSR_CLRDATATOG        (1u << 6)
#define RXCSR_RXPKTRDY          (1u << 0)
#define RXCSR_FLUSHFIFO         (1u << 4)
#define RXCSR_CLRDATATOG        (1u << 7)

#define U2PHY_ACR6              0x18
#define U2PHY_DTM0              0x68
#define U2PHY_DTM1              0x6C

static volatile uint8_t *musb;
static volatile uint32_t *u2phy;
static volatile uint32_t *topckgen;
static volatile uint32_t *infracfg;

static inline void phy_set32(uint32_t off, uint32_t mask) { u2phy[off / 4] |= mask; }
static inline void phy_clr32(uint32_t off, uint32_t mask) { u2phy[off / 4] &= ~mask; }
static inline uint8_t  rd8(uint32_t r)  { return *(volatile uint8_t *)(musb + r); }
static inline void     wr8(uint32_t r, uint8_t v)  { *(volatile uint8_t *)(musb + r) = v; }
static inline uint16_t rd16(uint32_t r) { return *(volatile uint16_t *)(musb + r); }
static inline void     wr16(uint32_t r, uint16_t v) { *(volatile uint16_t *)(musb + r) = v; }

#define say_usb(fmt, ...) do { printf("mtk_usb: " fmt "\n", ##__VA_ARGS__); hakios_host_keep_add("mtk_usb: " fmt, ##__VA_ARGS__); } while (0)

/* USB state */
static uint8_t dev_addr;
static bool set_addr_pending;
static uint8_t cur_config;
static bool ncm_active;
static bool dtr_active;
static uint8_t line_coding[7] = { 0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08 };

/* EP0 state */
static const uint8_t *ep0_tx_ptr;
static uint32_t ep0_tx_len;
static uint8_t ep0_rx_mode; /* 0=none, 1=line_coding, 2=sink */
static uint16_t ep0_rx_rem;
static uint16_t ntb_format;
static const uint8_t ntb_params[28] = {
	28, 0,          /* wLength = 28 */
	0x01, 0x00,     /* bmNtbFormatsSupported = NTB-16 */
	0x00, 0x08, 0x00, 0x00, /* dwNtbInMaxSize = 2048 */
	4, 0,           /* wNdpInDivisor = 4 */
	0, 0,           /* wNdpInPayloadRemainder = 0 */
	4, 0,           /* wNdpInAlignment = 4 */
	0, 0,           /* wReserved */
	0x00, 0x08, 0x00, 0x00, /* dwNtbOutMaxSize = 2048 */
	4, 0,           /* wNdpOutDivisor = 4 */
	0, 0,           /* wNdpOutPayloadRemainder = 0 */
	4, 0,           /* wNdpOutAlignment = 4 */
	1, 0            /* wNdpOutMaxDatagrams = 1 */
};

/* ACM Serial TX ring */
#define USB_TX_RING 8192
static char usb_tx_buf[USB_TX_RING];
static uint32_t usb_tx_head, usb_tx_tail;
static LCK_GRP_DECLARE(usb_lck_grp, "hakios-usb");
static LCK_MTX_DECLARE(usb_tx_mtx, &usb_lck_grp);

/* NCM Ethernet TX queue & RX buffer + ifnet en1 */
#define NCM_TX_SLOTS    16
#define NCM_MAX_FRAME   1536
static uint8_t ncm_tx_frames[NCM_TX_SLOTS][NCM_MAX_FRAME];
static uint16_t ncm_tx_lens[NCM_TX_SLOTS];
static uint32_t ncm_tx_head, ncm_tx_tail;
static LCK_MTX_DECLARE(usb_net_mtx, &usb_lck_grp);
static uint8_t ncm_rx_buf[2048];
static uint32_t ncm_rx_len;
static uint16_t ncm_tx_seq;
static ifnet_t usb_ifp;
static const uint8_t usb_mac[6] = { 0x02, 0x48, 0x61, 0x6b, 0x69, 0x02 };

void
mtk_usb_serial_write(const char *s, size_t len)
{
	if (musb == NULL || s == NULL || len == 0) {
		return;
	}
	lck_mtx_lock(&usb_tx_mtx);
	for (size_t i = 0; i < len; i++) {
		uint32_t next = (usb_tx_head + 1) % USB_TX_RING;
		if (next == usb_tx_tail) {
			usb_tx_tail = (usb_tx_tail + 1) % USB_TX_RING;
		}
		usb_tx_buf[usb_tx_head] = s[i];
		usb_tx_head = next;
	}
	lck_mtx_unlock(&usb_tx_mtx);
}

/* ---- XNU en1 (CDC-NCM Ethernet) ---- */

static errno_t
usb_net_output(ifnet_t ifp, mbuf_t packet)
{
	size_t length = mbuf_pkthdr_len(packet);
	bool queued = false;

	if (ncm_active && length >= ETHER_HDR_LEN && length <= ETHER_MAX_LEN) {
		bpf_tap_out(ifp, DLT_EN10MB, packet, NULL, 0);
		lck_mtx_lock(&usb_net_mtx);
		uint32_t next = (ncm_tx_head + 1) % NCM_TX_SLOTS;
		if (next != ncm_tx_tail && mbuf_copydata(packet, 0, length, ncm_tx_frames[ncm_tx_head]) == 0) {
			ncm_tx_lens[ncm_tx_head] = (uint16_t)length;
			ncm_tx_head = next;
			queued = true;
		}
		lck_mtx_unlock(&usb_net_mtx);
	}
	if (queued) {
		ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	} else {
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

static void
usb_net_input(const uint8_t *frame, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (uint32_t)length };
	unsigned int chunks = 1;
	mbuf_t packet = NULL;
	char *header;

	if (usb_ifp == NULL || length < ETHER_HDR_LEN || length > ETHER_MAX_LEN ||
	    mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &packet) != 0) {
		return;
	}
	if (mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		return;
	}
	header = mbuf_data(packet);
	mbuf_pkthdr_setrcvif(packet, usb_ifp);
	mbuf_pkthdr_setheader(packet, header);
	mbuf_pkthdr_adjustlen(packet, -ETHER_HDR_LEN);
	mbuf_setdata(packet, header + ETHER_HDR_LEN, length - ETHER_HDR_LEN);
	bpf_tap_in(usb_ifp, DLT_EN10MB, packet, header, ETHER_HDR_LEN);
	ifnet_input(usb_ifp, packet, &stats);
}

static errno_t
usb_net_ioctl(ifnet_t ifp, u_long command, void *data)
{
	const int media[] = { IFM_ETHER | IFM_AUTO };
	struct ifreq *request = data;
	struct ifmediareq *media_request = data;
	user_addr_t list;
	errno_t error = 0;

	switch (command) {
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		break;
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)media_request)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)media_request)->ifmu_ulist);
		media_request->ifm_active = media_request->ifm_current = media[0];
		media_request->ifm_mask = 0;
		media_request->ifm_status = IFM_AVALID | (ncm_active ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && media_request->ifm_count > 0) {
			error = copyout(media, list, sizeof(media));
		}
		media_request->ifm_count = 1;
		break;
	case SIOCGIFDEVMTU:
		request->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		request->ifr_devmtu.ifdm_max = ETHERMTU;
		request->ifr_devmtu.ifdm_min = IF_MINMTU;
		break;
	case SIOCSIFMTU:
		error = request->ifr_mtu > ETHERMTU || request->ifr_mtu < IF_MINMTU ? EINVAL : ifnet_set_mtu(ifp, request->ifr_mtu);
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}
	return error;
}

static void
usb_net_link_event(bool up)
{
	_Alignas(struct kern_event_msg) char message[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *header = (struct kern_event_msg *)message;
	struct net_event_data *about = (struct net_event_data *)(header + 1);

	if (usb_ifp == NULL) {
		return;
	}
	header->total_size = sizeof(message);
	header->vendor_code = KEV_VENDOR_APPLE;
	header->kev_class = KEV_NETWORK_CLASS;
	header->kev_subclass = KEV_DL_SUBCLASS;
	header->event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
	about->if_family = ifnet_family(usb_ifp);
	about->if_unit = ifnet_unit(usb_ifp);
	strlcpy(about->if_name, ifnet_name(usb_ifp), IFNAMSIZ);
	ifnet_event(usb_ifp, header);
}

static void
usb_net_attach(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-en1",
		.uniqueid_len = 11,
		.name = "en",
		.unit = 1,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_ANY,
		.type = IFT_ETHER,
		.output = usb_net_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = usb_net_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	errno_t error = ifnet_allocate_extended(&init, &ifp);

	if (error != 0) {
		say_usb("en1 allocate failed: %d", error);
		return;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, 480 * 1000 * 1000);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);
	if ((error = ifnet_attach(ifp, NULL)) != 0) {
		say_usb("en1 attach failed: %d", error);
		ifnet_release(ifp);
		return;
	}
	ifnet_set_lladdr(ifp, usb_mac, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	usb_ifp = ifp;
	say_usb("en1 attached (USB CDC-NCM)");
}

/* ---- USB Descriptors: Composite CDC-NCM + CDC-ACM ---- */

static const uint8_t desc_device[18] = {
	18, 0x01, 0x00, 0x02,           /* USB 2.00 */
	0xEF, 0x02, 0x01, 64,           /* Misc / Common / IAD */
	0x25, 0x05, 0xAA, 0xA4,         /* VID 0x0525, PID 0xA4AA */
	0x00, 0x01, 1, 2, 3, 1
};

#define CFG_LEN 160
static const uint8_t desc_config_hs[CFG_LEN] = {
	/* Configuration Descriptor (9) */
	9, 0x02, CFG_LEN, 0, 4, 1, 0, 0xC0, 50,
	/* IAD 0: CDC-NCM (8) */
	8, 0x0B, 0, 2, 0x02, 0x0D, 0x00, 0,
	/* Iface 0: NCM Control (9) */
	9, 0x04, 0, 0, 1, 0x02, 0x0D, 0x00, 0,
	/* Header FD (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* Union FD (5) */
	5, 0x24, 0x06, 0, 1,
	/* Ethernet Networking FD (13) */
	13, 0x24, 0x0F, 4, 0,0,0,0, 0xEA, 0x05, 0, 0, 0,
	/* NCM FD (6) */
	6, 0x24, 0x1A, 0x00, 0x01, 0x00,
	/* EP3 IN Interrupt (7) */
	7, 0x05, 0x83, 0x03, 16, 0, 9,
	/* Iface 1 Alt 0: NCM Data idle (9) */
	9, 0x04, 1, 0, 0, 0x0A, 0x00, 0x01, 0,
	/* Iface 1 Alt 1: NCM Data active (9) */
	9, 0x04, 1, 1, 2, 0x0A, 0x00, 0x01, 0,
	/* EP1 IN Bulk (7) */
	7, 0x05, 0x81, 0x02, 0x00, 0x02, 0,
	/* EP2 OUT Bulk (7) */
	7, 0x05, 0x02, 0x02, 0x00, 0x02, 0,

	/* IAD 1: CDC-ACM (8) */
	8, 0x0B, 2, 2, 0x02, 0x02, 0x01, 0,
	/* Iface 2: ACM Control (9) */
	9, 0x04, 2, 0, 1, 0x02, 0x02, 0x01, 0,
	/* Header FD (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* Call Management FD (5) */
	5, 0x24, 0x01, 0x00, 3,
	/* ACM FD (4) */
	4, 0x24, 0x02, 0x02,
	/* Union FD (5) */
	5, 0x24, 0x06, 2, 3,
	/* EP6 IN Interrupt (7) */
	7, 0x05, 0x86, 0x03, 16, 0, 16,
	/* Iface 3: ACM Data (9) */
	9, 0x04, 3, 0, 2, 0x0A, 0x00, 0x00, 0,
	/* EP4 IN Bulk (7) */
	7, 0x05, 0x84, 0x02, 0x00, 0x02, 0,
	/* EP5 OUT Bulk (7) */
	7, 0x05, 0x05, 0x02, 0x00, 0x02, 0
};

static const uint8_t desc_str0[] = { 4, 0x03, 0x09, 0x04 };
static const uint8_t desc_str1[] = { 14, 0x03, 'H',0,'a',0,'k',0,'i',0,'O',0,'S',0 };
static const uint8_t desc_str2[] = { 32, 0x03, 'H',0,'a',0,'k',0,'i',0,'O',0,'S',0,' ',0,'U',0,'S',0,'B',0,' ',0,'N',0,'e',0,'t',0 };
static const uint8_t desc_str3[] = { 20, 0x03, 'd',0,'a',0,'n',0,'d',0,'e',0,'l',0,'i',0,'o',0,'n',0 };
static const uint8_t desc_str4[] = { 26, 0x03, '0',0,'2',0,'4',0,'8',0,'6',0,'1',0,'6',0,'B',0,'6',0,'9',0,'0',0,'1',0 };
static const uint8_t desc_zero2[2] = { 0, 0 };

static void
fifo_write(uint8_t ep, const uint8_t *data, uint32_t len)
{
	uint32_t fifo = MUSB_FIFO(ep);
	for (uint32_t i = 0; i < len; i++) {
		wr8(fifo, data[i]);
	}
}

static void
fifo_read(uint8_t ep, uint8_t *data, uint32_t len)
{
	uint32_t fifo = MUSB_FIFO(ep);
	for (uint32_t i = 0; i < len; i++) {
		data[i] = rd8(fifo);
	}
}

static void
ep0_send_chunk(void)
{
	uint32_t n = ep0_tx_len > 64 ? 64 : ep0_tx_len;
	uint16_t csr = CSR0_TXPKTRDY;

	if (n > 0) {
		fifo_write(0, ep0_tx_ptr, n);
		ep0_tx_ptr += n;
		ep0_tx_len -= n;
	}
	if (ep0_tx_len == 0 && n < 64) {
		csr |= CSR0_DATAEND;
	}
	wr8(MUSB_INDEX, 0);
	wr16(MUSB_CSR0, csr);
}

static void
ep_configure(void)
{
	bool hs = (rd8(MUSB_POWER) & POWER_HSMODE) != 0;
	uint16_t maxp = hs ? 512 : 64;

	/* EP1 IN NCM Bulk: 512B @ 64 */
	wr8(MUSB_INDEX, 1); wr16(MUSB_TXMAXP, maxp); wr8(MUSB_TXFIFOSZ, 6); wr16(MUSB_TXFIFOADD, 8);
	wr16(MUSB_TXCSR, TXCSR_CLRDATATOG | TXCSR_FLUSHFIFO);
	/* EP2 OUT NCM Bulk: 512B @ 576 */
	wr8(MUSB_INDEX, 2); wr16(MUSB_RXMAXP, maxp); wr8(MUSB_RXFIFOSZ, 6); wr16(MUSB_RXFIFOADD, 72);
	wr16(MUSB_RXCSR, RXCSR_CLRDATATOG | RXCSR_FLUSHFIFO);
	/* EP3 IN NCM Int: 16B @ 1088 */
	wr8(MUSB_INDEX, 3); wr16(MUSB_TXMAXP, 16); wr8(MUSB_TXFIFOSZ, 1); wr16(MUSB_TXFIFOADD, 136);
	wr16(MUSB_TXCSR, TXCSR_CLRDATATOG | TXCSR_FLUSHFIFO);
	/* EP4 IN ACM Bulk: 512B @ 1152 */
	wr8(MUSB_INDEX, 4); wr16(MUSB_TXMAXP, maxp); wr8(MUSB_TXFIFOSZ, 6); wr16(MUSB_TXFIFOADD, 144);
	wr16(MUSB_TXCSR, TXCSR_CLRDATATOG | TXCSR_FLUSHFIFO);
	/* EP5 OUT ACM Bulk: 512B @ 1664 */
	wr8(MUSB_INDEX, 5); wr16(MUSB_RXMAXP, maxp); wr8(MUSB_RXFIFOSZ, 6); wr16(MUSB_RXFIFOADD, 208);
	wr16(MUSB_RXCSR, RXCSR_CLRDATATOG | RXCSR_FLUSHFIFO);
	/* EP6 IN ACM Int: 16B @ 2176 */
	wr8(MUSB_INDEX, 6); wr16(MUSB_TXMAXP, 16); wr8(MUSB_TXFIFOSZ, 1); wr16(MUSB_TXFIFOADD, 272);
	wr16(MUSB_TXCSR, TXCSR_CLRDATATOG | TXCSR_FLUSHFIFO);

	wr8(MUSB_INDEX, 0);
}

static void
ncm_send_notify(void)
{
	/* NETWORK_CONNECTION (connected=1) + CONNECTION_SPEED_CHANGE (480 Mbps) on EP3 IN */
	static const uint8_t conn[8] = { 0xA1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
	static const uint8_t spd[16] = {
		0xA1, 0x2A, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00,
		0x00, 0x1E, 0x9C, 0x1C, 0x00, 0x1E, 0x9C, 0x1C /* 480000000 bps */
	};

	wr8(MUSB_INDEX, 3);
	if (!(rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY)) {
		fifo_write(3, conn, sizeof(conn));
		wr16(MUSB_TXCSR, TXCSR_TXPKTRDY);
		for (int w = 0; w < 100 && (rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY); w++) {
			delay_for_interval(50, NSEC_PER_USEC);
		}
	}
	if (!(rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY)) {
		fifo_write(3, spd, sizeof(spd));
		wr16(MUSB_TXCSR, TXCSR_TXPKTRDY);
	}
	wr8(MUSB_INDEX, 0);
}

static void
handle_ep0(void)
{
	uint16_t csr;

	wr8(MUSB_INDEX, 0);
	csr = rd16(MUSB_CSR0);
	if (csr & CSR0_SENTSTALL) {
		wr16(MUSB_CSR0, csr & ~CSR0_SENTSTALL);
		ep0_tx_len = 0;
	}
	if (csr & CSR0_SETUPEND) {
		wr16(MUSB_CSR0, CSR0_SVCSETUPEND);
		ep0_tx_len = 0;
		ep0_rx_mode = 0;
	}
	if (set_addr_pending && !(csr & CSR0_TXPKTRDY)) {
		wr8(MUSB_FADDR, dev_addr);
		set_addr_pending = false;
	}
	if (ep0_tx_len > 0 && !(csr & CSR0_TXPKTRDY)) {
		ep0_send_chunk();
		return;
	}
	if (!(csr & CSR0_RXPKTRDY)) {
		return;
	}

	uint16_t cnt = rd16(MUSB_COUNT0);
	if (ep0_rx_mode != 0) {
		uint8_t tmp[64];
		uint32_t n = cnt > 64 ? 64 : cnt;
		fifo_read(0, ep0_rx_mode == 1 && n <= 7 ? line_coding : tmp, n);
		ep0_rx_rem = ep0_rx_rem > n ? (uint16_t)(ep0_rx_rem - n) : 0;
		if (ep0_rx_rem == 0) {
			ep0_rx_mode = 0;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
		} else {
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
		}
		return;
	}
	if (cnt != 8) {
		wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
		return;
	}

	uint8_t setup[8];
	fifo_read(0, setup, 8);
	uint8_t bmRequestType = setup[0];
	uint8_t bRequest = setup[1];
	uint16_t wValue = (uint16_t)(setup[2] | (setup[3] << 8));
	uint16_t wIndex = (uint16_t)(setup[4] | (setup[5] << 8));
	uint16_t wLength = (uint16_t)(setup[6] | (setup[7] << 8));

	ep0_tx_ptr = NULL;
	ep0_tx_len = 0;

	if ((bmRequestType & 0x60) == 0x00) {
		if (bRequest == 0x05) { /* SET_ADDRESS */
			dev_addr = (uint8_t)(wValue & 0x7f);
			set_addr_pending = true;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
			for (int w = 0; w < 100; w++) {
				if ((rd16(MUSB_INTRTX) & 1) || !(rd16(MUSB_CSR0) & CSR0_DATAEND)) {
					wr8(MUSB_FADDR, dev_addr);
					set_addr_pending = false;
					break;
				}
				delay_for_interval(10, NSEC_PER_USEC);
			}
			return;
		}
		if (bRequest == 0x06) { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(wValue >> 8);
			uint8_t didx = (uint8_t)(wValue & 0xff);
			const uint8_t *p = NULL;
			uint32_t l = 0;

			if (dtype == 1) { p = desc_device; l = sizeof(desc_device); }
			else if (dtype == 2) { p = desc_config_hs; l = CFG_LEN; }
			else if (dtype == 3) {
				if (didx == 0) { p = desc_str0; l = sizeof(desc_str0); }
				else if (didx == 1) { p = desc_str1; l = sizeof(desc_str1); }
				else if (didx == 2) { p = desc_str2; l = sizeof(desc_str2); }
				else if (didx == 3) { p = desc_str3; l = sizeof(desc_str3); }
				else if (didx == 4) { p = desc_str4; l = sizeof(desc_str4); }
			}
			if (p != NULL) {
				ep0_tx_ptr = p;
				ep0_tx_len = l < wLength ? l : wLength;
				wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
				ep0_send_chunk();
				return;
			}
		}
		if (bRequest == 0x09) { /* SET_CONFIGURATION */
			cur_config = (uint8_t)(wValue & 0xff);
			if (cur_config != 0) {
				ep_configure();
				say_usb("configured (%s)", (rd8(MUSB_POWER) & POWER_HSMODE) ? "HS" : "FS");
			}
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
			return;
		}
		if (bRequest == 0x0B) { /* SET_INTERFACE */
			if (wIndex == 1) {
				bool up = (wValue == 1);
				ncm_active = up;
				ncm_rx_len = 0;
				wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
				usb_net_link_event(up);
				if (up) {
					if (usb_ifp != NULL) {
						ifnet_set_flags(usb_ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
					}
					ncm_send_notify();
					say_usb("CDC-NCM link up (en1)");
				}
				return;
			}
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
			return;
		}
		if (bRequest == 0x00) { /* GET_STATUS */
			ep0_tx_ptr = desc_zero2;
			ep0_tx_len = wLength < 2 ? wLength : 2;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			ep0_send_chunk();
			return;
		}
	} else if ((bmRequestType & 0x60) == 0x20) {
		if (bRequest == 0x80) { /* NCM GET_NTB_PARAMETERS */
			ep0_tx_ptr = ntb_params;
			ep0_tx_len = wLength < 28 ? wLength : 28;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			ep0_send_chunk();
			return;
		}
		if (bRequest == 0x83) { /* NCM GET_NTB_FORMAT */
			ep0_tx_ptr = (const uint8_t *)&ntb_format;
			ep0_tx_len = wLength < 2 ? wLength : 2;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			ep0_send_chunk();
			return;
		}
		if (bRequest == 0x84 || bRequest == 0x43) { /* SET_NTB_FORMAT / SET_ETHERNET_PACKET_FILTER */
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
			return;
		}
		if (bRequest == 0x86 || bRequest == 0x82) { /* SET_NTB_INPUT_SIZE / SET_NTB_MAX_DATAGRAM_SIZE */
			ep0_rx_mode = 2;
			ep0_rx_rem = wLength;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			return;
		}
		if (bRequest == 0x20) { /* ACM SET_LINE_CODING */
			ep0_rx_mode = 1;
			ep0_rx_rem = wLength;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			return;
		}
		if (bRequest == 0x21) { /* ACM GET_LINE_CODING */
			ep0_tx_ptr = line_coding;
			ep0_tx_len = wLength < 7 ? wLength : 7;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY);
			ep0_send_chunk();
			return;
		}
		if (bRequest == 0x22) { /* ACM SET_CONTROL_LINE_STATE */
			bool was = dtr_active;
			dtr_active = (wValue & 1) != 0;
			wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_DATAEND);
			if (dtr_active && !was) {
				mtk_usb_serial_write("\r\n[HakiOS USB Serial connected]\r\n", 33);
			}
			return;
		}
	}

	wr16(MUSB_CSR0, CSR0_SVCRXPKTRDY | CSR0_SENDSTALL);
}

static void
ncm_tx_frame(const uint8_t *eth, uint16_t eth_len)
{
	uint8_t ntb[28 + NCM_MAX_FRAME];
	uint16_t total = (uint16_t)(28 + eth_len);
	uint16_t seq = ncm_tx_seq++;
	bool hs = (rd8(MUSB_POWER) & POWER_HSMODE) != 0;
	uint16_t maxp = hs ? 512 : 64;

	/* NTH16 */
	ntb[0] = 'N'; ntb[1] = 'C'; ntb[2] = 'M'; ntb[3] = 'H';
	ntb[4] = 12; ntb[5] = 0;
	ntb[6] = (uint8_t)(seq & 0xff); ntb[7] = (uint8_t)(seq >> 8);
	ntb[8] = (uint8_t)(total & 0xff); ntb[9] = (uint8_t)(total >> 8);
	ntb[10] = 12; ntb[11] = 0;
	/* NDP16 */
	ntb[12] = 'N'; ntb[13] = 'C'; ntb[14] = 'M'; ntb[15] = '0';
	ntb[16] = 16; ntb[17] = 0;
	ntb[18] = 0; ntb[19] = 0;
	ntb[20] = 28; ntb[21] = 0;
	ntb[22] = (uint8_t)(eth_len & 0xff); ntb[23] = (uint8_t)(eth_len >> 8);
	ntb[24] = 0; ntb[25] = 0; ntb[26] = 0; ntb[27] = 0;
	memcpy(ntb + 28, eth, eth_len);

	static uint32_t tx_said;
	if (tx_said < 5) {
		tx_said++;
		say_usb("NCM TX %u bytes (type %02x%02x)", eth_len, eth[12], eth[13]);
	}
	wr8(MUSB_INDEX, 1);
	uint32_t off = 0;
	while (off < total) {
		for (int w = 0; w < 500 && (rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY); w++) {
			delay_for_interval(10, NSEC_PER_USEC);
		}
		if (rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY) {
			break;
		}
		uint16_t chunk = (uint16_t)((total - off) > maxp ? maxp : (total - off));
		fifo_write(1, ntb + off, chunk);
		wr16(MUSB_TXCSR, TXCSR_TXPKTRDY);
		off += chunk;
	}
	if ((total % maxp) == 0) {
		for (int w = 0; w < 500 && (rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY); w++) {
			delay_for_interval(10, NSEC_PER_USEC);
		}
		if (!(rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY)) {
			wr16(MUSB_TXCSR, TXCSR_TXPKTRDY);
		}
	}
	wr8(MUSB_INDEX, 0);
}

static void
ncm_poll_rx(void)
{
	wr8(MUSB_INDEX, 2);
	while (rd16(MUSB_RXCSR) & RXCSR_RXPKTRDY) {
		uint16_t rcnt = rd16(MUSB_RXCOUNT);
		if (ncm_rx_len + rcnt <= sizeof(ncm_rx_buf)) {
			fifo_read(2, ncm_rx_buf + ncm_rx_len, rcnt);
			ncm_rx_len += rcnt;
		} else {
			uint8_t tmp[64];
			while (rcnt > 0) {
				uint16_t c = rcnt > 64 ? 64 : rcnt;
				fifo_read(2, tmp, c);
				rcnt -= c;
			}
			ncm_rx_len = 0;
		}
		wr16(MUSB_RXCSR, rd16(MUSB_RXCSR) & ~RXCSR_RXPKTRDY);

		if (ncm_rx_len >= 12 && ncm_rx_buf[0] == 'N' && ncm_rx_buf[1] == 'C' &&
		    ncm_rx_buf[2] == 'M' && ncm_rx_buf[3] == 'H') {
			uint16_t blk = (uint16_t)(ncm_rx_buf[8] | (ncm_rx_buf[9] << 8));
			uint16_t ndp = (uint16_t)(ncm_rx_buf[10] | (ncm_rx_buf[11] << 8));
			if (blk >= 28 && blk <= ncm_rx_len && ndp >= 12 && ndp + 16 <= blk) {
				uint16_t ndp_len = (uint16_t)(ncm_rx_buf[ndp + 4] | (ncm_rx_buf[ndp + 5] << 8));
				for (uint16_t p = (uint16_t)(ndp + 8); p + 4 <= ndp + ndp_len && p + 4 <= blk; p += 4) {
					uint16_t idx = (uint16_t)(ncm_rx_buf[p] | (ncm_rx_buf[p + 1] << 8));
					uint16_t dlen = (uint16_t)(ncm_rx_buf[p + 2] | (ncm_rx_buf[p + 3] << 8));
					if (idx == 0 && dlen == 0) {
						break;
					}
					if (dlen >= ETHER_HDR_LEN && idx + dlen <= blk) {
						static uint32_t rx_said;
						if (rx_said < 5) {
							rx_said++;
							say_usb("NCM RX %u bytes (type %02x%02x)", dlen,
							    ncm_rx_buf[idx + 12], ncm_rx_buf[idx + 13]);
						}
						usb_net_input(ncm_rx_buf + idx, dlen);
					}
				}
				ncm_rx_len = 0;
			}
		} else if (ncm_rx_len > 0) {
			ncm_rx_len = 0;
		}
	}
	wr8(MUSB_INDEX, 0);
}

static void
usb_thread(__unused void *arg, __unused wait_result_t wr)
{
	usb_net_attach();

	musb = (volatile uint8_t *)ml_io_map(MUSB_PA, 0x1000);
	u2phy = (volatile uint32_t *)ml_io_map(U2PHY_PA, 0x1000);
	topckgen = (volatile uint32_t *)ml_io_map(TOPCKGEN_PA, 0x1000);
	infracfg = (volatile uint32_t *)ml_io_map(INFRACFG_AO_PA, 0x1000);
	if (musb == NULL || u2phy == NULL || topckgen == NULL || infracfg == NULL) {
		say_usb("cannot map MUSB/U2PHY/clocks");
		return;
	}

	topckgen[0x0094 / 4] = (1u << 16);
	topckgen[0x0098 / 4] = (1u << 23);
	topckgen[0x0004 / 4] = (1u << 22);
	infracfg[0x0084 / 4] = (1u << 8);
	delay_for_interval(10, NSEC_PER_MSEC);

	delay_for_interval(1, NSEC_PER_MSEC);
	phy_clr32(0x68, 1u << 26);
	phy_clr32(0x6c, 1u << 16);
	phy_clr32(0x20, (1u << 9) | (1u << 8));
	phy_clr32(0x18, 1u << 23);
	phy_set32(0x20, 1u << 18);
	phy_clr32(0x20, (1u << 16) | (1u << 17));
	phy_set32(0x18, 1u << 20);
	phy_clr32(0x68, 1u << 18);
	phy_clr32(0x18, 0xffu << 24);
	phy_set32(0x18, 0x40u << 24);
	delay_for_interval(1, NSEC_PER_MSEC);
	phy_clr32(0x6c, 0x10u);
	phy_set32(0x6c, 0x2fu);
	phy_set32(0x6c, 0x3f00u);

	wr8(MUSB_POWER, rd8(MUSB_POWER) & ~POWER_SOFTCONN);
	delay_for_interval(50, NSEC_PER_MSEC);
	wr16(MUSB_INTRTXE, 0);
	wr16(MUSB_INTRRXE, 0);
	wr8(MUSB_INTRUSBE, 0);
	wr8(MUSB_INTRUSB, 0xff);
	wr16(MUSB_INTRTX, 0xffff);
	wr16(MUSB_INTRRX, 0xffff);
	wr8(MUSB_POWER, POWER_HSENAB | POWER_SOFTCONN);

	for (;;) {
		uint8_t iusb = rd8(MUSB_INTRUSB);
		uint16_t itx = rd16(MUSB_INTRTX);
		uint16_t irx = rd16(MUSB_INTRRX);

		if (iusb) { wr8(MUSB_INTRUSB, iusb); }
		if (itx)  { wr16(MUSB_INTRTX, itx); }
		if (irx)  { wr16(MUSB_INTRRX, irx); }

		if (iusb & INTRUSB_RESET) {
			dev_addr = 0;
			set_addr_pending = false;
			cur_config = 0;
			ncm_active = false;
			dtr_active = false;
			ep0_tx_len = 0;
			ep0_rx_mode = 0;
			ncm_rx_len = 0;
			wr8(MUSB_FADDR, 0);
			wr8(MUSB_INDEX, 0);
			wr8(MUSB_TXFIFOSZ, 3);
			wr16(MUSB_TXFIFOADD, 0);
			wr8(MUSB_RXFIFOSZ, 3);
			wr16(MUSB_RXFIFOADD, 0);
			usb_net_link_event(false);
		}

		wr8(MUSB_INDEX, 0);
		if ((itx & 1) || (rd16(MUSB_CSR0) & (CSR0_RXPKTRDY | CSR0_SENTSTALL | CSR0_SETUPEND))) {
			handle_ep0();
		}

		if (cur_config != 0) {
			if (ncm_active) {
				ncm_poll_rx();
				for (;;) {
					uint8_t frame[NCM_MAX_FRAME];
					uint16_t flen = 0;
					lck_mtx_lock(&usb_net_mtx);
					if (ncm_tx_tail != ncm_tx_head) {
						flen = ncm_tx_lens[ncm_tx_tail];
						memcpy(frame, ncm_tx_frames[ncm_tx_tail], flen);
						ncm_tx_tail = (ncm_tx_tail + 1) % NCM_TX_SLOTS;
					}
					lck_mtx_unlock(&usb_net_mtx);
					if (flen == 0) {
						break;
					}
					ncm_tx_frame(frame, flen);
				}
			}

			/* ACM EP5 OUT drain */
			wr8(MUSB_INDEX, 5);
			if (rd16(MUSB_RXCSR) & RXCSR_RXPKTRDY) {
				uint16_t rcnt = rd16(MUSB_RXCOUNT);
				uint8_t tmp[64];
				while (rcnt > 0) {
					uint16_t c = rcnt > 64 ? 64 : rcnt;
					fifo_read(5, tmp, c);
					rcnt -= c;
				}
				wr16(MUSB_RXCSR, rd16(MUSB_RXCSR) & ~RXCSR_RXPKTRDY);
			}

			/* ACM EP4 IN serial TX */
			if (dtr_active) {
				wr8(MUSB_INDEX, 4);
				if (!(rd16(MUSB_TXCSR) & TXCSR_TXPKTRDY)) {
					uint8_t pkt[512];
					uint32_t n = 0;
					uint32_t maxp = (rd8(MUSB_POWER) & POWER_HSMODE) ? 512 : 64;
					lck_mtx_lock(&usb_tx_mtx);
					while (n < maxp && usb_tx_tail != usb_tx_head) {
						pkt[n++] = (uint8_t)usb_tx_buf[usb_tx_tail];
						usb_tx_tail = (usb_tx_tail + 1) % USB_TX_RING;
					}
					lck_mtx_unlock(&usb_tx_mtx);
					if (n > 0) {
						fifo_write(4, pkt, n);
						wr16(MUSB_TXCSR, TXCSR_TXPKTRDY);
					}
				}
			}
			wr8(MUSB_INDEX, 0);
		}

		delay_for_interval(cur_config != 0 ? 500 : 100, NSEC_PER_USEC);
	}
}

void
mtk_usb_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("mtk_usb", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (kernel_thread_start(usb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
