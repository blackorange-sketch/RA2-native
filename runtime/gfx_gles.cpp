// EGL/GLES3 presentation (Android only): one context, owned by the platform thread.
#ifdef __ANDROID__
#include "gfx.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/looper.h>
#include <android/native_window.h>

#include <algorithm>
#include <cmath>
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
std::vector<uint16_t> pic565;   // the game's picture as it is (RGB565): converted by the GPU, half the upload
bool is565 = false, tex565 = false;
int ovW = 0, ovH = 0, texW = 0, texH = 0;
bool ovDirty = false;
int vpX = 0, vpY = 0, vpW = 0, vpH = 0;
GLuint prog = 0, tex = 0, rprog = 0;
GLint rColor = -1;
std::vector<Rect> lastHud;
ALooper* looper = nullptr;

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
GLint uTs[3] = {-1, -1, -1}, uOs[3] = {-1, -1, -1}, uSr[3] = {-1, -1, -1};
std::vector<Piece> pieces;   // (under mu)
bool piecesDirty = false;
const char* kVs = "#version 300 es\nuniform vec4 sr;\nout vec2 uv;\nvoid main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = sr.xy + vec2(p.x, 1.0 - p.y) * sr.zw; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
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

// 3 FSR 1 (AMD FidelityFX Super Resolution): EASU, edge-adaptive upscaling (12 taps, Lanczos-like kernel shaped along the
//   local edge, clamped to the 2x2 neighbourhood), into an output-sized texture; then RCAS sharpening onto the screen.
//   Written from the algorithm of AMD's ffx_fsr1.h (MIT).
const char* kEasu =
	"#version 300 es\nprecision highp float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec2 ts, os;\nout vec4 o;\n"
	"ivec2 fp; ivec2 lim;\n"
	"vec3 T(int x, int y){ return texelFetch(t, clamp(fp + ivec2(x, y), ivec2(0), lim), 0).rgb; }\n"
	"float L(vec3 c){ return c.g + 0.5 * (c.r + c.b); }\n"
	"void setf(inout vec2 dir, inout float len, float w, float a, float b, float c, float d, float e){\n"
	" float lx = max(abs(d - c), abs(c - b)); float dx = d - b; dir.x += dx * w; lx = clamp(abs(dx) / max(lx, 1e-8), 0.0, 1.0); len += lx * lx * w;\n"
	" float ly = max(abs(e - c), abs(c - a)); float dy = e - a; dir.y += dy * w; ly = clamp(abs(dy) / max(ly, 1e-8), 0.0, 1.0); len += ly * ly * w; }\n"
	"void tap(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c){\n"
	" vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2; float d2 = min(dot(v, v), clp);\n"
	" float wB = 0.4 * d2 - 1.0; float wA = lob * d2 - 1.0; wB *= wB; wA *= wA; wB = 1.5625 * wB - 0.5625; float w = wB * wA; ac += c * w; aw += w; }\n"
	"void main(){\n"
	" vec2 pp = uv * ts - 0.5; vec2 f = floor(pp); pp -= f; fp = ivec2(f); lim = ivec2(ts) - 1;\n"
	" vec3 b = T(0,-1), c = T(1,-1), e = T(-1,0), F = T(0,0), g = T(1,0), h = T(2,0), i = T(-1,1), j = T(0,1), k = T(1,1), l = T(2,1), n = T(0,2), O = T(1,2);\n"
	" float bL = L(b), cL = L(c), eL = L(e), fL = L(F), gL = L(g), hL = L(h), iL = L(i), jL = L(j), kL = L(k), lL = L(l), nL = L(n), oL = L(O);\n"
	" vec2 dir = vec2(0.0); float len = 0.0;\n"
	" setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
	" setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
	" setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
	" setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
	" float dr = dot(dir, dir); bool zro = dr < 1.0 / 32768.0; dr = zro ? 1.0 : inversesqrt(dr); if (zro) dir.x = 1.0; dir *= dr;\n"
	" len *= 0.5; len *= len;\n"
	" float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
	" vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
	" float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len; float clp = 1.0 / lob;\n"
	" vec3 ac = vec3(0.0); float aw = 0.0;\n"
	" tap(ac, aw, vec2(0,-1) - pp, dir, len2, lob, clp, b); tap(ac, aw, vec2(1,-1) - pp, dir, len2, lob, clp, c);\n"
	" tap(ac, aw, vec2(-1,0) - pp, dir, len2, lob, clp, e); tap(ac, aw, vec2(0,0) - pp, dir, len2, lob, clp, F);\n"
	" tap(ac, aw, vec2(1,0) - pp, dir, len2, lob, clp, g); tap(ac, aw, vec2(2,0) - pp, dir, len2, lob, clp, h);\n"
	" tap(ac, aw, vec2(-1,1) - pp, dir, len2, lob, clp, i); tap(ac, aw, vec2(0,1) - pp, dir, len2, lob, clp, j);\n"
	" tap(ac, aw, vec2(1,1) - pp, dir, len2, lob, clp, k); tap(ac, aw, vec2(2,1) - pp, dir, len2, lob, clp, l);\n"
	" tap(ac, aw, vec2(0,2) - pp, dir, len2, lob, clp, n); tap(ac, aw, vec2(1,2) - pp, dir, len2, lob, clp, O);\n"
	" vec3 mn = min(min(F, g), min(j, k)), mx = max(max(F, g), max(j, k));\n"
	" o = vec4(clamp(ac / aw, mn, mx), 1.0); }\n";
