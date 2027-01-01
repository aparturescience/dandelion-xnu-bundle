/*
 * HakiOS libdrm shim for PowerVR GE8320 (IOKit service "HakiosPVR").
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "xf86drm.h"

#define HAKIOS_PVR_SERVICE "HakiosPVR"
#define HAKIOS_WAIT_SEL    0x7du
#define HAKIOS_SURFACE_SEL 0x7eu
#define HAKIOS_SHOW_SEL    0x7fu
#define HAKIOS_DMABUF_MAGIC 0x53555246u
#define HAKIOS_BO_CACHE_MAX 8192u
#define HAKIOS_SO_INIT_CAP  1024u
#define HAKIOS_TL_RING      512u
#ifndef DRM_SYNCOBJ_CREATE_SIGNALED
#define DRM_SYNCOBJ_CREATE_SIGNALED (1u << 0)
#endif

struct hakios_tl {
	uint32_t head;
	uint32_t count;
	uint64_t signaled_pt;
	uint64_t evicted_pt;
	uint64_t evicted_gen;
	uint64_t pts[HAKIOS_TL_RING];
	uint64_t gens[HAKIOS_TL_RING];
};

struct hakios_so {
	uint8_t in_use;
	uint32_t next_free;  /* 0 = end of free list, else 1-based handle */
	uint64_t gen;        /* 0 = signaled, >0 = GPU gen, UINT64_MAX = unsignaled */
	struct hakios_tl *tl;
};

struct hakios_wait_req {
	uint32_t flags;      /* 0 = wait idle/gen, 1 = poll idle/gen, 2 = query done/cur gen */
	uint32_t pad;
	uint64_t target_gen;
	uint64_t done_gen;
	uint64_t cur_gen;
};

struct hakios_pvr_obj_array {
	uint32_t stride;
	uint32_t count;
	uint64_t array;
};

struct hakios_pvr_sync_op {
	uint32_t handle;
	uint32_t flags;
	uint64_t value;
};

struct hakios_pvr_job {
	uint32_t type;
	uint32_t context_handle;
	uint32_t flags;
	uint32_t cmd_stream_len;
	uint64_t cmd_stream;
	struct hakios_pvr_obj_array sync_ops;
	uint32_t hwrt_set_handle;
	uint32_t hwrt_data_index;
};

struct hakios_pvr_submit_args {
	struct hakios_pvr_obj_array jobs;
};

struct hakios_gem_close_ex {
	uint32_t handle;
	uint32_t mode;
	uint32_t evict_cnt;
	uint32_t evict[16];
};

struct hakios_vm_unmap_ex {
	uint32_t vm_context_handle;
	uint32_t _padding_4;
	uint64_t device_addr;
	uint64_t size;
	uint64_t retire_gen;
	uint32_t flags; /* in: bit 0 = has retire_gen; out: bit 1 = skipped wait */
	uint32_t pad;
};

static _Thread_local uint64_t g_tls_unmap_gen;
static _Thread_local bool g_tls_unmap_has_gen;

void
hakios_drm_set_unmap_gen(uint64_t gen)
{
	g_tls_unmap_gen = gen;
	g_tls_unmap_has_gen = true;
}

void
hakios_drm_clear_unmap_gen(void)
{
	g_tls_unmap_gen = 0;
	g_tls_unmap_has_gen = false;
}

struct hakios_pvr_surface_req {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset, rowBytes;
	uint32_t width, height, pixelFormat, planes;
};

static io_connect_t g_conn;
static int g_conn_fd = -1;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_so_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_so_cond = PTHREAD_COND_INITIALIZER;
static mach_vm_address_t g_bo_va[HAKIOS_BO_CACHE_MAX + 1u];
static mach_vm_size_t g_bo_size[HAKIOS_BO_CACHE_MAX + 1u];
static struct hakios_so *g_so_tab;
static uint32_t g_so_cap;
static uint32_t g_so_used;
static uint32_t g_so_free_head;
static uint64_t g_last_cur_gen, g_last_done_gen;
static uint64_t g_so_sig_cnt, g_so_w_hit, g_so_w_busy, g_so_w_block, g_so_q_hit;

static uint64_t g_p_cnt[128], g_p_us[128];
static uint64_t g_p_map_hit, g_p_map_hit_us, g_p_map_miss, g_p_map_miss_us;
static uint64_t g_p_unmap_skip, g_p_unmap_real, g_p_unmap_us, g_p_evict;
static uint64_t g_p_sub_total, g_p_last_sub_end, g_p_gap_us, g_p_gap_max;
static uint64_t g_p_sub_gap_cnt, g_p_in_sub_us;

static inline uint64_t
p_now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000u);
}

/* HAKIOS_PVR_PROF=1 enables the per-ioctl/per-submit profiler (off by default: it costs a
 * clock_gettime and counters on every call, and writes lines to stderr). */
static int
p_prof_on(void)
{
	static int on = -1;
	if (on < 0) on = getenv("HAKIOS_PVR_PROF") != NULL;
	return on;
}

