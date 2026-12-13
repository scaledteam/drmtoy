#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include <xf86drm.h>
#include <libdrm/drm_fourcc.h>
#include <xf86drmMode.h>

#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <poll.h>

#include <X11/Xatom.h>


#define MSG(fmt, ...) printf(fmt "\n", ##__VA_ARGS__)

#define ASSERT(cond) \
	if (!(cond)) { \
		MSG("ERROR @ %s:%d: (%s) failed", __FILE__, __LINE__, #cond); \
		return 0; \
	}

static EGLImageKHR
create_dmabuf_egl_image(EGLDisplay egl_display, unsigned int width,
			unsigned int height, uint32_t drm_format,
			uint32_t n_planes, const int *fds,
			const uint32_t *strides, const uint32_t *offsets,
			const uint64_t *modifiers)
{
	EGLAttrib attribs[47];
	int atti = 0;

	attribs[atti++] = EGL_WIDTH;
	attribs[atti++] = width;
	attribs[atti++] = EGL_HEIGHT;
	attribs[atti++] = height;
	attribs[atti++] = EGL_LINUX_DRM_FOURCC_EXT;
	attribs[atti++] = drm_format;

	if (n_planes > 0) {
		attribs[atti++] = EGL_DMA_BUF_PLANE0_FD_EXT;
		attribs[atti++] = fds[0];
		attribs[atti++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
		attribs[atti++] = offsets[0];
		attribs[atti++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
		attribs[atti++] = strides[0];
		if (modifiers) {
			attribs[atti++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
			attribs[atti++] = modifiers[0] & 0xFFFFFFFF;
			attribs[atti++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
			attribs[atti++] = modifiers[0] >> 32;
		}
	}

	if (n_planes > 1) {
		attribs[atti++] = EGL_DMA_BUF_PLANE1_FD_EXT;
		attribs[atti++] = fds[1];
		attribs[atti++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT;
		attribs[atti++] = offsets[1];
		attribs[atti++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;
		attribs[atti++] = strides[1];
		if (modifiers) {
			attribs[atti++] = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT;
			attribs[atti++] = modifiers[1] & 0xFFFFFFFF;
			attribs[atti++] = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT;
			attribs[atti++] = modifiers[1] >> 32;
		}
	}

	if (n_planes > 2) {
		attribs[atti++] = EGL_DMA_BUF_PLANE2_FD_EXT;
		attribs[atti++] = fds[2];
		attribs[atti++] = EGL_DMA_BUF_PLANE2_OFFSET_EXT;
		attribs[atti++] = offsets[2];
		attribs[atti++] = EGL_DMA_BUF_PLANE2_PITCH_EXT;
		attribs[atti++] = strides[2];
		if (modifiers) {
			attribs[atti++] = EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT;
			attribs[atti++] = modifiers[2] & 0xFFFFFFFF;
			attribs[atti++] = EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT;
			attribs[atti++] = modifiers[2] >> 32;
		}
	}

	if (n_planes > 3) {
		attribs[atti++] = EGL_DMA_BUF_PLANE3_FD_EXT;
		attribs[atti++] = fds[3];
		attribs[atti++] = EGL_DMA_BUF_PLANE3_OFFSET_EXT;
		attribs[atti++] = offsets[3];
		attribs[atti++] = EGL_DMA_BUF_PLANE3_PITCH_EXT;
		attribs[atti++] = strides[3];
		if (modifiers) {
			attribs[atti++] = EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT;
			attribs[atti++] = modifiers[3] & 0xFFFFFFFF;
			attribs[atti++] = EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT;
			attribs[atti++] = modifiers[3] >> 32;
		}
	}

	attribs[atti++] = EGL_NONE;

	return eglCreateImage(egl_display, EGL_NO_CONTEXT,
			      EGL_LINUX_DMA_BUF_EXT, 0, attribs);
}


/* ------------------------------------------------------------------------
 * Frame capture mechanism (borrowed from drm_monitor / obs-vkcapture's
 * vkcapture-kmsgrab.c): instead of scanning planes for a framebuffer on
 * every frame, we ask the kernel to notify us via CRTC sequence events
 * exactly when a CRTC flips to a new scanout buffer. On each event we read
 * the CRTC's current framebuffer directly (drmModeGetCrtc -> buffer_id),
 * prime its handles into dma-buf fds and re-import them as an EGL image.
 * ------------------------------------------------------------------------ */

struct crtc {
	uint32_t id;
	uint64_t seq;
	uint64_t ns;
	uint32_t last_fb; /* for the polling fallback */
};

static EGLDisplay g_edisp = EGL_NO_DISPLAY;
static EGLImageKHR g_eimg = EGL_NO_IMAGE;
static GLuint g_tex = 1;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC g_gl_image_target = NULL;

static int monitor_crtc(int fd, struct crtc *crtc) {
	uint32_t queue_flags = DRM_CRTC_SEQUENCE_RELATIVE |
		DRM_CRTC_SEQUENCE_NEXT_ON_MISS;
	int ret = drmCrtcQueueSequence(fd, crtc->id, queue_flags,
		1, NULL, (uint64_t)crtc);
	if (ret != 0 && errno != EINVAL) {
		perror("drmCrtcQueueSequence");
		return ret;
	}
	if (ret != 0)
		MSG("drmCrtcQueueSequence: CRTC %u does not support "
		    "sequence events (EINVAL), using polling fallback",
		    crtc->id);
	return 0;
}

/* Import the CRTC's current framebuffer as a new EGL image and bind it. */
static int update_frame(int fd, struct crtc *crtc) {
	drmModeCrtcPtr crtc_my = drmModeGetCrtc(fd, crtc->id);
	if (!crtc_my)
		return 0;
	uint32_t fb_id = crtc_my->buffer_id;
	drmModeFreeCrtc(crtc_my);
	if (fb_id == 0)
		return 0; /* CRTC is off */
	crtc->last_fb = fb_id;

	drmModeFB2Ptr fb = drmModeGetFB2(fd, fb_id);
	if (!fb) {
		MSG("Cannot get fb %u of CRTC %u", fb_id, crtc->id);
		return 0;
	}

	int dma_buf_fd[4] = {-1, -1, -1, -1};
	int nplanes = 0;
	for (int i = 0; i < 4; i++) {
		if (fb->handles[i] == 0)
			break;
		nplanes = i + 1;
		if (drmPrimeHandleToFD(fd, fb->handles[i],
				       O_RDONLY | O_CLOEXEC,
				       &dma_buf_fd[i])) {
			MSG("Cannot prime handle %u of fb %u",
			    fb->handles[i], fb_id);
			nplanes = i;
			break;
		}
	}

	uint64_t modifiers[4] = {0};
	const uint64_t *mods = NULL;
	if (nplanes > 0 && (fb->flags & DRM_MODE_FB_MODIFIERS)) {
		for (int i = 0; i < nplanes; i++)
			modifiers[i] = fb->modifier;
		mods = modifiers;
	}

	EGLImageKHR eimg = NULL;
	if (nplanes > 0) {
		eimg = create_dmabuf_egl_image(g_edisp, fb->width,
					       fb->height, fb->pixel_format,
					       nplanes, dma_buf_fd,
					       fb->pitches, fb->offsets,
					       mods);
	}

	uint32_t fb_w = fb->width, fb_h = fb->height;
	uint32_t fmt = fb->pixel_format;

	drmModeFreeFB2(fb);
	for (int i = 0; i < 4; i++)
		if (dma_buf_fd[i] >= 0)
			close(dma_buf_fd[i]);

	if (!eimg) {
		EGLint err = eglGetError();
		MSG("Cannot import fb %u (%ux%u fmt=%#x planes=%d) as EGL "
		    "image, EGL error %#x. Run with sudo or: "
		    "setcap cap_sys_admin+ep", fb_id, fb_w, fb_h,
		    fmt, nplanes, (unsigned)err);
		return 0;
	}

	if (g_eimg != EGL_NO_IMAGE)
		eglDestroyImage(g_edisp, g_eimg);
	g_eimg = eimg;

	glBindTexture(GL_TEXTURE_2D, g_tex);
	g_gl_image_target(GL_TEXTURE_2D, g_eimg);
	/* The imported image has no mipmaps: without this the texture is
	 * "incomplete" (default MIN_FILTER is NEAREST_MIPMAP_LINEAR) and
	 * samples as black. */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

	static int first_frame = 1;
	if (first_frame) {
		first_frame = 0;
		MSG("Showing fb %u: %ux%u fmt=%#x planes=%d", fb_id,
		    fb_w, fb_h, fmt, nplanes);
	}
	return 1;
}

/* Polling fallback: re-check CRTCs for a changed scanout buffer. */
static void check_crtcs(int fd, struct crtc *crtcs, size_t crtcs_len) {
	for (size_t i = 0; i < crtcs_len; i++) {
		drmModeCrtcPtr c = drmModeGetCrtc(fd, crtcs[i].id);
		if (!c)
			continue;
		uint32_t fb_id = c->buffer_id;
		drmModeFreeCrtc(c);
		if (fb_id != 0 && fb_id != crtcs[i].last_fb)
			update_frame(fd, &crtcs[i]);
	}
}

static void handle_sequence(int fd, uint64_t seq, uint64_t ns, uint64_t data) {
	struct crtc *crtc = (struct crtc *)data;
	crtc->seq = seq;
	crtc->ns = ns;

	update_frame(fd, crtc);

	monitor_crtc(fd, crtc);
}

int main(int argc, const char *argv[]) {

	const char *card = (argc > 1 && argv[1][0] == '/') ? argv[1] : "/dev/dri/card0";

	int width = 1280;
	int height = 720;
	int fullscreen = 0;

	if (argc >= 2) {
		sscanf(argv[argc - 1], "%i", &width);
		if (width == -1) {
			fullscreen = 1;
			width = 1280;
		}
	}
	if (argc >= 3 && argv[argc - 2][0] != '/') {
		sscanf(argv[argc - 2], "%i", &width);
		sscanf(argv[argc - 1], "%i", &height);
	}

	// render all
	Display *xdisp;
	ASSERT(xdisp = XOpenDisplay(NULL));
	eglBindAPI(EGL_OPENGL_API);
	EGLDisplay edisp = eglGetDisplay(xdisp);
	EGLint ver_min, ver_maj;
	eglInitialize(edisp, &ver_maj, &ver_min);

	static const EGLint econfattrs[] = {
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
	EGLint num_config;
	eglChooseConfig(edisp, econfattrs, &config, 1, &num_config);

	XVisualInfo *vinfo = NULL;
	{
		XVisualInfo xvisual_info = {0};
		int num_visuals;
		ASSERT(eglGetConfigAttrib(edisp, config, EGL_NATIVE_VISUAL_ID, (EGLint*)&xvisual_info.visualid));
		ASSERT(vinfo = XGetVisualInfo(xdisp, VisualScreenMask | VisualIDMask, &xvisual_info, &num_visuals));
	}

	XSetWindowAttributes winattrs = {0};
	winattrs.event_mask = KeyPressMask | KeyReleaseMask |
		ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
		ExposureMask | VisibilityChangeMask | StructureNotifyMask;
	winattrs.border_pixel = 0;
	winattrs.bit_gravity = StaticGravity;
	winattrs.colormap = XCreateColormap(xdisp,
		RootWindow(xdisp, vinfo->screen),
		vinfo->visual, AllocNone);
	ASSERT(winattrs.colormap != None);
	winattrs.override_redirect = False;

	Window xwin = XCreateWindow(xdisp, RootWindow(xdisp, vinfo->screen),
		0, 0, width, height,
		0, vinfo->depth, InputOutput, vinfo->visual,
		CWBorderPixel | CWBitGravity | CWEventMask | CWColormap,
		&winattrs);
	ASSERT(xwin);


	// class window
	XClassHint* class_hints = XAllocClassHint();
	class_hints->res_name = (char*)malloc(sizeof(char)*8);
	class_hints->res_class = (char*)malloc(sizeof(char)*8);
	strcpy(class_hints->res_name, "kmsgrab");
	strcpy(class_hints->res_class, "kmsgrab");
	XSetClassHint(xdisp, xwin, class_hints);


	if (fullscreen) {
		Atom wm_state   = XInternAtom (xdisp, "_NET_WM_STATE", true );
		Atom wm_fullscreen = XInternAtom (xdisp, "_NET_WM_STATE_FULLSCREEN", true );
		XChangeProperty(xdisp, xwin, wm_state, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wm_fullscreen, 1);
	}

	XStoreName(xdisp, xwin, "kmsgrab");

	{
		Atom delete_message = XInternAtom(xdisp, "WM_DELETE_WINDOW", True);
		XSetWMProtocols(xdisp, xwin, &delete_message, 1);
	}

	XMapWindow(xdisp, xwin);

	static const EGLint ectx_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2,
		EGL_NONE
	};
	EGLContext ectx = eglCreateContext(edisp, config,
		EGL_NO_CONTEXT, ectx_attrs);
	ASSERT(EGL_NO_CONTEXT != ectx);

	EGLSurface esurf = eglCreateWindowSurface(edisp, config, xwin, 0);
	ASSERT(EGL_NO_SURFACE != esurf);

	ASSERT(eglMakeCurrent(edisp, esurf,
		esurf, ectx));

	g_edisp = edisp;

	// FIXME check for GL_OES_EGL_image (or alternatives)
	glBindTexture(GL_TEXTURE_2D, g_tex);
	g_gl_image_target =
		(PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	ASSERT(g_gl_image_target);

	const char *fragment =
		"#version 130\n"
		"uniform vec2 res;\n"
		"uniform sampler2D tex;\n"
		"void main() {\n"
			"vec2 uv = gl_FragCoord.xy / res;\n"
			"uv.y = 1. - uv.y;\n"
			"gl_FragColor = texture(tex, uv);\n"
		"}\n"
	;
	int prog = ((PFNGLCREATESHADERPROGRAMVPROC)(eglGetProcAddress("glCreateShaderProgramv")))(GL_FRAGMENT_SHADER, 1, &fragment);
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "tex"), 0);


	MSG("Opening card %s", card);
	const int drmfd = open(card, O_RDONLY | O_CLOEXEC);
	if (drmfd < 0) {
		perror("Cannot open card");
		return 1;
	}
	drmSetClientCap(drmfd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);

	// Subscribe to scanout flips on every CRTC (drm_monitor mechanism)
	struct crtc crtcs[64] = {{0}};
	size_t crtcs_len = 0;

	drmModeResPtr res = drmModeGetResources(drmfd);
	if (!res) {
		perror("drmModeGetResources");
		close(drmfd);
		return 1;
	}
	if (res->count_crtcs > (int)(sizeof(crtcs) / sizeof(crtcs[0])))
		res->count_crtcs = (int)(sizeof(crtcs) / sizeof(crtcs[0]));

	for (int i = 0; i < res->count_crtcs; i++) {
		struct crtc *crtc = &crtcs[i];
		crtc->id = res->crtcs[i];

		int ret = drmCrtcGetSequence(drmfd, crtc->id, &crtc->seq, &crtc->ns);
		if (ret != 0 && errno != EINVAL) {
			// EINVAL can happen if the CRTC is disabled
			perror("drmCrtcGetSequence");
			drmModeFreeResources(res);
			close(drmfd);
			return 1;
		}

		if (monitor_crtc(drmfd, crtc) != 0) {
			drmModeFreeResources(res);
			close(drmfd);
			return 1;
		}
		crtcs_len++;
	}
	drmModeFreeResources(res);

	// Show the current scanout right away, before the first flip event
	for (size_t i = 0; i < crtcs_len; i++)
		update_frame(drmfd, &crtcs[i]);

	for (;;) {
		while (XPending(xdisp)) {
			XEvent e;
			XNextEvent(xdisp, &e);
			switch (e.type) {
				case ConfigureNotify:
					{
						width = e.xconfigure.width;
						height = e.xconfigure.height;
					}
					break;

				case KeyPress:
					switch(XLookupKeysym(&e.xkey, 0)) {
						case XK_Escape:
						case XK_q:
							goto exit;
					}
					break;

				case ClientMessage:
				case DestroyNotify:
				case UnmapNotify:
					goto exit;
			}
		}

		// Wait for a DRM flip event or X activity
		struct pollfd pfds[2];
		pfds[0].fd = drmfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = ConnectionNumber(xdisp);
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;

		int pret = poll(pfds, 2, 100);
		if (pret < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}

		if (pret == 0) {
			// Fallback in case CRTC sequence events are missing:
			// re-check scanout buffers periodically.
			check_crtcs(drmfd, crtcs, crtcs_len);
		}

		if (pfds[0].revents & POLLIN) {
			drmEventContext ctx = {
				.version = 4,
				.sequence_handler = handle_sequence,
			};
			if (drmHandleEvent(drmfd, &ctx) != 0)
				perror("drmHandleEvent");
		}

		glBindTexture(GL_TEXTURE_2D, g_tex);

		glViewport(0, 0, width, height);
		glClear(GL_COLOR_BUFFER_BIT);

		glUniform2f(glGetUniformLocation(prog, "res"), (float)width, (float)height);
		glRects(-1, -1, 1, 1);

		if (!eglSwapBuffers(edisp, esurf))
			break;
	}

exit:
	if (g_eimg != EGL_NO_IMAGE)
		eglDestroyImage(edisp, g_eimg);
	close(drmfd);
	eglMakeCurrent(edisp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(edisp, ectx);
	eglDestroySurface(edisp, esurf);
	XDestroyWindow(xdisp, xwin);
	free(vinfo);
	eglTerminate(edisp);
	XCloseDisplay(xdisp);
	return 0;
}