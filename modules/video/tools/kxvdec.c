// SPDX-License-Identifier: GPL-2.0
// kxvdec CODEC FILE [LOOPS]: decode a video track with one named decoder into an ImageReader (nothing on the screen).
// Prints speed, CPU time of the whole phone, picture format, and colours of one picture read through OpenGL.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double cpu_busy(void)
{
	unsigned long long u = 0, n = 0, s = 0, i, w, q = 0, sq = 0;
	FILE *f = fopen("/proc/stat", "r");
	if (!f) return 0;
	if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &s, &i, &w, &q, &sq) != 7) u = 0;
	fclose(f);
	return (u + n + s + q + sq) / 100.0;
}

static GLuint sh(GLenum ty, const char *src)
{
	GLuint s = glCreateShader(ty);
	glShaderSource(s, 1, &src, NULL); glCompileShader(s);
	return s;
}

static void colours(AHardwareBuffer *ab)
{
	EGLDisplay dp = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLConfig cf; EGLint n;
	EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
	EGLint pa[] = { EGL_WIDTH, 256, EGL_HEIGHT, 256, EGL_NONE }, xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE }, ia[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
	eglInitialize(dp, NULL, NULL); eglChooseConfig(dp, ca, &cf, 1, &n);
	EGLSurface su = eglCreatePbufferSurface(dp, cf, pa);
	EGLContext cx = eglCreateContext(dp, cf, EGL_NO_CONTEXT, xa);
	eglMakeCurrent(dp, su, su, cx);
	PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC gncb = (void *)eglGetProcAddress("eglGetNativeClientBufferANDROID");
	PFNEGLCREATEIMAGEKHRPROC ci = (void *)eglGetProcAddress("eglCreateImageKHR");
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC tgt = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	EGLImageKHR im = ci(dp, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, gncb(ab), ia);
	if (im == EGL_NO_IMAGE_KHR) { printf("COLOURS: OpenGL refuses the picture, 0x%x\n", eglGetError()); return; }
	GLuint tx, pr = glCreateProgram();
	glGenTextures(1, &tx); glBindTexture(GL_TEXTURE_EXTERNAL_OES, tx);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	tgt(GL_TEXTURE_EXTERNAL_OES, im);
	glAttachShader(pr, sh(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 t; void main(){ t = vec2(p.x*0.5+0.5, 0.5-p.y*0.5); gl_Position = vec4(p,0.0,1.0); }"));
	glAttachShader(pr, sh(GL_FRAGMENT_SHADER, "#extension GL_OES_EGL_image_external : require\nprecision mediump float; varying vec2 t; uniform samplerExternalOES s; void main(){ gl_FragColor = texture2D(s, t); }"));
	glBindAttribLocation(pr, 0, "p"); glLinkProgram(pr); glUseProgram(pr);
	static const float q[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q); glEnableVertexAttribArray(0);
	glViewport(0, 0, 256, 256); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	/* two rows, upper and lower half: a wrong place of the colour plane shows as a difference between them */
	for (int y = 224; y > 0; y -= 192) {
		printf("COLOURS %s:", y > 128 ? "top   " : "bottom");
		for (int b = 0; b < 8; b++) { unsigned char px[4]; glReadPixels(b * 32 + 16, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px); printf(" %3d,%3d,%3d |", px[0], px[1], px[2]); }
		printf(" err 0x%x\n", glGetError());
	}
}

/* bar pictures: every column has one colour. Count points that differ from the middle value of their column. */
static long scan(AHardwareBuffer *ab, long *pts)
{
	static int ready; static GLuint tx, pr; static EGLDisplay dp; static unsigned char px[256 * 256 * 4];
	static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC gncb; static PFNEGLCREATEIMAGEKHRPROC ci; static PFNEGLDESTROYIMAGEKHRPROC di; static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC tgt;
	EGLint ia[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
	long bad = 0;
	if (!ready) {
		colours(ab); ready = 1; dp = eglGetDisplay(EGL_DEFAULT_DISPLAY);
		gncb = (void *)eglGetProcAddress("eglGetNativeClientBufferANDROID"); ci = (void *)eglGetProcAddress("eglCreateImageKHR"); di = (void *)eglGetProcAddress("eglDestroyImageKHR"); tgt = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
		glGetIntegerv(GL_CURRENT_PROGRAM, (GLint *)&pr);
	}
	EGLImageKHR im = ci(dp, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, gncb(ab), ia);
	if (im == EGL_NO_IMAGE_KHR) return -1;
	glGenTextures(1, &tx); glBindTexture(GL_TEXTURE_EXTERNAL_OES, tx);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	tgt(GL_TEXTURE_EXTERNAL_OES, im); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int x = 0; x < 256; x++) {
		int m[3];
		for (int k = 0; k < 3; k++) { int h[256] = { 0 }, n = 0, i = 0; for (int y = 4; y < 252; y++) h[px[(y * 256 + x) * 4 + k]]++; while ((n += h[i]) < 124) i++; m[k] = i; }
		for (int y = 4; y < 252; y++) { unsigned char *q = px + (y * 256 + x) * 4; bad += abs(q[0] - m[0]) + abs(q[1] - m[1]) + abs(q[2] - m[2]) > 60; (*pts)++; }
	}
	glDeleteTextures(1, &tx); di(dp, im);
	return bad;
}

int main(int c, char **v)
{
	int sc = c > 4; long tot = 0, pts = 0; int pics = 0, badpics = 0;
	if (c < 3) return 2;
	void *bl = dlopen("libbinder_ndk.so", RTLD_NOW);
	void (*tp)(void) = bl ? (void (*)(void))dlsym(bl, "ABinderProcess_startThreadPool") : NULL;
	if (tp) tp();	/* the decoders ask this process for picture buffers */
	int loops = c > 3 ? atoi(v[3]) : 1, fd = open(v[2], O_RDONLY | O_CLOEXEC), w = 0, h = 0, tr = -1, looked = 0;
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) { printf("no file\n"); return 1; }
	AMediaExtractor *ex = AMediaExtractor_new();
	if (AMediaExtractor_setDataSourceFd(ex, fd, 0, st.st_size)) { printf("file not read\n"); return 1; }
	AMediaFormat *mf = NULL; const char *mime = "";
	for (size_t i = 0; i < AMediaExtractor_getTrackCount(ex); i++) {
		mf = AMediaExtractor_getTrackFormat(ex, i);
		AMediaFormat_getString(mf, AMEDIAFORMAT_KEY_MIME, &mime);
		if (!strncmp(mime, "video/", 6)) { tr = i; break; }
	}
	if (tr < 0) { printf("no video track\n"); return 1; }
	AMediaExtractor_selectTrack(ex, tr);
	AMediaFormat_getInt32(mf, AMEDIAFORMAT_KEY_WIDTH, &w); AMediaFormat_getInt32(mf, AMEDIAFORMAT_KEY_HEIGHT, &h);
	printf("%s %s %dx%d\n", v[1], mime, w, h);
	AImageReader *ir = NULL; ANativeWindow *nw = NULL;
	if (AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4, &ir) || AImageReader_getWindow(ir, &nw)) { printf("no reader\n"); return 1; }
	AMediaCodec *mc = AMediaCodec_createCodecByName(v[1]);
	if (!mc) { printf("DECODER NOT AVAILABLE\n"); return 1; }
	int r = AMediaCodec_configure(mc, mf, nw, NULL, 0);
	if (r || (r = AMediaCodec_start(mc))) { printf("start failed %d\n", r); return 1; }
	int in_done = 0, out = 0, seen = 0, idle = 0; unsigned fmt = 0, stride = 0;
	double t0 = now(), b0 = cpu_busy(), first = 0;
	int64_t base = 0, last = 0;
	while (idle < 300) {
		if (!in_done) {
			ssize_t i = AMediaCodec_dequeueInputBuffer(mc, 2000);
			if (i >= 0) {
				size_t cap; uint8_t *b = AMediaCodec_getInputBuffer(mc, i, &cap);
				ssize_t n = AMediaExtractor_readSampleData(ex, b, cap);
				if (n < 0 && --loops > 0) { base = last + 33333; AMediaExtractor_seekTo(ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC); n = AMediaExtractor_readSampleData(ex, b, cap); }
				if (n < 0) { AMediaCodec_queueInputBuffer(mc, i, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM); in_done = 1; }
				else { int64_t pt = base + AMediaExtractor_getSampleTime(ex); if (pt > last) last = pt; AMediaCodec_queueInputBuffer(mc, i, 0, n, pt, 0); AMediaExtractor_advance(ex); }
			}
		}
		AMediaCodecBufferInfo bi;
		ssize_t o = AMediaCodec_dequeueOutputBuffer(mc, &bi, 5000);
		if (o >= 0) {
			idle = 0;
			int show = bi.size > 0 || !(bi.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
			AMediaCodec_releaseOutputBuffer(mc, o, show);
			if (show) { if (!out++) first = now() - t0; }
			if (bi.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) break;
		} else if (o < -3) { printf("decoder error %zd\n", o); break; }
		else idle++;
		AImage *im = NULL;
		while (AImageReader_acquireNextImage(ir, &im) == 0 && im) {
			AHardwareBuffer *ab = NULL; seen++;
			if (AImage_getHardwareBuffer(im, &ab) == 0) {
				AHardwareBuffer_Desc d; AHardwareBuffer_describe(ab, &d); fmt = d.format; stride = d.stride;
				if (sc && seen % 7 == 3) { long b = scan(ab, &pts); if (b < 0) printf("picture refused\n"); else { tot += b; pics++; badpics += b > 0; } }
				if (!sc && seen == 10 && !looked) { looked = 1; printf("picture %ux%u stride %u format 0x%x usage 0x%llx\n", d.width, d.height, d.stride, d.format, (unsigned long long)d.usage); colours(ab); fflush(stdout); }
			}
			AImage_delete(im); im = NULL;
		}
	}
	double t = now() - t0, b = cpu_busy() - b0;
	printf("RESULT %s: %d pictures out, %d received, first after %.0f ms, %.2f s = %.0f a second, phone CPU %.2f s = %.1f ms per picture, format 0x%x stride %u\n",
	       v[1], out, seen, first * 1e3, t, out / t, b, out ? b * 1e3 / out : 0, fmt, stride);
	if (sc) printf("SCAN %d pictures, %d with wrong spots, %ld of %ld points wrong (%.3f %%)\n", pics, badpics, tot, pts, pts ? 100.0 * tot / pts : 0);
	AMediaCodec_stop(mc); AMediaCodec_delete(mc);
	return out && seen ? 0 : 1;
}