static void
p_dump_if_due(uint64_t sub_start, uint64_t sub_end)
{
	if (!p_prof_on()) return;
	uint64_t total = __atomic_add_fetch(&g_p_sub_total, 1, __ATOMIC_RELAXED);
	if (g_p_last_sub_end != 0 && sub_start > g_p_last_sub_end) {
		uint64_t gap = sub_start - g_p_last_sub_end;
		if (gap < 100000ULL) {
			g_p_gap_us += gap;
			g_p_sub_gap_cnt++;
			if (gap > g_p_gap_max) g_p_gap_max = gap;
		}
	}
	g_p_last_sub_end = sub_end;
	g_p_in_sub_us += (sub_end - sub_start);
	if ((total % 1000ULL) != 0) {
		return;
	}
	uint64_t other_c = 0, other_u = 0;
	for (unsigned i = 0; i < 128; i++) {
		if (i == 0x09 || i == 0x41 || i == 0x42 || i == 0x45 || i == 0x46 ||
		    i == 0x4b || i == 0x4c || i == 0x4d || i == 0x7d)
			continue;
		other_c += g_p_cnt[i];
		other_u += g_p_us[i];
	}
	char buf[512];
	int n = snprintf(buf, sizeof(buf),
	    "pvr-prof: sub=%llu subio=%llu(%llu) wi=%llu(%llu) gap=%llu(avg=%llu max=%llu) "
	    "mhit=%llu(%llu) mmiss=%llu(%llu) uskip=%llu ureal=%llu(%llu) ev=%llu "
	    "bo=%llu(%llu) moff=%llu(%llu) vm=%llu(%llu) vu=%llu(%llu) "
	    "cl=%llu(%llu) hw=%llu(%llu) oth=%llu(%llu)\n",
	    (unsigned long long)total,
	    (unsigned long long)g_p_cnt[0x4d], (unsigned long long)g_p_us[0x4d],
	    (unsigned long long)g_p_cnt[0x7d], (unsigned long long)g_p_us[0x7d],
	    (unsigned long long)g_p_gap_us,
	    (unsigned long long)(g_p_sub_gap_cnt ? g_p_gap_us / g_p_sub_gap_cnt : 0),
	    (unsigned long long)g_p_gap_max,
	    (unsigned long long)g_p_map_hit, (unsigned long long)g_p_map_hit_us,
	    (unsigned long long)g_p_map_miss, (unsigned long long)g_p_map_miss_us,
	    (unsigned long long)g_p_unmap_skip,
	    (unsigned long long)g_p_unmap_real, (unsigned long long)g_p_unmap_us,
	    (unsigned long long)g_p_evict,
	    (unsigned long long)g_p_cnt[0x41], (unsigned long long)g_p_us[0x41],
	    (unsigned long long)g_p_cnt[0x42], (unsigned long long)g_p_us[0x42],
	    (unsigned long long)g_p_cnt[0x45], (unsigned long long)g_p_us[0x45],
	    (unsigned long long)g_p_cnt[0x46], (unsigned long long)g_p_us[0x46],
	    (unsigned long long)g_p_cnt[0x09], (unsigned long long)g_p_us[0x09],
	    (unsigned long long)(g_p_cnt[0x4b] + g_p_cnt[0x4c]),
	    (unsigned long long)(g_p_us[0x4b] + g_p_us[0x4c]),
	    (unsigned long long)other_c, (unsigned long long)other_u);
	if (n > 0) {
		(void)write(2, buf, (size_t)(n > (int)sizeof(buf) ? (int)sizeof(buf) : n));
	}
	int ns = snprintf(buf, sizeof(buf),
	    "pvr-so: sub=%llu sig=%llu cur=%llu done=%llu whit=%llu busy=%llu blk=%llu qhit=%llu\n",
	    (unsigned long long)total,
	    (unsigned long long)g_so_sig_cnt,
	    (unsigned long long)__atomic_load_n(&g_last_cur_gen, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_last_done_gen, __ATOMIC_RELAXED),
	    (unsigned long long)g_so_w_hit,
	    (unsigned long long)g_so_w_busy,
	    (unsigned long long)g_so_w_block,
	    (unsigned long long)g_so_q_hit);
	if (ns > 0) {
		(void)write(2, buf, (size_t)(ns > (int)sizeof(buf) ? (int)sizeof(buf) : ns));
	}
	g_so_sig_cnt = g_so_w_hit = g_so_w_busy = g_so_w_block = g_so_q_hit = 0;
	memset(g_p_cnt, 0, sizeof(g_p_cnt));
	memset(g_p_us, 0, sizeof(g_p_us));
	g_p_map_hit = g_p_map_hit_us = g_p_map_miss = g_p_map_miss_us = 0;
	g_p_unmap_skip = g_p_unmap_real = g_p_unmap_us = g_p_evict = 0;
	g_p_gap_us = g_p_gap_max = g_p_sub_gap_cnt = g_p_in_sub_us = 0;
}