// RCAS reads the EASU result (rendered with GL's bottom-up rows, hence the flip)
const char* kRcas =
	"#version 300 es\nprecision highp float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec2 ts, os;\nout vec4 o;\n"
	"void main(){ ivec2 p = ivec2(vec2(uv.x, 1.0 - uv.y) * os); ivec2 lim = ivec2(os) - 1;\n"
	" vec3 e = texelFetch(t, p, 0).rgb;\n"
	" vec3 b = texelFetch(t, clamp(p + ivec2(0, 1), ivec2(0), lim), 0).rgb, h = texelFetch(t, clamp(p - ivec2(0, 1), ivec2(0), lim), 0).rgb;\n"
	" vec3 d = texelFetch(t, clamp(p - ivec2(1, 0), ivec2(0), lim), 0).rgb, f = texelFetch(t, clamp(p + ivec2(1, 0), ivec2(0), lim), 0).rgb;\n"
	" vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
	" vec3 hitMin = mn4 / (4.0 * max(mx4, vec3(1e-5))); vec3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, vec3(-1e-5));\n"
	" vec3 lr = max(-hitMin, hitMax); float lobe = max(-0.1875, min(max(lr.r, max(lr.g, lr.b)), 0.0)) * 0.87;\n"
	" o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0); }\n";
GLuint easuProg = 0, rcasProg = 0, fbo = 0, fboTex = 0;
GLint eTs = -1, eOs = -1, rOs = -1, eSr = -1, rSr = -1;
int fboW = 0, fboH = 0;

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
		uSr[i] = glGetUniformLocation(fprog[i], "sr");
	}
	prog = fprog[0];
	auto link = [&](const char* src, const char* what) {
		GLuint f = compile(GL_FRAGMENT_SHADER, src), p = glCreateProgram();
		glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
		GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
		if (!ok) { char b[512] = {}; glGetProgramInfoLog(p, sizeof b, nullptr, b); rt::log("GL: %s did not link: %s", what, b); glDeleteProgram(p); return (GLuint)0; }
		return p;
	};
	easuProg = link(kEasu, "FSR EASU");
	rcasProg = link(kRcas, "FSR RCAS");
	if (easuProg) { eTs = glGetUniformLocation(easuProg, "ts"); eOs = glGetUniformLocation(easuProg, "os"); eSr = glGetUniformLocation(easuProg, "sr"); }
	if (rcasProg) { rOs = glGetUniformLocation(rcasProg, "os"); rSr = glGetUniformLocation(rcasProg, "sr"); }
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
void setFilter(int f) { filterMode = f < 0 || f > 3 ? 1 : f; }
int width() { return surfW; }
int height() { return surfH; }

void postOverlay(const uint32_t* rgba, int w, int h)
{
	std::lock_guard<std::mutex> l(mu);
	overlay.assign(rgba, rgba + (size_t)w * h);
	is565 = false;
	ovW = w; ovH = h; ovDirty = true;
	if (looper) ALooper_wake(looper);
}
void postPicture565(const uint16_t* px, int w, int h, int pitch)
{
	std::lock_guard<std::mutex> l(mu);
	pic565.resize((size_t)w * h);
	if (pitch == w * 2) memcpy(pic565.data(), px, (size_t)w * h * 2);
	else for (int y = 0; y < h; y++) memcpy(&pic565[(size_t)y * w], (const uint8_t*)px + (size_t)y * pitch, (size_t)w * 2);
	is565 = true;
	ovW = w; ovH = h; ovDirty = true;
	if (looper) ALooper_wake(looper);
}
void setLooper(void* l) { looper = (ALooper*)l; }
bool pending() { std::lock_guard<std::mutex> l(mu); return ovDirty; }

bool picture(int& w, int& h) { std::lock_guard<std::mutex> l(mu); w = ovW; h = ovH; return ovW > 0; }
void setPieces(const std::vector<Piece>& p)
{
	std::lock_guard<std::mutex> l(mu);
	if (p.size() == pieces.size() && std::equal(p.begin(), p.end(), pieces.begin(), [](const Piece& a, const Piece& b) { return !memcmp(&a, &b, sizeof a); })) return;
	pieces = p; piecesDirty = true;
}
void setViewport(int x, int y, int w, int h) { std::lock_guard<std::mutex> l(mu); vpX = x; vpY = y; vpW = w; vpH = h; }

