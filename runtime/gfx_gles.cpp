// EGL/GLES3 presentation (Android only): one context, owned by the platform thread.
#ifdef __ANDROID__
#include "gfx.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "rt.h"

namespace gfx
{
namespace
{
std::mutex mu;                       // the posted picture and the viewport
EGLDisplay dpy = EGL_NO_DISPLAY;
EGLConfig cfg = nullptr;
EGLContext ctx = EGL_NO_CONTEXT;
EGLSurface surf = EGL_NO_SURFACE;
int surfW = 0, surfH = 0;
std::vector<uint32_t> overlay;
int ovW = 0, ovH = 0, texW = 0, texH = 0;
bool ovDirty = false;
int vpX = 0, vpY = 0, vpW = 0, vpH = 0;
GLuint prog = 0, tex = 0, rprog = 0;
GLint rColor = -1;
std::vector<Rect> lastHud;

void egl(const char* what)
{
	EGLint e = eglGetError();
	if (e != EGL_SUCCESS) rt::log("EGL: %s failed (0x%x)", what, e);
}

GLuint compile(GLenum type, const char* src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, nullptr);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char buf[512]; glGetShaderInfoLog(s, sizeof buf, nullptr, buf); rt::log("GL shader error: %s", buf); }
	return s;
}

// Upscaling filters (the game's picture is about half the screen's size):
//   0 smooth: bilinear;   1 sharp: "sharp bilinear" (integer prescale, then bilinear only across pixel borders);
//   2 HQ: Catmull-Rom bicubic (9 bilinear taps) - sharper than bilinear without the blockiness of nearest
int filterMode = 1;
GLuint fprog[3] = {}, curProg = 0;
GLint uTs[3] = {-1, -1, -1}, uOs[3] = {-1, -1, -1};
const char* kVs = "#version 300 es\nout vec2 uv;\nvoid main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = vec2(p.x, 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
const char* kFs[3] = {
	"#version 300 es\nprecision highp float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec2 ts, os;\nout vec4 o;\n"
	"void main(){ o = vec4(texture(t, uv).rgb, 1.0); }\n",
	"#version 300 es\nprecision highp float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec2 ts, os;\nout vec4 o;\n"
	"void main(){ vec2 texel = uv * ts; vec2 scale = max(floor(os / ts), vec2(1.0)); vec2 fl = floor(texel); vec2 s = fract(texel);\n"
	" vec2 range = 0.5 - 0.5 / scale; vec2 cd = s - 0.5; vec2 f = (cd - clamp(cd, -range, range)) * scale + 0.5;\n"
	" o = vec4(texture(t, (fl + f) / ts).rgb, 1.0); }\n",
	"#version 300 es\nprecision highp float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec2 ts, os;\nout vec4 o;\n"
	"void main(){ vec2 sp = uv * ts; vec2 p1 = floor(sp - 0.5) + 0.5; vec2 f = sp - p1;\n"
	" vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)); vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f); vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)); vec2 w3 = f * f * (-0.5 + 0.5 * f);\n"
	" vec2 w12 = w1 + w2; vec2 p12 = (p1 + w2 / w12) / ts; vec2 p0 = (p1 - 1.0) / ts; vec2 p3 = (p1 + 2.0) / ts;\n"
	" vec3 c = texture(t, vec2(p0.x, p0.y)).rgb * w0.x * w0.y + texture(t, vec2(p12.x, p0.y)).rgb * w12.x * w0.y + texture(t, vec2(p3.x, p0.y)).rgb * w3.x * w0.y\n"
	"  + texture(t, vec2(p0.x, p12.y)).rgb * w0.x * w12.y + texture(t, vec2(p12.x, p12.y)).rgb * w12.x * w12.y + texture(t, vec2(p3.x, p12.y)).rgb * w3.x * w12.y\n"
	"  + texture(t, vec2(p0.x, p3.y)).rgb * w0.x * w3.y + texture(t, vec2(p12.x, p3.y)).rgb * w12.x * w3.y + texture(t, vec2(p3.x, p3.y)).rgb * w3.x * w3.y;\n"
	" o = vec4(clamp(c, 0.0, 1.0), 1.0); }\n"};

void initGL()
{
	if (prog) return;
	GLuint v = compile(GL_VERTEX_SHADER, kVs);
	for (int i = 0; i < 3; i++)
	{
		GLuint f = compile(GL_FRAGMENT_SHADER, kFs[i]);
		fprog[i] = glCreateProgram();
		glAttachShader(fprog[i], v);
		glAttachShader(fprog[i], f);
		glLinkProgram(fprog[i]);
		GLint ok = 0;
		glGetProgramiv(fprog[i], GL_LINK_STATUS, &ok);
		if (!ok) { char b[512] = {}; glGetProgramInfoLog(fprog[i], sizeof b, nullptr, b); rt::log("GL: filter %d did not link: %s", i, b); glDeleteProgram(fprog[i]); fprog[i] = i ? fprog[0] : 0; }
		uTs[i] = glGetUniformLocation(fprog[i], "ts");
		uOs[i] = glGetUniformLocation(fprog[i], "os");
	}
	prog = fprog[0];
	const char* rfs = "#version 300 es\nprecision mediump float;\nuniform vec4 c;\nout vec4 o;\nvoid main(){ o = c; }\n";
	GLuint rf = compile(GL_FRAGMENT_SHADER, rfs);
	rprog = glCreateProgram();
	glAttachShader(rprog, v);
	glAttachShader(rprog, rf);
	glLinkProgram(rprog);
	rColor = glGetUniformLocation(rprog, "c");
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
}   // namespace