static int
ensure_open(void)
{
	pthread_mutex_lock(&g_lock);
	if (g_conn_fd >= 0) {
		int fd = dup(g_conn_fd);
		pthread_mutex_unlock(&g_lock);
		return fd;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(HAKIOS_PVR_SERVICE));
	if (svc == 0) {
		pthread_mutex_unlock(&g_lock);
		errno = ENOENT;
		return -1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_conn);
	IOObjectRelease(svc);
	if (kr != 0) {
		pthread_mutex_unlock(&g_lock);
		errno = EIO;
		return -1;
	}
	g_conn_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	int fd = g_conn_fd >= 0 ? dup(g_conn_fd) : -1;
	pthread_mutex_unlock(&g_lock);
	return fd;
}

int
hakios_drm_open_pvr(void)
{
	return ensure_open();
}

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (name != NULL && strcmp(name, "powervr") != 0) {
		errno = ENOENT;
		return -1;
	}
	return ensure_open();
}

static void p_record_submit_syncobjs(const void *data, size_t size);

static int
io_call(unsigned selector, void *data, size_t size)
{
	size_t out_sz = size;
	bool prof = p_prof_on() != 0;
	uint64_t t0 = prof ? p_now_us() : 0, t1 = 0;
	kern_return_t kr;
	if (selector == 0x46u && g_tls_unmap_has_gen && size == 24u && data != NULL) {
		struct hakios_vm_unmap_ex ex;
		memset(&ex, 0, sizeof(ex));
		memcpy(&ex, data, 24u);
		ex.retire_gen = g_tls_unmap_gen;
		ex.flags = 1u;
		size_t ex_out = sizeof(ex);
		kr = IOConnectCallStructMethod(g_conn, selector, &ex, sizeof(ex), &ex, &ex_out);
		if (kr == 0 && prof) {
			if (ex.flags & 2u) g_p_unmap_skip++;
			else g_p_unmap_real++;
		}
	} else {
		kr = IOConnectCallStructMethod(g_conn, selector, data, size, data, &out_sz);
		if (selector == 0x46u && kr == 0 && prof) {
			g_p_unmap_real++;
		}
	}
	if (prof) {
		t1 = p_now_us();
		if (selector < 128u) {
			g_p_cnt[selector]++;
			g_p_us[selector] += (t1 - t0);
		}
	}
	if (selector == 0x4du && kr == 0) {
		p_record_submit_syncobjs(data, size);
	}
	if (selector == 0x4du && prof) {
		p_dump_if_due(t0, t1);
	}
	switch (kr) {
	case 0:                     return 0;
	case kIOReturnNoMemory:     return ENOMEM;
	case kIOReturnBadArgument:  return EINVAL;
	case kIOReturnTimeout:      return ETIMEDOUT;
	case kIOReturnBusy:         return EBUSY;
	case kIOReturnNotFound:     return ENOENT;
	case kIOReturnNoSpace:      return E2BIG;
	case kIOReturnUnsupported:  return ENOSYS;
	default:                    return EIO;
	}
}

static int
close_bo_ex(uint32_t handle)
{
	struct hakios_gem_close_ex ex;
	memset(&ex, 0, sizeof(ex));
	ex.handle = handle;
	ex.mode = 0;
	int err = io_call(0x09, &ex, sizeof(ex));
	if (err == 0 && ex.evict_cnt > 0) {
		uint32_t cnt = ex.evict_cnt <= 16u ? ex.evict_cnt : 16u;
		if (p_prof_on()) g_p_evict += cnt;
		pthread_mutex_lock(&g_map_lock);
		for (uint32_t i = 0; i < cnt; i++) {
			uint32_t eh = ex.evict[i];
			if (eh > 0 && eh <= HAKIOS_BO_CACHE_MAX && g_bo_va[eh] != 0) {
				IOConnectUnmapMemory64(g_conn, eh, mach_task_self(), g_bo_va[eh]);
				g_bo_va[eh] = 0;
				g_bo_size[eh] = 0;
			}
		}
		pthread_mutex_unlock(&g_map_lock);
		ex.mode = 1;
		(void)io_call(0x09, &ex, sizeof(ex));
	}
	return err;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	(void)fd;
	if (g_conn == 0 && ensure_open() < 0) {
		return -1;
	}
	unsigned selector = (unsigned)(request & 0xffu);
	size_t len = (size_t)IOCPARM_LEN(request);
	if (selector == 0x09 && len == 8 && arg != NULL) {
		int err = close_bo_ex(*(const uint32_t *)arg);
		if (err != 0) {
			errno = err;
			return -1;
		}
		return 0;
	}
	int err = io_call(selector, arg, len);
	if (err != 0) {
		errno = err;
		return -1;
	}
	return 0;
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	return -io_call((unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, size);
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd;
	return -io_call((unsigned)(DRM_COMMAND_BASE + index), data, size);
}

static drmDevicePtr
alloc_pvr_device(void)
{
	drmDevicePtr dev = calloc(1, sizeof(*dev));
	if (!dev) return NULL;
	dev->nodes = calloc(DRM_NODE_MAX, sizeof(char *));
	dev->businfo.platform = calloc(1, sizeof(drmPlatformBusInfo));
	dev->deviceinfo.platform = calloc(1, sizeof(drmPlatformDeviceInfo));
	dev->deviceinfo.platform->compatible = calloc(2, sizeof(char *));
	dev->available_nodes = (1 << DRM_NODE_RENDER);
	dev->bustype = DRM_BUS_PLATFORM;
	dev->nodes[DRM_NODE_RENDER] = strdup("/dev/null");
	snprintf(dev->businfo.platform->fullname, sizeof(dev->businfo.platform->fullname),
	    "13000000.gpu");
	dev->deviceinfo.platform->compatible[0] = strdup("mediatek,mt6765-gpu");
	return dev;
}

void
drmFreeDevice(drmDevicePtr *device)
{
	if (!device || !*device) return;
	drmDevicePtr d = *device;
	if (d->nodes) {
		for (int i = 0; i < DRM_NODE_MAX; i++) free(d->nodes[i]);
		free(d->nodes);
	}
	free(d->businfo.platform);
	if (d->deviceinfo.platform) {
		if (d->deviceinfo.platform->compatible) {
			for (int i = 0; d->deviceinfo.platform->compatible[i]; i++)
				free(d->deviceinfo.platform->compatible[i]);
			free(d->deviceinfo.platform->compatible);
		}
		free(d->deviceinfo.platform);
	}
	free(d);
	*device = NULL;
}

void
drmFreeDevices(drmDevicePtr devices[], int count)
{
	for (int i = 0; i < count; i++) {
		drmFreeDevice(&devices[i]);
	}
}

int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
	(void)flags;
	int fd = ensure_open();
	if (fd < 0) return 0;
	close(fd);
	if (devices == NULL) return 1;
	if (max_devices < 1) return 0;
	devices[0] = alloc_pvr_device();
	return devices[0] ? 1 : -ENOMEM;
}

