/*
 * zink_gl_test: OpenGL ES 3.0 hardware render test through Mesa 26.3.2 Zink + EGL surfaceless
 * on top of PowerVR Rogue GE8320 Vulkan ICD (libvulkan_powervr_mesa.dylib).
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define W 256
#define H 256

static void
say(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%s\n", buf);
	fflush(stdout);
	sysctlbyname("kern.hakios.say", NULL, NULL, buf, strlen(buf));
}

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000ULL;
}

static GLuint
mk_shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[256] = "";
		glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
		say("zink_gl_test: shader err: %s", log);
		return 0;
	}
	return s;
}

int
main(void)
{
	setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
	setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
	setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 0);

	uint64_t t0 = now_ms();
	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLint maj = 0, min = 0;
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)) {
		say("zink_gl_test: FAIL eglInitialize err=%#x", eglGetError());
		return 1;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	const EGLint cfg_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_NONE
	};
	EGLConfig cfg = NULL;
	EGLint ncfg = 0;
	if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
		say("zink_gl_test: FAIL eglChooseConfig err=%#x", eglGetError());
		return 1;
	}
	const EGLint pbuf_attrs[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
	EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pbuf_attrs);
	const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
	if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		say("zink_gl_test: FAIL context/makeCurrent err=%#x", eglGetError());
		return 1;
	}
	say("zink_gl_test: EGL %d.%d (%llums) VENDOR=\"%s\" RENDERER=\"%s\" VER=\"%s\"",
	    maj, min, (unsigned long long)(now_ms() - t0),
	    (const char *)glGetString(GL_VENDOR),
	    (const char *)glGetString(GL_RENDERER),
	    (const char *)glGetString(GL_VERSION));

	const char *vs_src =
	    "attribute vec2 pos; attribute vec3 col; varying vec3 vcol;\n"
	    "void main() { gl_Position = vec4(pos, 0.0, 1.0); vcol = col; }\n";
	const char *fs_src =
	    "precision mediump float; varying vec3 vcol;\n"
	    "void main() { gl_FragColor = vec4(vcol, 1.0); }\n";
	GLuint vs = mk_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = mk_shader(GL_FRAGMENT_SHADER, fs_src);
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "col");
	glLinkProgram(prog);
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		say("zink_gl_test: FAIL link");
		return 1;
	}

	static const float verts[] = {
		 0.0f,  0.75f, 1.0f, 0.1f, 0.1f,
		 0.75f, -0.75f, 0.1f, 1.0f, 0.1f,
		-0.75f, -0.75f, 0.1f, 0.3f, 1.0f,
	};
	/* Test 1: pure glClear + glReadPixels */
	glViewport(0, 0, W, H);
	glClearColor(0.0f, 1.0f, 0.5f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	uint64_t tc0 = now_ms();
	glFinish();
	uint32_t *px = malloc(W * H * 4);
	memset(px, 0xAA, W * H * 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	uint32_t pc = px[(H / 2) * W + (W / 2)];
	say("zink_gl_test: Test1(CLEAR) %s %llums p(128)=0x%08x err=%#x",
	    (((pc >> 8) & 0xFFu) > 250u && ((pc >> 16) & 0xFFu) > 120u) ? "PASS" : "FAIL",
	    (unsigned long long)(now_ms() - tc0), pc, glGetError());

	/* Test 2: GLSL shader RGB triangle + glReadPixels */
	glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	uint64_t t1 = now_ms();
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();
	uint64_t dt = now_ms() - t1;

	memset(px, 0x55, W * H * 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	uint32_t corner = px[2 * W + 2];
	uint32_t mid = px[(H / 2) * W + (W / 2)];
	int pass = (glGetError() == 0) && (mid != corner) &&
	    ((mid & 0xFFu) > 40u) && (((mid >> 8) & 0xFFu) > 40u) && (((mid >> 16) & 0xFFu) > 40u);
	say("zink_gl_test: Test2(TRIANGLE) %s %llums corner=0x%08x mid=0x%08x err=%#x",
	    pass ? "PASS" : "FAIL", (unsigned long long)dt, corner, mid, glGetError());
	free(px);
	eglDestroyContext(dpy, ctx);
	eglDestroySurface(dpy, surf);
	eglTerminate(dpy);
	return pass ? 0 : 1;
}
