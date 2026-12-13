/* kmsgrab2.c - show the current screen content in an X11 window.
 *
 * Capture mechanism (from drm_monitor / obs-vkcapture): subscribe to CRTC
 * sequence events; on every scanout flip, read the CRTC's framebuffer,
 * prime its handles into dma-buf fds and import them as an EGL image.
 *
 * Usage: kmsgrab [-d device] [-c crtc_id] [-i swap_interval] [-w width]
 *        [-h height]  (needs sudo or cap_sys_admin). Defaults: /dev/dri/card0,
 *        all CRTCs, swap interval 1, window bounds 1280x720. The captured
 *        frame's resolution is detected and the window is resized to that
 *        aspect ratio, fitted inside the -w x -h bounds.
 */

#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>

#define MSG(fmt, ...) printf(fmt "\n", ##__VA_ARGS__)

static int crtc_id = -1; /* -1: all CRTCs */

static uint32_t watched[16]; /* monitored CRTC ids */
static uint32_t last_fb[16]; /* scanout buffer shown per CRTC */
static int nwatched;
static int dirty = 1;        /* window content needs a redraw */

static Display *xdisp;
static Window win;
static int width, height;                 /* current window size */
static int bound_w = 1280, bound_h = 720; /* max window size (-w/-h) */

static EGLDisplay edisp;
static EGLImageKHR eimg = EGL_NO_IMAGE;
static GLuint tex = 1;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;

/* Import a dma-buf as an EGL image. The EGL_DMA_BUF_PLANE<n>_* attribute
 * values are consecutive, so plane i uses base + i*3. */