int
drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
	if (!a || !b) return 0;
	return a->bustype == b->bustype;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)fd;
	(void)flags;
	*device = alloc_pvr_device();
	return *device ? 0 : -ENOMEM;
}

drmVersionPtr
drmGetVersion(int fd)
{
	(void)fd;
	drmVersionPtr v = calloc(1, sizeof(*v));
	if (!v) return NULL;
	v->version_major = 1;
	v->version_minor = 0;
	v->version_patchlevel = 0;
	v->name = strdup("powervr");
	v->name_len = (int)strlen(v->name);
	v->date = strdup("20230904");
	v->date_len = (int)strlen(v->date);
	v->desc = strdup("Imagination PowerVR GE8320 on HakiOS");
	v->desc_len = (int)strlen(v->desc);
	return v;
}

void
drmFreeVersion(drmVersionPtr version)
{
	if (!version) return;
	free(version->name);
	free(version->date);
	free(version->desc);
	free(version);
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	if (!value) return -EINVAL;
	switch (capability) {
	case DRM_CAP_SYNCOBJ:
	case DRM_CAP_SYNCOBJ_TIMELINE:
		*value = 1;
		return 0;
	default:
		*value = 0;
		return 0;
	}
}

int drmIsKMS(int fd) { (void)fd; return 0; }
int drmIsMaster(int fd) { (void)fd; return 0; }
int drmDropMaster(int fd) { (void)fd; return 0; }

void *
hakios_drm_map(int fd, uint32_t handle, uint64_t size)
{
	(void)fd;
	if (g_conn == 0 && ensure_open() < 0) {
		return (void *)-1;
	}
	if (handle > 0 && handle <= HAKIOS_BO_CACHE_MAX) {
		bool prof = p_prof_on() != 0;
		uint64_t t0 = prof ? p_now_us() : 0;
		pthread_mutex_lock(&g_map_lock);
		mach_vm_address_t cached = g_bo_va[handle];
		if (cached != 0 && g_bo_size[handle] >= size) {
			pthread_mutex_unlock(&g_map_lock);
			if (prof) {
				g_p_map_hit++;
				g_p_map_hit_us += (p_now_us() - t0);
			}
			return (void *)(uintptr_t)cached;
		}
		if (cached != 0) {
			IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), cached);
			g_bo_va[handle] = 0;
			g_bo_size[handle] = 0;
		}
		mach_vm_address_t addr = 0;
		mach_vm_size_t mapped = 0;
		kern_return_t kr = IOConnectMapMemory64(g_conn, handle, mach_task_self(), &addr, &mapped, kIOMapAnywhere);
		if (kr == 0) {
			g_bo_va[handle] = addr;
			g_bo_size[handle] = mapped;
		}
		pthread_mutex_unlock(&g_map_lock);
		if (prof) {
			g_p_map_miss++;
			g_p_map_miss_us += (p_now_us() - t0);
		}
		if (kr != 0) {
			errno = ENOMEM;
			return (void *)-1;
		}
		return (void *)(uintptr_t)addr;
	}
	mach_vm_address_t addr = 0;
	mach_vm_size_t mapped = 0;
	if (IOConnectMapMemory64(g_conn, handle, mach_task_self(), &addr, &mapped, kIOMapAnywhere) != 0) {
		errno = ENOMEM;
		return (void *)-1;
	}
	return (void *)(uintptr_t)addr;
}