void setWindow(void* w)
{
	if (!w)
	{
		if (surf != EGL_NO_SURFACE)
		{
			eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			eglDestroySurface(dpy, surf);
			surf = EGL_NO_SURFACE;
		}
		return;
	}
	if (dpy == EGL_NO_DISPLAY)
	{
		dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
		eglInitialize(dpy, nullptr, nullptr);
		const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
		EGLint n = 0;
		eglChooseConfig(dpy, ca, &cfg, 1, &n);
		const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
		ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
		egl("eglCreateContext");
	}
	surf = eglCreateWindowSurface(dpy, cfg, (ANativeWindow*)w, nullptr);
	egl("eglCreateWindowSurface");
	if (surf == EGL_NO_SURFACE) return;
	if (!eglMakeCurrent(dpy, surf, surf, ctx)) { egl("eglMakeCurrent"); return; }
	eglQuerySurface(dpy, surf, EGL_WIDTH, &surfW);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &surfH);
	eglSwapInterval(dpy, 1);
	{ std::lock_guard<std::mutex> l(mu); ovDirty = true; texW = texH = 0; }
#if __has_include("build_id.h")
#include "build_id.h"
	rt::log("build %.8s %s", RA2_BUILD_ID, RA2_VERSION);
#endif
	rt::log("EGL: surface %dx%d, GL %s / %s", surfW, surfH, (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));
}

bool ready() { return surf != EGL_NO_SURFACE; }
void setFilter(int f) { filterMode = f < 0 || f > 2 ? 1 : f; }
int width() { return surfW; }
int height() { return surfH; }

void postOverlay(const uint32_t* rgba, int w, int h)
{
	std::lock_guard<std::mutex> l(mu);
	overlay.assign(rgba, rgba + (size_t)w * h);
	ovW = w; ovH = h; ovDirty = true;
}

bool picture(int& w, int& h) { std::lock_guard<std::mutex> l(mu); w = ovW; h = ovH; return ovW > 0; }
void setViewport(int x, int y, int w, int h) { std::lock_guard<std::mutex> l(mu); vpX = x; vpY = y; vpW = w; vpH = h; }

bool drawOverlayAndPresent(bool force, const std::vector<Rect>* hud)
{
	if (surf == EGL_NO_SURFACE) return false;
	int x, y, w, h;
	{
		std::lock_guard<std::mutex> l(mu);
		bool hudChanged = hud ? !(hud->size() == lastHud.size() && std::equal(hud->begin(), hud->end(), lastHud.begin(), [](const Rect& a, const Rect& b) { return !memcmp(&a, &b, sizeof a); })) : !lastHud.empty();
		if (!ovDirty && !force && !hudChanged) return false;
		if (hud) lastHud = *hud; else lastHud.clear();
		if (overlay.empty()) return false;
		initGL();
		glBindTexture(GL_TEXTURE_2D, tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		if (ovDirty)
		{
			if (texW != ovW || texH != ovH) { glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ovW, ovH, 0, GL_RGBA, GL_UNSIGNED_BYTE, overlay.data()); texW = ovW; texH = ovH; }
			else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ovW, ovH, GL_RGBA, GL_UNSIGNED_BYTE, overlay.data());
			ovDirty = false;
		}
		x = vpX; y = vpY; w = vpW; h = vpH;
	}
	if (w <= 0 || h <= 0) { x = 0; y = 0; w = surfW; h = surfH; }
	glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
	glViewport(0, 0, surfW, surfH);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glViewport(x, surfH - y - h, w, h);   // GL's origin is the bottom-left corner
	// the console (a screen-sized picture) is shown as it is; the game's picture through the chosen filter
	int fm = (texW >= surfW * 9 / 10) ? 0 : filterMode;
	glUseProgram(fprog[fm]);
	glActiveTexture(GL_TEXTURE0);
	glUniform1i(glGetUniformLocation(fprog[fm], "t"), 0);
	glUniform2f(uTs[fm], (float)texW, (float)texH);
	glUniform2f(uOs[fm], (float)w, (float)h);
	glBindVertexArray(0);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	if (!lastHud.empty())
	{
		// the buttons: one full-viewport triangle per rectangle, blended (translucent fills)
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glUseProgram(rprog);
		for (const Rect& r : lastHud)
		{
			if (r.w <= 0 || r.h <= 0) continue;
			glViewport(r.x, surfH - r.y - r.h, r.w, r.h);
			glUniform4f(rColor, r.r, r.g, r.b, r.a);
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}
		glDisable(GL_BLEND);
	}
	eglSwapBuffers(dpy, surf);
	return true;
}
}   // namespace gfx
#endif