static EGLImageKHR create_image(unsigned w, unsigned h, uint32_t fmt,
		int nplanes, const int *fds,
		const uint32_t *strides, const uint32_t *offsets)
{
	EGLAttrib a[7 + 4 * 5 + 1];
	int n = 0;

	a[n++] = EGL_WIDTH;
	a[n++] = w;
	a[n++] = EGL_HEIGHT;
	a[n++] = h;
	a[n++] = EGL_LINUX_DRM_FOURCC_EXT;
	a[n++] = fmt;
	for (int i = 0; i < nplanes && i < 4; i++) {
		a[n++] = EGL_DMA_BUF_PLANE0_FD_EXT + i * 3;
		a[n++] = fds[i];
		a[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT + i * 3;
		a[n++] = offsets[i];
		a[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT + i * 3;
		a[n++] = strides[i];
	}
	a[n++] = EGL_NONE;

	return eglCreateImage(edisp, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, 0, a);
}

/* Lock the window to a fixed size: min == max in WM_NORMAL_HINTS, plus
 * Motif hints allowing move but not resize (honored by mutter/metacity/xfwm). */
static void lock_size(int w, int h) {
	XSizeHints *sh = XAllocSizeHints();
	if (sh) {
		sh->flags = PSize | PMinSize | PMaxSize;
		sh->min_width = sh->max_width = w;
		sh->min_height = sh->max_height = h;
		XSetWMNormalHints(xdisp, win, sh);
		XFree(sh);
	}
	Atom mh_atom = XInternAtom(xdisp, "_MOTIF_WM_HINTS", False);
	if (mh_atom != None) {
		unsigned long mh[5] = { 1, 1, 0, 0, 0 }; /* flags=functions, functions=move-only */
		XChangeProperty(xdisp, win, mh_atom, mh_atom, 32, PropModeReplace,
			(unsigned char *)mh, 5);
	}
}

/* Resize the window to the frame's aspect ratio, fitted inside the -w x -h
 * bounds (the largest such rectangle; it touches one of the bounds). */
static void fit_window(unsigned fw, unsigned fh) {
	if (!fw || !fh)
		return;
	int nw, nh;
	if ((long long)bound_w * fh <= (long long)bound_h * fw) {
		nw = bound_w;
		nh = (int)((long long)fh * bound_w / fw);
	} else {
		nh = bound_h;
		nw = (int)((long long)fw * bound_h / fh);
	}
	if (nw < 1)
		nw = 1;
	if (nh < 1)
		nh = 1;
	if (nw != width || nh != height) {
		XResizeWindow(xdisp, win, nw, nh);
		lock_size(nw, nh); /* keep the new size locked too */
	}
}

/* Grab the CRTC's current scanout buffer and show it. */
static void update_frame(int fd, uint32_t crtc_id) {
	drmModeCrtcPtr crtc = drmModeGetCrtc(fd, crtc_id);
	if (!crtc)
		return;
	uint32_t fb_id = crtc->buffer_id;
	drmModeFreeCrtc(crtc);
	if (fb_id == 0)
		return; /* CRTC is off */

	drmModeFB2Ptr fb = drmModeGetFB2(fd, fb_id);
	if (!fb) {
		MSG("Cannot get fb %u (run with sudo or: setcap cap_sys_admin+ep)", fb_id);
		return;
	}

	int fds[4] = {-1, -1, -1, -1};
	int nplanes = 0;
	while (nplanes < 4 && fb->handles[nplanes]) {
		if (drmPrimeHandleToFD(fd, fb->handles[nplanes],
				       O_RDONLY | O_CLOEXEC, &fds[nplanes]))
			break;
		nplanes++;
	}

	unsigned w = fb->width, h = fb->height;
	uint32_t fmt = fb->pixel_format;

	/* Resize the window only when the frame resolution changes, not every
	 * frame. */
	static unsigned last_fw, last_fh;
	if (w != last_fw || h != last_fh) {
		last_fw = w;
		last_fh = h;
		fit_window(w, h); /* match the window to the frame's aspect ratio */
	}

	EGLImageKHR img = NULL;
	if (nplanes > 0)
		img = create_image(w, h, fmt, nplanes, fds, fb->pitches, fb->offsets);

	drmModeFreeFB2(fb);
	for (int i = 0; i < 4; i++)
		if (fds[i] >= 0)
			close(fds[i]);

	if (!img) {
		MSG("Cannot import fb %u (%ux%u fmt=%#x planes=%d), EGL error %#x",
		    fb_id, w, h, fmt, nplanes, (unsigned)eglGetError());
		return;
	}

	if (eimg != EGL_NO_IMAGE)
		eglDestroyImage(edisp, eimg);
	eimg = img;

	glBindTexture(GL_TEXTURE_2D, tex);
	image_target(GL_TEXTURE_2D, eimg);
	/* The imported image has no mipmaps: without this the texture is
	 * "incomplete" and samples as black. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

	static int shown;
	if (!shown) {
		shown = 1;
		MSG("Showing %ux%u", w, h);
	}
}

static int monitor_crtc(int fd, uint32_t crtc_id) {
	uint32_t flags = DRM_CRTC_SEQUENCE_RELATIVE |
		DRM_CRTC_SEQUENCE_NEXT_ON_MISS;
	int ret = drmCrtcQueueSequence(fd, crtc_id, flags, 1, NULL, crtc_id);
	if (ret != 0 && errno != EINVAL) {
		perror("drmCrtcQueueSequence");
		return ret;
	}
	return 0;
}

/* The event only wakes us up and re-arms the sequence. The actual grab is
 * done in the main loop, right before drawing, so it is always as fresh as
 * possible and any flips that piled up are coalesced into one import. */
static void handle_sequence(int fd, uint64_t seq, uint64_t ns, uint64_t data) {
	(void)seq;
	(void)ns;
	monitor_crtc(fd, (uint32_t)data);
}

static void usage(const char *prog) {
	MSG("Usage: %s [-d device] [-c crtc_id] [-i swap_interval] [-w width] [-h height]\n"
	    "  -d  DRM device (default /dev/dri/card0)\n"
	    "  -c  CRTC id (default: all CRTCs)\n"
	    "  -i  EGL swap interval (default 1; 0 = lowest latency)\n"
	    "  -w  Max window width (default 1280); the frame is scaled to fit\n"
	    "      inside it, preserving the screen's aspect ratio\n"
	    "  -h  Max window height (default 720)", prog);
}

int main(int argc, char **argv) {
	const char *card = "/dev/dri/card0";
	int swap_interval = 1;

	int opt;
	while ((opt = getopt(argc, argv, "w:h:d:c:i:")) != -1) {
		switch (opt) {
		case 'w':
			bound_w = atoi(optarg);
			break;
		case 'h':
			bound_h = atoi(optarg);
			break;
		case 'd':
			card = optarg;
			break;
		case 'c':
			crtc_id = (int)strtol(optarg, NULL, 0);
			break;
		case 'i':
			swap_interval = atoi(optarg);
			break;
		default:
			usage(argv[0]);
			return 1;
		}
	}
	if (bound_w <= 0 || bound_h <= 0) {
		MSG("-w and -h must be positive");
		usage(argv[0]);
		return 1;
	}
	width = bound_w;
	height = bound_h;

	/* --- X11 window + EGL/OpenGL context --- */
	xdisp = XOpenDisplay(NULL);
	if (!xdisp) {
		MSG("Cannot open X display");
		return 1;
	}
	eglBindAPI(EGL_OPENGL_API);
	EGLint maj, min;
	edisp = eglGetDisplay(xdisp);
	eglInitialize(edisp, &maj, &min);

	static const EGLint cfg_attr[] = {
		EGL_BUFFER_SIZE, 32,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_NONE
	};
	EGLConfig config;
	EGLint nconfig;
	if (!eglChooseConfig(edisp, cfg_attr, &config, 1, &nconfig) || !nconfig) {
		MSG("No suitable EGL config");
		return 1;
	}

	XVisualInfo vi_t = {0};
	int nvisuals;
	eglGetConfigAttrib(edisp, config, EGL_NATIVE_VISUAL_ID, (EGLint*)&vi_t.visualid);
	XVisualInfo *vinfo = XGetVisualInfo(xdisp, VisualScreenMask | VisualIDMask, &vi_t, &nvisuals);
	if (!vinfo) {
		MSG("No matching visual");
		return 1;
	}

	XSetWindowAttributes wa = {0};
	wa.event_mask = KeyPressMask | StructureNotifyMask | ExposureMask;
	wa.colormap = XCreateColormap(xdisp, RootWindow(xdisp, vinfo->screen),
		vinfo->visual, AllocNone);
	win = XCreateWindow(xdisp, RootWindow(xdisp, vinfo->screen),
		0, 0, width, height, 0, vinfo->depth, InputOutput,
		vinfo->visual, CWEventMask | CWColormap, &wa);
	XStoreName(xdisp, win, "kmsgrab");
	lock_size(width, height); /* non-resizable from the start */
	XMapWindow(xdisp, win);

	static const EGLint ctx_attr[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2,
		EGL_NONE
	};
	EGLContext ctx = eglCreateContext(edisp, config, EGL_NO_CONTEXT, ctx_attr);
	EGLSurface surf = eglCreateWindowSurface(edisp, config, win, 0);
	if (!ctx || !surf || !eglMakeCurrent(edisp, surf, surf, ctx)) {
		MSG("Cannot create EGL context/surface");
		return 1;
	}
	eglSwapInterval(edisp, swap_interval);

	image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	if (!image_target) {
		MSG("No glEGLImageTargetTexture2DOES");
		return 1;
	}

	const char *frag_src =
		"#version 130\n"
		"uniform vec2 res;\n"
		"uniform sampler2D tex;\n"
		"void main() {\n"
		"	vec2 uv = gl_FragCoord.xy / res;\n"
		"	uv.y = 1. - uv.y;\n"
		"	gl_FragColor = texture(tex, uv);\n"
		"}\n";
	GLuint prog = ((PFNGLCREATESHADERPROGRAMVPROC)
		eglGetProcAddress("glCreateShaderProgramv"))(GL_FRAGMENT_SHADER, 1, &frag_src);
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "tex"), 0);

	/* --- DRM capture --- */
	MSG("Opening card %s", card);
	int drmfd = open(card, O_RDONLY | O_CLOEXEC);
	if (drmfd < 0) {
		perror("Cannot open card");
		return 1;
	}
	drmSetClientCap(drmfd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);

	drmModeResPtr res = drmModeGetResources(drmfd);
	if (!res) {
		perror("drmModeGetResources");
		close(drmfd);
		return 1;
	}
	for (int i = 0; i < res->count_crtcs && nwatched < 16; i++) {
		if (crtc_id != -1 && (int)res->crtcs[i] != crtc_id)
			continue;
		if (monitor_crtc(drmfd, res->crtcs[i]) != 0) {
			drmModeFreeResources(res);
			close(drmfd);
			return 1;
		}
		watched[nwatched] = res->crtcs[i];
		last_fb[nwatched] = 0;
		update_frame(drmfd, res->crtcs[i]); /* show current scanout at once */
		nwatched++;
	}
	drmModeFreeResources(res);

	/* --- main loop --- */
	for (;;) {
		while (XPending(xdisp)) {
			XEvent e;
			XNextEvent(xdisp, &e);
			if (e.type == ConfigureNotify) {
				width = e.xconfigure.width;
				height = e.xconfigure.height;
				dirty = 1;
			} else if (e.type == Expose) {
				dirty = 1;
			} else if (e.type == KeyPress) {
				KeySym ks = XLookupKeysym(&e.xkey, 0);
				if (ks == XK_Escape || ks == XK_q)
					goto exit;
			} else if (e.type == DestroyNotify) {
				goto exit;
			}
		}

		struct pollfd pfds[2] = {
			{drmfd, POLLIN, 0},
			{ConnectionNumber(xdisp), POLLIN, 0},
		};
		/* Short timeout as a safety net: a flip that slipped between
		 * sequence re-arms (or a CRTC that rejected the queue) is
		 * still noticed within a few ms. */
		int pret = poll(pfds, 2, 5);
		if (pret < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}

		if (pfds[0].revents & POLLIN) {
			drmEventContext ev = {
				.version = 4,
				.sequence_handler = handle_sequence,
			};
			if (drmHandleEvent(drmfd, &ev) != 0)
				perror("drmHandleEvent");
		}

		/* Grab once per wakeup, right before drawing: however many
		 * events piled up during the previous swap, only the newest
		 * scanout buffer matters. */
		for (int i = 0; i < nwatched; i++) {
			drmModeCrtcPtr c = drmModeGetCrtc(drmfd, watched[i]);
			if (!c)
				continue;
			if (c->buffer_id != last_fb[i]) {
				last_fb[i] = c->buffer_id;
				update_frame(drmfd, watched[i]);
				dirty = 1;
			}
			drmModeFreeCrtc(c);
		}

		if (!dirty)
			continue;
		glBindTexture(GL_TEXTURE_2D, tex);
		glViewport(0, 0, width, height);
		glClear(GL_COLOR_BUFFER_BIT);
		glUniform2f(glGetUniformLocation(prog, "res"), (float)width, (float)height);
		glRects(-1, -1, 1, 1);
		if (!eglSwapBuffers(edisp, surf))
			break;
		dirty = 0;
	}

exit:
	if (eimg != EGL_NO_IMAGE)
		eglDestroyImage(edisp, eimg);
	close(drmfd);
	eglMakeCurrent(edisp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(edisp, ctx);
	eglDestroySurface(edisp, surf);
	XDestroyWindow(xdisp, win);
	free(vinfo);
	eglTerminate(edisp);
	XCloseDisplay(xdisp);
	return 0;
}