void
hakios_drm_unmap(int fd, uint32_t handle, void *address)
{
	(void)fd;
	if (!address || address == (void *)-1) {
		return;
	}
	if (handle > 0 && handle <= HAKIOS_BO_CACHE_MAX) {
		pthread_mutex_lock(&g_map_lock);
		bool cached = (g_bo_va[handle] == (mach_vm_address_t)(uintptr_t)address);
		pthread_mutex_unlock(&g_map_lock);
		if (cached) {
			if (p_prof_on()) g_p_unmap_skip++;
			return;
		}
	}
	bool prof = p_prof_on() != 0;
	uint64_t t0 = prof ? p_now_us() : 0;
	IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
	if (prof) {
		g_p_unmap_real++;
		g_p_unmap_us += (p_now_us() - t0);
	}
}

int
hakios_drm_show(int fd, const void *pixels, uint32_t width, uint32_t height, uint32_t row_bytes)
{
	(void)fd;
	struct { uint64_t pixels; uint32_t width, height, row_bytes, pad; } req = {
		(uint64_t)(uintptr_t)pixels, width, height, row_bytes, 0
	};
	int err = io_call(HAKIOS_SHOW_SEL, &req, sizeof(req));
	if (err != 0) { errno = err; return -1; }
	return 0;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	(void)fd;
	if (g_conn == 0 && ensure_open() < 0) {
		return -1;
	}
	return close_bo_ex(handle) == 0 ? 0 : -1;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{ (void)fd; (void)handle; (void)flags; (void)prime_fd; errno = ENOSYS; return -1; }

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	(void)fd;
	if (!handle || prime_fd < 0) {
		errno = EINVAL;
		return -1;
	}
	if (g_conn == 0 && ensure_open() < 0) {
		return -1;
	}
	uint32_t hdr[2] = { 0, 0 };
	if (pread(prime_fd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) ||
	    hdr[0] != HAKIOS_DMABUF_MAGIC || hdr[1] == 0) {
		errno = EINVAL;
		return -1;
	}
	struct hakios_pvr_surface_req req;
	memset(&req, 0, sizeof(req));
	req.surface = hdr[1];
	int err = io_call(HAKIOS_SURFACE_SEL, &req, sizeof(req));
	if (err != 0 || req.handle == 0) {
		errno = err ? err : EIO;
		return -1;
	}
	*handle = req.handle;
	return 0;
}

/* Async GPU execution in HakiosPVR: per-syncobj generation tracking via kHakiosWaitIdle (0x7d). */
static int
hakios_wait_gen(uint64_t target_gen, uint32_t poll_only, uint64_t *done_out, uint64_t *cur_out)
{
	if (g_conn == 0) {
		if (done_out) *done_out = 0;
		if (cur_out) *cur_out = 0;
		return 0;
	}
	struct hakios_wait_req req;
	memset(&req, 0, sizeof(req));
	req.flags = poll_only;
	req.target_gen = target_gen;
	size_t out_sz = sizeof(req);
	bool prof = p_prof_on() != 0;
	uint64_t t0 = prof ? p_now_us() : 0;
	kern_return_t kr = IOConnectCallStructMethod(g_conn, HAKIOS_WAIT_SEL, &req, sizeof(req), &req, &out_sz);
	if (prof && poll_only != 2u) {
		g_p_cnt[HAKIOS_WAIT_SEL]++;
		g_p_us[HAKIOS_WAIT_SEL] += (p_now_us() - t0);
	}
	if (done_out) *done_out = req.done_gen;
	if (cur_out) *cur_out = req.cur_gen;
	if (kr == 0) {
		__atomic_store_n(&g_last_done_gen, req.done_gen, __ATOMIC_RELAXED);
		__atomic_store_n(&g_last_cur_gen, req.cur_gen, __ATOMIC_RELAXED);
	}
	switch (kr) {
	case 0:                 return 0;
	case kIOReturnBusy:     return EBUSY;
	case kIOReturnTimeout:  return ETIMEDOUT;
	default:                return EIO;
	}
}

uint64_t
hakios_drm_cur_gen(void)
{
	return __atomic_load_n(&g_last_cur_gen, __ATOMIC_RELAXED);
}

uint64_t
hakios_drm_done_gen(void)
{
	uint64_t done_gen = __atomic_load_n(&g_last_done_gen, __ATOMIC_RELAXED);
	uint64_t cur_gen = __atomic_load_n(&g_last_cur_gen, __ATOMIC_RELAXED);
	/* done_gen is only a lower bound for pool reuse; refreshing it on every BO/RT/VMA
	 * operation was a hidden IOConnectCall per call while the GPU was busy.  A value up
	 * to ~0.5 ms stale is safe (it can only delay reuse of a retired BO).  Hot paths
	 * that find a busy pool candidate call hakios_drm_done_gen_fresh() and retry. */
	if (g_conn != 0 && done_gen < cur_gen) {
		static uint64_t last_query_us;
		uint64_t now = p_now_us();
		if (now - last_query_us >= 500u) {
			last_query_us = now;
			(void)hakios_wait_gen(0, 2u, &done_gen, &cur_gen);
		}
	}
	return done_gen;
}