bool drawOverlayAndPresent(bool force, const std::vector<Rect>* hud)
{
	if (surf == EGL_NO_SURFACE) return false;
	int x, y, w, h;
	std::vector<Piece> pc;
	{
		std::lock_guard<std::mutex> l(mu);
		pc = pieces;
		bool hudChanged = hud ? !(hud->size() == lastHud.size() && std::equal(hud->begin(), hud->end(), lastHud.begin(), [](const Rect& a, const Rect& b) { return !memcmp(&a, &b, sizeof a); })) : !lastHud.empty();
		if (!ovDirty && !force && !hudChanged && !piecesDirty) return false;
		piecesDirty = false;
		if (hud) lastHud = *hud; else lastHud.clear();
		if (is565 ? pic565.empty() : overlay.empty()) return false;
		initGL();
		glBindTexture(GL_TEXTURE_2D, tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		if (ovDirty)
		{
			bool fresh = texW != ovW || texH != ovH || tex565 != is565;
			if (is565)
			{
				glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
				if (fresh) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, ovW, ovH, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pic565.data());
				else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ovW, ovH, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pic565.data());
				glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
			}
			else if (fresh) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ovW, ovH, 0, GL_RGBA, GL_UNSIGNED_BYTE, overlay.data());
			else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ovW, ovH, GL_RGBA, GL_UNSIGNED_BYTE, overlay.data());
			texW = ovW; texH = ovH; tex565 = is565;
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
	// each piece of the (zoomed) picture into its part of the viewport; GL viewports count from the bottom (ox, oy: the
	// viewport's corner in the target, vh: its height)
	auto forPieces = [&](int ox, int oy, int vh, auto&& draw) {
		static const Piece whole = {0, 0, 1, 1, 0, 0, 1, 1};
		const Piece* b = pc.empty() ? &whole : pc.data();
		size_t n = pc.empty() ? 1 : pc.size();
		for (size_t i = 0; i < n; i++)
		{
			const Piece& p = b[i];
			int x0 = (int)lroundf(p.dx * w), x1 = (int)lroundf((p.dx + p.dw) * w), y0 = (int)lroundf(p.dy * h), y1 = (int)lroundf((p.dy + p.dh) * h);
			if (x1 <= x0 || y1 <= y0 || p.sw <= 0 || p.sh <= 0) continue;
			glViewport(ox + x0, oy + vh - y1, x1 - x0, y1 - y0);
			draw(p, x1 - x0, y1 - y0);
		}
	};
	// FSR: EASU into an output-sized texture, then RCAS onto the screen
	bool fsr = filterMode == 3 && texW < surfW * 9 / 10 && easuProg && rcasProg;
	if (fsr)
	{
		if (!fbo || fboW != w || fboH != h)
		{
			if (!fbo) { glGenFramebuffers(1, &fbo); glGenTextures(1, &fboTex); }
			glBindTexture(GL_TEXTURE_2D, fboTex);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glBindFramebuffer(GL_FRAMEBUFFER, fbo);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fboTex, 0);
			if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { rt::log("GL: FSR framebuffer incomplete"); fsr = false; }
			fboW = w; fboH = h;
		}
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glUseProgram(easuProg);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glUniform1i(glGetUniformLocation(easuProg, "t"), 0);
		glUniform2f(eTs, (float)texW, (float)texH);
		forPieces(0, 0, h, [&](const Piece& p, int pw, int ph) { glUniform4f(eSr, p.sx, p.sy, p.sw, p.sh); glUniform2f(eOs, pw / p.sw, ph / p.sh); glDrawArrays(GL_TRIANGLES, 0, 3); });
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(x, surfH - y - h, w, h);
		glUseProgram(rcasProg);
		glBindTexture(GL_TEXTURE_2D, fboTex);
		glUniform1i(glGetUniformLocation(rcasProg, "t"), 0);
		glUniform4f(rSr, 0, 0, 1, 1);
		glUniform2f(rOs, (float)w, (float)h);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glBindTexture(GL_TEXTURE_2D, tex);
	}
	// the console (a screen-sized picture) is shown as it is; the game's picture through the chosen filter
	int fm = (texW >= surfW * 9 / 10) ? 0 : std::min(filterMode, 2);
	if (!fsr) {
	glUseProgram(fprog[fm]);
	glActiveTexture(GL_TEXTURE0);
	glUniform1i(glGetUniformLocation(fprog[fm], "t"), 0);
	glUniform2f(uTs[fm], (float)texW, (float)texH);
	glBindVertexArray(0);
	forPieces(x, surfH - y - h, h, [&](const Piece& p, int pw, int ph) { glUniform4f(uSr[fm], p.sx, p.sy, p.sw, p.sh); glUniform2f(uOs[fm], pw / p.sw, ph / p.sh); glDrawArrays(GL_TRIANGLES, 0, 3); });
	}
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
