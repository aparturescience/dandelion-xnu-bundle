/*
 * EGL surfaceless backend for src/eagl.c over Mesa 26.3.2 Zink -> PowerVR GE8320 Vulkan ICD.
 *
 * Keeps the exact hakios_gl.h contract used by eagl.c (replacing OSMesa, which Mesa 26 removed).
 * CoreAnimation renders into its own FBOs/textures; a tiny 16x16 pbuffer surface makes the
 * context current.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hakios_gl.h"

#define HAKIOS_PVR_SERVICE  "HakiosPVR"
#define HAKIOS_SURFACE_SEL  0x7eu
#define HAKIOS_DESCRIBE     0xffffffffu
#define HAKIOS_DMABUF_MAGIC 0x53555246u
#define DRM_FORMAT_ARGB8888 0x34325241u
#define GL_TEXTURE_2D       0x0de1u

extern unsigned glGetError(void);

struct hakios_pvr_surface_req {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset, rowBytes;
	uint32_t width, height, pixelFormat, planes;
};

static io_connect_t g_pvr_conn;

struct hakios_gl {
	EGLContext context;
	EGLSurface surface;
};

static EGLDisplay g_display = EGL_NO_DISPLAY;
static EGLConfig  g_config;
static int        g_inited;

static int
egl_init_once(void)
{
	if (g_inited) {
		return g_display != EGL_NO_DISPLAY;
	}
	g_inited = 1;
	setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
	char cache_dir[96];
	snprintf(cache_dir, sizeof(cache_dir), "/private/var/mobile/Library/Caches/mesa_cache_%u", (unsigned)getuid());
	if (mkdir(cache_dir, 0755) != 0 && access(cache_dir, R_OK | W_OK | X_OK) != 0) {
		snprintf(cache_dir, sizeof(cache_dir), "/private/var/tmp/mesa_cache_%u", (unsigned)getuid());
		mkdir(cache_dir, 0755);
	}
	setenv("MESA_SHADER_CACHE_DIR", cache_dir, 0);
	setenv("MESA_SHADER_CACHE_MAX_SIZE", "16M", 0);
	setenv("LIBGL_ALWAYS_SOFTWARE", "0", 0);
	setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 0);

	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY) {
		return 0;
	}
	EGLint major = 0, minor = 0;
	if (!eglInitialize(dpy, &major, &minor)) {
		return 0;
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		return 0;
	}
	const EGLint cfg_attrs[] = {
		EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE,        8,
		EGL_GREEN_SIZE,      8,
		EGL_BLUE_SIZE,       8,
		EGL_ALPHA_SIZE,      8,
		EGL_DEPTH_SIZE,      24,
		EGL_STENCIL_SIZE,    8,
		EGL_NONE
	};
	EGLint num_cfg = 0;
	if (!eglChooseConfig(dpy, cfg_attrs, &g_config, 1, &num_cfg) || num_cfg < 1) {
		return 0;
	}
	g_display = dpy;
	return 1;
}

struct hakios_gl *
hakios_gl_create(int version)
{
	if (!egl_init_once()) {
		return NULL;
	}
	struct hakios_gl *gl = calloc(1, sizeof(*gl));
	if (gl == NULL) {
		return NULL;
	}
	const EGLint pbuf_attrs[] = {
		EGL_WIDTH,  16,
		EGL_HEIGHT, 16,
		EGL_NONE
	};
	gl->surface = eglCreatePbufferSurface(g_display, g_config, pbuf_attrs);
	if (gl->surface == EGL_NO_SURFACE) {
		free(gl);
		return NULL;
	}
	const EGLint ctx_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, (version >= 3) ? 3 : 2,
		EGL_CONTEXT_RELEASE_BEHAVIOR_KHR, EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR,
		EGL_NONE
	};
	gl->context = eglCreateContext(g_display, g_config, EGL_NO_CONTEXT, ctx_attrs);
	if (gl->context == EGL_NO_CONTEXT) {
		const EGLint ctx_attrs_fallback[] = {
			EGL_CONTEXT_CLIENT_VERSION, (version >= 3) ? 3 : 2,
			EGL_NONE
		};
		gl->context = eglCreateContext(g_display, g_config, EGL_NO_CONTEXT, ctx_attrs_fallback);
	}
	if (gl->context == EGL_NO_CONTEXT) {
		eglDestroySurface(g_display, gl->surface);
		free(gl);
		return NULL;
	}
	return gl;
}

int
hakios_gl_make_current(struct hakios_gl *gl)
{
	if (!egl_init_once()) {
		return 0;
	}
	if (gl == NULL) {
		return eglMakeCurrent(g_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ? 1 : 0;
	}
	return eglMakeCurrent(g_display, gl->surface, gl->surface, gl->context) ? 1 : 0;
}

void
hakios_gl_destroy(struct hakios_gl *gl)
{
	if (gl == NULL) {
		return;
	}
	if (g_display != EGL_NO_DISPLAY) {
		if (gl->context != EGL_NO_CONTEXT) {
			eglDestroyContext(g_display, gl->context);
		}
		if (gl->surface != EGL_NO_SURFACE) {
			eglDestroySurface(g_display, gl->surface);
		}
	}
	free(gl);
}

const char *
hakios_gl_library(void)
{
	return "Mesa 26.3.2 Zink (PowerVR GE8320 Vulkan via EGL surfaceless)";
}

static int
open_pvr_conn(void)
{
	if (g_pvr_conn != 0) {
		return 1;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(HAKIOS_PVR_SERVICE));
	if (svc == 0) {
		return 0;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_pvr_conn);
	IOObjectRelease(svc);
	return kr == 0 && g_pvr_conn != 0;
}

int
hakios_gl_surface_texture(struct hakios_gl *gl, uint32_t surface)
{
	static void (*image_target)(unsigned target, void *image);
	static PFNEGLCREATEIMAGEKHRPROC create_image;
	static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
	static int procs_loaded;
	static int logged_fail;

	(void)gl;
	if (g_display == EGL_NO_DISPLAY || surface == 0) {
		return 0;
	}
	if (!procs_loaded) {
		procs_loaded = 1;
		create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
		destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
		image_target = (void (*)(unsigned, void *))eglGetProcAddress("glEGLImageTargetTexture2DOES");
	}
	if (!create_image || !destroy_image || !image_target || !open_pvr_conn()) {
		if (!logged_fail) {
			logged_fail = 1;
			fprintf(stderr, "hakios-gl: zero-copy init missing (ci=%d di=%d it=%d conn=%u)\n",
			    create_image != NULL, destroy_image != NULL, image_target != NULL, (unsigned)g_pvr_conn);
		}
		return 0;
	}

	struct hakios_pvr_surface_req req;
	memset(&req, 0, sizeof(req));
	req.surface = surface;
	req.handle = HAKIOS_DESCRIBE;
	size_t out_sz = sizeof(req);
	kern_return_t kr = IOConnectCallStructMethod(g_pvr_conn, HAKIOS_SURFACE_SEL, &req, sizeof(req), &req, &out_sz);
	if (kr != 0 || req.width == 0 || req.height == 0 || req.planes != 0 ||
	    req.pixelFormat != 0x42475241u /* 'BGRA' */ || req.rowBytes < req.width * 4u ||
	    req.size < (uint64_t)req.rowBytes * req.height) {
		if (!logged_fail) {
			logged_fail = 1;
			fprintf(stderr, "hakios-gl: zero-copy describe surf=%u fail kr=%#x fmt=%#x %ux%u pitch=%u sz=%llu\n",
			    surface, (unsigned)kr, req.pixelFormat, req.width, req.height, req.rowBytes,
			    (unsigned long long)req.size);
		}
		return 0;
	}

	char path1[] = "/private/var/tmp/hakios_surf_XXXXXX";
	int fd = mkstemp(path1);
	if (fd >= 0) {
		unlink(path1);
	} else {
		char path2[] = "/tmp/hakios_surf_XXXXXX";
		fd = mkstemp(path2);
		if (fd < 0) {
			if (!logged_fail) {
				logged_fail = 1;
				fprintf(stderr, "hakios-gl: zero-copy mkstemp failed\n");
			}
			return 0;
		}
		unlink(path2);
	}

	uint32_t hdr[2] = { HAKIOS_DMABUF_MAGIC, surface };
	if (pwrite(fd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) ||
	    ftruncate(fd, (off_t)req.size) != 0) {
		close(fd);
		return 0;
	}

	const EGLint attrs[] = {
		EGL_WIDTH, (EGLint)req.width,
		EGL_HEIGHT, (EGLint)req.height,
		EGL_LINUX_DRM_FOURCC_EXT, (EGLint)DRM_FORMAT_ARGB8888,
		EGL_DMA_BUF_PLANE0_FD_EXT, fd,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)req.offset,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)req.rowBytes,
		EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
		EGL_NONE
	};

	EGLImageKHR img = create_image(g_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	close(fd);
	if (img == EGL_NO_IMAGE_KHR) {
		if (!logged_fail) {
			logged_fail = 1;
			fprintf(stderr, "hakios-gl: zero-copy eglCreateImageKHR failed err=%#x (surf=%u %ux%u pitch=%u)\n",
			    (unsigned)eglGetError(), surface, req.width, req.height, req.rowBytes);
		}
		return 0;
	}

	while (glGetError() != 0) {
	}
	image_target(GL_TEXTURE_2D, img);
	unsigned gl_err = glGetError();
	destroy_image(g_display, img);
	if (gl_err != 0) {
		if (!logged_fail) {
			logged_fail = 1;
			fprintf(stderr, "hakios-gl: zero-copy glEGLImageTargetTexture2DOES failed err=%#x\n", gl_err);
		}
		return 0;
	}
	return 1;
}