uint64_t
hakios_drm_done_gen_fresh(void)
{
	uint64_t done_gen = __atomic_load_n(&g_last_done_gen, __ATOMIC_RELAXED);
	uint64_t cur_gen = __atomic_load_n(&g_last_cur_gen, __ATOMIC_RELAXED);
	if (g_conn != 0 && done_gen < cur_gen) {
		uint64_t done = done_gen, cur = cur_gen;
		if (hakios_wait_gen(0, 2u, &done, &cur) == 0) {
			done_gen = done;
			cur_gen = cur;
		}
	}
	return done_gen;
}

static struct hakios_so *
so_lookup_locked(uint32_t h)
{
	if (h == 0 || h > g_so_cap || !g_so_tab) return NULL;
	struct hakios_so *s = &g_so_tab[h - 1u];
	return s->in_use ? s : NULL;
}

static struct hakios_tl *
tl_ensure_locked(struct hakios_so *s)
{
	if (!s) return NULL;
	if (!s->tl) {
		s->tl = (struct hakios_tl *)calloc(1, sizeof(*s->tl));
	}
	return s->tl;
}

static void
so_set_gen_locked(uint32_t h, uint64_t gen)
{
	struct hakios_so *s = so_lookup_locked(h);
	if (s) s->gen = gen;
}

static uint64_t
so_get_gen_locked(uint32_t h)
{
	struct hakios_so *s = so_lookup_locked(h);
	if (!s) return UINT64_MAX;
	return s->gen;
}

static void
tl_record_locked(struct hakios_so *s, uint64_t pt, uint64_t gen)
{
	if (!s) return;
	struct hakios_tl *t = tl_ensure_locked(s);
	if (!t) {
		s->gen = gen;
		return;
	}
	if (pt <= t->signaled_pt) {
		return;
	}
	if (t->count > 0) {
		uint32_t last = (t->head + t->count - 1u) % HAKIOS_TL_RING;
		if (t->pts[last] <= pt && t->gens[last] != UINT64_MAX) {
			if (gen != UINT64_MAX && t->gens[last] > gen) gen = t->gens[last];
		}
		if (t->pts[last] == pt) {
			if (t->gens[last] == UINT64_MAX || (gen != UINT64_MAX && gen > t->gens[last])) {
				t->gens[last] = gen;
			}
			return;
		}
	}
	if (t->count == HAKIOS_TL_RING) {
		if (t->pts[t->head] > t->evicted_pt) {
			t->evicted_pt = t->pts[t->head];
		}
		/* Never poison evicted_gen with UINT64_MAX */
		if (t->gens[t->head] != UINT64_MAX && t->gens[t->head] > t->evicted_gen) {
			t->evicted_gen = t->gens[t->head];
		}
		t->head = (t->head + 1u) % HAKIOS_TL_RING;
		t->count--;
	}
	uint32_t idx = (t->head + t->count) % HAKIOS_TL_RING;
	t->pts[idx] = pt;
	t->gens[idx] = gen;
	t->count++;
}

static uint64_t
tl_get_gen_locked(uint32_t h, uint64_t pt)
{
	if (pt == 0) return 0;
	struct hakios_so *s = so_lookup_locked(h);
	if (!s) return UINT64_MAX;
	struct hakios_tl *t = s->tl;
	if (!t) return s->gen;
	if (pt <= t->signaled_pt) return 0;
	if (pt <= t->evicted_pt) return t->evicted_gen;
	for (uint32_t i = 0; i < t->count; i++) {
		uint32_t idx = (t->head + i) % HAKIOS_TL_RING;
		if (t->pts[idx] >= pt) return t->gens[idx];
	}
	return UINT64_MAX;
}

static uint64_t
tl_query_done_locked(struct hakios_tl *t, uint64_t done_gen)
{
	uint64_t best = t->signaled_pt;
	if (t->evicted_pt > best && t->evicted_gen <= done_gen) {
		best = t->evicted_pt;
	}
	for (uint32_t i = 0; i < t->count; i++) {
		uint32_t idx = (t->head + i) % HAKIOS_TL_RING;
		if (t->gens[idx] != UINT64_MAX && t->gens[idx] <= done_gen) {
			if (t->pts[idx] > best) best = t->pts[idx];
		} else {
			break;
		}
	}
	return best;
}

static void
p_record_submit_syncobjs(const void *data, size_t size)
{
	if (!data || size < sizeof(struct hakios_pvr_submit_args)) return;
	const struct hakios_pvr_submit_args *args = (const struct hakios_pvr_submit_args *)data;
	uint32_t jcnt = args->jobs.count;
	uint32_t jstride = args->jobs.stride;
	const uint8_t *jbase = (const uint8_t *)(uintptr_t)args->jobs.array;
	if (!jbase || jcnt == 0 || jstride < sizeof(struct hakios_pvr_job)) return;

	bool any_sig = false;
	for (uint32_t j = 0; j < jcnt; j++) {
		const struct hakios_pvr_job *job = (const struct hakios_pvr_job *)(jbase + (size_t)j * jstride);
		uint32_t scnt = job->sync_ops.count;
		uint32_t sstride = job->sync_ops.stride;
		const uint8_t *sbase = (const uint8_t *)(uintptr_t)job->sync_ops.array;
		if (!sbase || scnt == 0 || sstride < sizeof(struct hakios_pvr_sync_op)) continue;
		for (uint32_t s = 0; s < scnt; s++) {
			const struct hakios_pvr_sync_op *op = (const struct hakios_pvr_sync_op *)(sbase + (size_t)s * sstride);
			if (op->flags & (1u << 31)) {
				any_sig = true;
				break;
			}
		}
		if (any_sig) break;
	}
	if (!any_sig) return;
	uint64_t done_gen = 0, cur_gen = 0;
	if (hakios_wait_gen(0, 2u, &done_gen, &cur_gen) != 0) return;

	pthread_mutex_lock(&g_so_lock);
	for (uint32_t j = 0; j < jcnt; j++) {
		const struct hakios_pvr_job *job = (const struct hakios_pvr_job *)(jbase + (size_t)j * jstride);
		uint32_t scnt = job->sync_ops.count;
		uint32_t sstride = job->sync_ops.stride;
		const uint8_t *sbase = (const uint8_t *)(uintptr_t)job->sync_ops.array;
		if (!sbase || scnt == 0 || sstride < sizeof(struct hakios_pvr_sync_op)) continue;
		for (uint32_t s = 0; s < scnt; s++) {
			const struct hakios_pvr_sync_op *op = (const struct hakios_pvr_sync_op *)(sbase + (size_t)s * sstride);
			if (op->flags & (1u << 31)) {
				struct hakios_so *so = so_lookup_locked(op->handle);
				if ((op->flags & 0xfu) == 1u && op->value > 0) {
					tl_record_locked(so, op->value, cur_gen);
				} else if (so) {
					so->gen = cur_gen;
				}
				g_so_sig_cnt++;
			}
		}
	}
	pthread_cond_broadcast(&g_so_cond);
	pthread_mutex_unlock(&g_so_lock);
}

static uint64_t
so_eval_need_locked(uint32_t *handles, const uint64_t *points, unsigned count, bool wait_all, uint32_t *hit_idx_out)
{
	uint64_t need_gen = wait_all ? 0 : UINT64_MAX;
	uint32_t hit_idx = 0;
	for (unsigned i = 0; i < count; i++) {
		uint64_t g = points ? tl_get_gen_locked(handles[i], points[i]) : so_get_gen_locked(handles[i]);
		if (wait_all) {
			if (g > need_gen) need_gen = g;
		} else {
			if (g < need_gen) {
				need_gen = g;
				hit_idx = i;
			}
		}
	}
	if (hit_idx_out) *hit_idx_out = hit_idx;
	return need_gen;
}

static int
so_wait_common(uint32_t *handles, const uint64_t *points, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	if (first) *first = 0;
	if (!handles || count == 0) return 0;

	bool wait_all = (flags & (1u << 0)) != 0;   /* DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL */
	bool wait_avail = (flags & (1u << 2)) != 0; /* DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE */
	uint32_t hit_idx = 0;

	uint64_t now_ns = p_now_us() * 1000ULL;
	bool poll_only = (timeout <= 0 || (uint64_t)timeout <= now_ns);

	pthread_mutex_lock(&g_so_lock);
	uint64_t need_gen = so_eval_need_locked(handles, points, count, wait_all, &hit_idx);
	if (need_gen == UINT64_MAX && !poll_only) {
		/* Wait briefly for a concurrent submit thread to publish the fence/timeline point. */
		uint64_t rem_ns = (uint64_t)timeout - now_ns;
		if (rem_ns > 5000000000ULL) rem_ns = 5000000000ULL;
		struct timespec rt;
		clock_gettime(CLOCK_REALTIME, &rt);
		uint64_t wake_ns = (uint64_t)rt.tv_sec * 1000000000ULL + (uint64_t)rt.tv_nsec + rem_ns;
		struct timespec abs_rt;
		abs_rt.tv_sec = (time_t)(wake_ns / 1000000000ULL);
		abs_rt.tv_nsec = (long)(wake_ns % 1000000000ULL);
		while (need_gen == UINT64_MAX) {
			int wrc = pthread_cond_timedwait(&g_so_cond, &g_so_lock, &abs_rt);
			need_gen = so_eval_need_locked(handles, points, count, wait_all, &hit_idx);
			if (wrc == ETIMEDOUT) break;
		}
	}
	pthread_mutex_unlock(&g_so_lock);

	if (first && !wait_all) *first = hit_idx;
	if (need_gen == UINT64_MAX) {
		g_so_w_busy++;
		errno = ETIME;
		return -ETIME;
	}
	if (wait_avail || need_gen == 0) {
		g_so_w_hit++;
		return 0;
	}
	if (need_gen <= __atomic_load_n(&g_last_done_gen, __ATOMIC_RELAXED)) {
		g_so_w_hit++;
		return 0;
	}

	if (!poll_only) g_so_w_block++;
	int err = hakios_wait_gen(need_gen, poll_only ? 1u : 0u, NULL, NULL);
	if (err == 0) {
		g_so_w_hit++;
		return 0;
	}
	g_so_w_busy++;
	errno = ETIME;
	return -ETIME;
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd;
	if (!handle) {
		errno = EINVAL;
		return -1;
	}
	pthread_mutex_lock(&g_so_lock);
	uint32_t h = 0;
	if (g_so_free_head != 0) {
		h = g_so_free_head;
		g_so_free_head = g_so_tab[h - 1u].next_free;
	} else {
		if (g_so_used >= g_so_cap) {
			uint32_t new_cap = g_so_cap ? (g_so_cap * 2u) : HAKIOS_SO_INIT_CAP;
			struct hakios_so *ntab = (struct hakios_so *)realloc(g_so_tab, (size_t)new_cap * sizeof(*ntab));
			if (!ntab) {
				pthread_mutex_unlock(&g_so_lock);
				errno = ENOMEM;
				return -1;
			}
			memset(ntab + g_so_cap, 0, (size_t)(new_cap - g_so_cap) * sizeof(*ntab));
			g_so_tab = ntab;
			g_so_cap = new_cap;
		}
		h = ++g_so_used;
	}
	struct hakios_so *s = &g_so_tab[h - 1u];
	s->in_use = 1;
	s->next_free = 0;
	s->tl = NULL;
	s->gen = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 0ULL : UINT64_MAX;
	pthread_mutex_unlock(&g_so_lock);
	*handle = h;
	return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd;
	pthread_mutex_lock(&g_so_lock);
	struct hakios_so *s = so_lookup_locked(handle);
	if (s) {
		free(s->tl);
		s->tl = NULL;
		s->in_use = 0;
		s->gen = UINT64_MAX;
		s->next_free = g_so_free_head;
		g_so_free_head = handle;
	}
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	pthread_mutex_lock(&g_so_lock);
	for (uint32_t i = 0; handles && i < count; i++) {
		struct hakios_so *s = so_lookup_locked(handles[i]);
		if (s) {
			free(s->tl);
			s->tl = NULL;
			s->gen = UINT64_MAX;
		}
	}
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	pthread_mutex_lock(&g_so_lock);
	for (uint32_t i = 0; handles && i < count; i++) {
		so_set_gen_locked(handles[i], 0ULL);
	}
	pthread_cond_broadcast(&g_so_cond);
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count)
{
	(void)fd;
	pthread_mutex_lock(&g_so_lock);
	for (uint32_t i = 0; handles && i < count; i++) {
		struct hakios_so *s = so_lookup_locked(handles[i]);
		if (!s) continue;
		uint64_t pt = points ? points[i] : 0;
		if (pt > 0) {
			struct hakios_tl *t = tl_ensure_locked(s);
			if (t && pt > t->signaled_pt) t->signaled_pt = pt;
		} else {
			s->gen = 0ULL;
		}
	}
	pthread_cond_broadcast(&g_so_cond);
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{ (void)fd; (void)obj_fd; (void)handle; errno = ENOSYS; return -1; }

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{ (void)fd; (void)handle; (void)obj_fd; errno = ENOSYS; return -1; }

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{ (void)fd; (void)handle; (void)sync_file_fd; return 0; }

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{ (void)fd; (void)handle; *sync_file_fd = open("/dev/null", O_RDONLY | O_CLOEXEC); return *sync_file_fd < 0 ? -1 : 0; }

int drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	(void)fd;
	return so_wait_common(handles, NULL, count, timeout, flags, first);
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout,
    unsigned flags, uint32_t *first)
{
	(void)fd;
	return so_wait_common(handles, points, count, timeout, flags, first);
}

int drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
	(void)fd; (void)flags;
	pthread_mutex_lock(&g_so_lock);
	uint64_t sg = src_point ? tl_get_gen_locked(src, src_point) : so_get_gen_locked(src);
	struct hakios_so *d = so_lookup_locked(dst);
	if (d) {
		if (dst_point > 0) {
			tl_record_locked(d, dst_point, sg);
		} else {
			d->gen = sg;
		}
	}
	pthread_cond_broadcast(&g_so_cond);
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	(void)fd;
	if (!handles || !points || handle_count == 0) return 0;
	uint64_t done_gen = 0, cur_gen = 0;
	(void)hakios_wait_gen(0, 2u, &done_gen, &cur_gen);
	pthread_mutex_lock(&g_so_lock);
	for (uint32_t i = 0; i < handle_count; i++) {
		struct hakios_so *s = so_lookup_locked(handles[i]);
		if (s && s->tl) {
			points[i] = tl_query_done_locked(s->tl, done_gen);
			g_so_q_hit++;
		} else if (s && s->gen != UINT64_MAX && s->gen <= done_gen) {
			points[i] = UINT64_MAX;
			g_so_q_hit++;
		} else {
			points[i] = 0;
		}
	}
	pthread_mutex_unlock(&g_so_lock);
	return 0;
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags)
{ (void)flags; return drmSyncobjQuery(fd, handles, points, handle_count); }

int drmSyncobjEventfd(int fd, uint32_t handle, uint64_t point, int ev_fd, uint32_t flags)
{ (void)fd; (void)handle; (void)point; (void)ev_fd; (void)flags; errno = ENOSYS; return -1; }
