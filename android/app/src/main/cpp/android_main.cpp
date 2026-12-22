// Android shell for RA2 Native: NativeActivity glue, storage permission, finding the game folder (gamemd.exe with
// its MIX files), the on-screen log console, and showing the game's picture letterboxed with touch input.
#include <android/log.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <dirent.h>
#include <jni.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "font8x16.h"
#include "game_build.h"
#include "gfx.h"
#include "hud.h"
#include "input.h"
#include "launch.h"
#include "shellwide.h"

namespace
{
std::mutex lineMu;
std::deque<std::string> lines;
std::atomic<bool> dirty{true}, started{false}, fatal{false};
ANativeWindow* window = nullptr;
android_app* gApp = nullptr;

void pushLine(const std::string& s)
{
	std::lock_guard<std::mutex> l(lineMu);
	lines.push_back(s);
	while (lines.size() > 400) lines.pop_front();
	dirty = true;
}

void logSink(const char* s)
{
	__android_log_print(ANDROID_LOG_INFO, "RA2", "%s", s);
	if (!strncmp(s, "FATAL", 5)) fatal = true;
	pushLine(s);
}

bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }
std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// gamemd.exe directly inside dir (case-insensitive); empty if none
std::string gameIn(const std::string& dir)
{
	if (DIR* d = opendir(dir.c_str()))
	{
		while (auto* e = readdir(d))
			if (lower(e->d_name) == gb::kExe) { std::string r = dir + "/" + e->d_name; closedir(d); return r; }
		closedir(d);
	}
	return "";
}

// Looks for gamemd.exe up to three folder levels below /sdcard.
std::string findGame()
{
	std::vector<std::pair<std::string, int>> q = {{"/sdcard", 0}};
	for (size_t i = 0; i < q.size() && i < 30000; i++)
	{
		DIR* d = opendir(q[i].first.c_str());
		if (!d) continue;
		while (auto* e = readdir(d))
		{
			std::string n = e->d_name;
			if (n == "." || n == "..") continue;
			std::string full = q[i].first + "/" + n;
			if (lower(n) == gb::kExe) { closedir(d); return full; }
			if (e->d_type == DT_DIR && q[i].second < 3 && lower(n) != "android" && n[0] != '.') q.push_back({full, q[i].second + 1});
		}
		closedir(d);
	}
	return "";
}

// ---- in-app folder picker (NativeActivity has no Java side for the system picker's result)
struct PickEntry { std::string label, path; int kind; };   // kind: 0 folder, 1 up, 2 use this folder
bool picking = false;
std::string pickDir = "/sdcard", savedFile;
std::vector<PickEntry> pickEntries;
int pickScroll = 0, pickCh = 32;

void rebuildPick()
{
	pickEntries.clear();
	pickScroll = 0;
	if (!gameIn(pickDir).empty()) pickEntries.push_back({"[ USE THIS FOLDER ]", pickDir, 2});
	if (pickDir != "/" && pickDir != "/sdcard") pickEntries.push_back({"[ .. up ]", pickDir.substr(0, pickDir.rfind('/')), 1});
	std::vector<std::string> names;
	if (DIR* d = opendir(pickDir.c_str()))
	{
		while (auto* e = readdir(d))
		{
			std::string n = e->d_name;
			if (n[0] == '.') continue;
			struct stat st;
			if (stat((pickDir + "/" + n).c_str(), &st) == 0 && S_ISDIR(st.st_mode)) names.push_back(n);
		}
		closedir(d);
	}
	std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return lower(a) < lower(b); });
	for (auto& n : names) pickEntries.push_back({n + "/", pickDir + "/" + n, 0});
	dirty = true;
}

void startPicking()
{
	picking = true;
	if (!exists(pickDir)) pickDir = "/sdcard";
	rebuildPick();
}

// ---- language packs: <game folder>/Languages/<name>/ with the files that replace the original ones (language.mix,
// langmd.mix, audio...). Chosen at every start (the last choice preselected, taken after a few seconds).
bool choosingLang = false;   // the start screen: language, resolution, picture filter (taken after a few seconds)
bool setupTouched = false;   // a tap on the start screen stops its countdown
std::string pendingGame, langFile, settingsFile;
int resSel = 1, filterSel = 1;
const char* const kResNames[] = {"600 lines (largest units)", "720 lines", "768 lines", "900 lines", "half the screen (x2, crispest)"};
const int kResLines[] = {600, 720, 768, 900, 0};
const char* const kFilterNames[] = {"smooth (bilinear)", "sharp", "HQ (bicubic)", "FSR (AMD FidelityFX)"};
enum { ROW_LANG, ROW_RES, ROW_FILTER, ROW_START };
std::vector<int> setupRows;
std::vector<std::string> langs;   // [0] = the original
int langSel = 0;
int64_t langUntil = 0;
int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::string langRoot(const std::string& gameDir)
{
	if (DIR* d = opendir(gameDir.c_str()))
	{
		while (auto* e = readdir(d))
			if (lower(e->d_name) == "languages") { std::string r = gameDir + "/" + e->d_name; closedir(d); return r; }
		closedir(d);
	}
	return "";
}

// ---- JNI: soft keyboard (MainActivity's invisible EditText) and the storage permission
void jniChar(JNIEnv*, jclass, jint cu) { input::onChar((unsigned)cu); }
void jniKey(JNIEnv*, jclass, jint k, jboolean down) { input::onKey(down, k, 0); }

void registerNatives(android_app* app)
{
	JNIEnv* env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	jclass cls = env->GetObjectClass(app->activity->clazz);
	static const JNINativeMethod m[] = {{"nativeChar", "(I)V", (void*)jniChar}, {"nativeKey", "(IZ)V", (void*)jniKey}};
	// (Ra2Activity inherits the native methods from MainActivity: register them where they are declared)
	if (env->RegisterNatives(cls, m, 2) != 0)
	{
		env->ExceptionClear();
		jclass sup = env->GetSuperclass(cls);
		if (!sup || env->RegisterNatives(sup, m, 2) != 0) { env->ExceptionClear(); rt::log("keyboard: RegisterNatives failed"); }
	}
	app->activity->vm->DetachCurrentThread();
}

// vibration (the launcher's switch: haptics.txt)
bool hapticsOn = true;
void buzz(android_app* app, int kind)
{
	if (!hapticsOn || kind <= 0) return;
	JNIEnv* env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	static jmethodID mid = nullptr;
	static bool looked = false;
	if (!looked)
	{
		looked = true;
		mid = env->GetMethodID(env->GetObjectClass(app->activity->clazz), "buzz", "(I)V");
		if (env->ExceptionCheck()) { env->ExceptionClear(); mid = nullptr; }
	}
	if (mid) env->CallVoidMethod(app->activity->clazz, mid, (jint)kind);
	if (env->ExceptionCheck()) env->ExceptionClear();
	app->activity->vm->DetachCurrentThread();
}

void toggleKeyboard(android_app* app)
{
	JNIEnv* env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	jclass cls = env->GetObjectClass(app->activity->clazz);
	jmethodID mid = env->GetMethodID(cls, "toggleKeyboard", "()V");
	if (mid) env->CallVoidMethod(app->activity->clazz, mid);
	if (env->ExceptionCheck()) { env->ExceptionClear(); rt::log("keyboard: toggle failed"); }
	app->activity->vm->DetachCurrentThread();
}

bool hasAllFilesAccess(android_app* app)
{
	if (android_get_device_api_level() < 30) return true;
	JNIEnv* env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	jclass cls = env->FindClass("android/os/Environment");
	jmethodID m = env->GetStaticMethodID(cls, "isExternalStorageManager", "()Z");
	bool ok = env->CallStaticBooleanMethod(cls, m);
	app->activity->vm->DetachCurrentThread();
	return ok;
}

void requestAllFilesAccess(android_app* app)
{
	JNIEnv* env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	jclass uriCls = env->FindClass("android/net/Uri");
	jmethodID parse = env->GetStaticMethodID(uriCls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
	jclass ctxCls = env->GetObjectClass(app->activity->clazz);
	jstring pkg = (jstring)env->CallObjectMethod(app->activity->clazz, env->GetMethodID(ctxCls, "getPackageName", "()Ljava/lang/String;"));
	const char* pc = env->GetStringUTFChars(pkg, nullptr);
	std::string pkgUri = std::string("package:") + pc;
	env->ReleaseStringUTFChars(pkg, pc);
	jobject uri = env->CallStaticObjectMethod(uriCls, parse, env->NewStringUTF(pkgUri.c_str()));
	jclass intentCls = env->FindClass("android/content/Intent");
	jmethodID ctor = env->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");
	jobject intent = env->NewObject(intentCls, ctor, env->NewStringUTF("android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION"), uri);
	env->CallVoidMethod(app->activity->clazz, env->GetMethodID(ctxCls, "startActivity", "(Landroid/content/Intent;)V"), intent);
	if (env->ExceptionCheck()) env->ExceptionClear();
	app->activity->vm->DetachCurrentThread();
}

// ---- the console (log lines, or the folder picker), painted on the CPU at screen size
void drawConsole()
{
	int W = gfx::width(), H = gfx::height();
	if (W <= 0 || H <= 0) return;
	static std::vector<uint32_t> px;
	px.assign((size_t)W * H, 0xff181410);   // (RGBA in memory: dark blue-grey)
	const int scale = picking || choosingLang ? 3 : (W >= 1600 ? 2 : 1), cw = 8 * scale, ch = 16 * scale;
	pickCh = ch;
	int cols = W / cw - 1, rows = H / ch - 2;
	auto text = [&](int row, const std::string& s, uint32_t color) {
		for (int i = 0; i < (int)s.size() && i < cols; i++)
		{
			unsigned char c = s[i];
			if (c < 32 || c > 126) c = '?';
			for (int gy = 0; gy < 16; gy++)
				for (int gx = 0; gx < 8; gx++)
					if (kFont8x16[c - 32][gy] >> (7 - gx) & 1)
						for (int sy = 0; sy < scale; sy++)
							for (int sx = 0; sx < scale; sx++)
							{
								int X = (i + 1) * cw + gx * scale + sx, Y = (row + 1) * ch + gy * scale + sy;
								if (X < W && Y < H) px[(size_t)Y * W + X] = color;
							}
		}
	};
	if (choosingLang)
	{
		int left = (int)std::max<int64_t>(0, (langUntil - nowMs() + 999) / 1000);
		text(0, setupTouched ? std::string(gb::kTitle) + " - tap a line to change it" : std::string(gb::kTitle) + " - starting in " + std::to_string(left) + " s (tap a line to change it)", 0xffffd47f);
		for (int i = 0; i < (int)setupRows.size(); i++)
		{
			std::string t;
			switch (setupRows[i])
			{
			case ROW_LANG: t = "Language:   " + langs[langSel]; break;
			case ROW_RES: t = "Resolution: " + std::string(kResNames[resSel]); break;
			case ROW_FILTER: t = "Picture:    " + std::string(kFilterNames[filterSel]); break;
			default: t = "[ START ]"; break;
			}
			text(i + 2, t, setupRows[i] == ROW_START ? 0xff80ff80 : 0xffd8d8d8);
		}
	}
	else if (picking)
	{
		text(0, std::string("Game folder (with ") + gb::kExe + "): " + pickDir, 0xffffd47f);
		for (int r = 0; r < rows - 1; r++)
		{
			int i = pickScroll + r;
			if (i >= (int)pickEntries.size()) break;
			text(r + 1, pickEntries[i].label, pickEntries[i].kind == 0 ? 0xffd8d8d8 : 0xff80ff80);
		}
	}
	else
	{
		text(0, std::string(gb::kTitle) + " - tap here to choose the game folder", 0xffffd47f);
		std::lock_guard<std::mutex> l(lineMu);
		int n = (int)lines.size(), first = std::max(0, n - (rows - 1));
		for (int i = first; i < n; i++)
		{
			const std::string& s = lines[i];
			text(i - first + 1, s, s.rfind("FATAL", 0) == 0 ? 0xff6060ff : 0xffd8d8d8);
		}
	}
	gfx::postOverlay(px.data(), W, H);
}

// the picture fitted into the screen with its aspect kept; touches map through the same rectangle
void layout()
{
	int pw, ph, sw = gfx::width(), sh = gfx::height();
	if (!gfx::picture(pw, ph) || sw <= 0 || sh <= 0) return;
	int w = sw, h = sh;
	if ((int64_t)sw * ph > (int64_t)sh * pw) w = (int)((int64_t)sh * pw / ph); else h = (int)((int64_t)sw * ph / pw);
	int x = (sw - w) / 2, y = (sh - h) / 2;
	// in battles the picture stays out of the button columns at the sides
	int rl = 0, rr = 0;
	if (!rt::shellActive()) hud::reserves(sw, sh, rl, rr);
	if (x < rl || x + w > sw - rr)
	{
		int aw = sw - rl - rr;
		w = std::min(aw, (int)((int64_t)sh * pw / ph)); h = (int)((int64_t)w * ph / pw);
		x = rl + (aw - w) / 2; y = (sh - h) / 2;
	}
	gfx::setViewport(x, y, w, h);
	input::setScreen(sw, sh);
	input::setView(x, y, w, h, pw, ph);
}

void launchGame(const std::string& game);
void chooseLang(int);

// before starting: offer the language packs, if the game folder has any
void startGame(const std::string& game)
{
	std::string root = langRoot(game.substr(0, game.rfind('/')));
	langs = {"English (original)"};
	if (!root.empty())
		if (DIR* d = opendir(root.c_str()))
		{
			while (auto* e = readdir(d))
				if (e->d_name[0] != '.' && e->d_type == DT_DIR) langs.push_back(e->d_name);
			closedir(d);
		}
	std::sort(langs.begin() + 1, langs.end());
	std::string saved;
	if (FILE* f = fopen(langFile.c_str(), "r")) { char buf[256] = {}; if (fgets(buf, sizeof buf, f)) saved = buf; fclose(f); }
	langSel = 0;
	for (size_t i = 1; i < langs.size(); i++) if (langs[i] == saved) langSel = (int)i;
	if (FILE* f = fopen(settingsFile.c_str(), "r")) { if (fscanf(f, "res=%d filter=%d", &resSel, &filterSel) != 2) { resSel = 1; filterSel = 1; } fclose(f); }
	resSel = std::max(0, std::min(resSel, 4)); filterSel = std::max(0, std::min(filterSel, 3));
	setupRows.clear();
	if (langs.size() > 1) setupRows.push_back(ROW_LANG);
	setupRows.push_back(ROW_RES); setupRows.push_back(ROW_FILTER); setupRows.push_back(ROW_START);
	pendingGame = game;
	// started from the app's launcher (it wrote the choices): no start screen
	std::string tag = gb::kExe; tag = tag.substr(0, tag.find('.'));
	std::string flag = langFile.substr(0, langFile.rfind('/')) + "/autostart_" + tag;
	if (exists(flag)) { unlink(flag.c_str()); chooseLang(0); return; }
	choosingLang = true;
	setupTouched = false;
	langUntil = nowMs() + 5000;
	dirty = true;
}

void chooseLang(int)
{
	choosingLang = false;
	if (FILE* f = fopen(langFile.c_str(), "w")) { fputs(langSel ? langs[langSel].c_str() : "", f); fclose(f); }
	if (FILE* f = fopen(settingsFile.c_str(), "w")) { fprintf(f, "res=%d filter=%d\n", resSel, filterSel); fclose(f); }
	if (langSel) rt::config.langDir = langRoot(pendingGame.substr(0, pendingGame.rfind('/'))) + "/" + langs[langSel];
	gfx::setFilter(filterSel);
	rt::log("language: %s, resolution: %s, filter: %s", langs[langSel].c_str(), kResNames[resSel], kFilterNames[filterSel]);
	dirty = true;
	launchGame(pendingGame);
}

// The game's resolution in RA2MD.INI: left at the original 640x480 (or missing), it becomes a mode shaped like the
// phone's screen, 600 pixels high (the battlefield fills the screen; menus stay 800x600).
bool wideMenu = true;   // menus over the whole width of the screen
void fitResolution(const std::string& dir)
{
	int sw = gfx::width(), sh = gfx::height();
	if (sw <= 0 || sh <= 0) return;
	if (sw < sh) std::swap(sw, sh);
	// shaped like the screen between the button columns; the chosen number of lines (at least 600: the menus are 800x600)
	input::setScreen(sw, sh);
	int rl = 0, rr = 0;
	hud::reserves(sw, sh, rl, rr);
	int aw = std::max(sw / 2, sw - rl - rr);
	uint32_t h = kResLines[resSel] ? (uint32_t)kResLines[resSel] : (uint32_t)std::max(600, sh / 2);
	uint32_t w = (uint32_t)((int64_t)h * aw / sh) & ~7u;
	if (!kResLines[resSel] && sh / 2 >= 600) w = (uint32_t)(aw / 2) & ~7u;
	if (w < 800) w = 800;
	rt::config.wideW = w; rt::config.wideH = h;
	// the menus are drawn at 800x600 and rebuilt at the shape of the whole screen (the launcher's switch: widemenu.txt)
	shellwide::setWidth(wideMenu ? std::min(1600, (int)((int64_t)600 * sw / sh) & ~1) : 0);
	std::string path;
	if (DIR* d = opendir(dir.c_str()))
	{
		while (auto* e = readdir(d)) if (lower(e->d_name) == gb::kIni) path = dir + "/" + e->d_name;
		closedir(d);
	}
	if (path.empty()) { std::string up = gb::kIni; for (auto& ch : up) ch = (char)toupper((unsigned char)ch); path = dir + "/" + up; }
	std::vector<std::string> ls;
	if (FILE* f = fopen(path.c_str(), "r")) { char buf[2048]; while (fgets(buf, sizeof buf, f)) ls.push_back(buf); fclose(f); }
	int sec = -1, kw = -1, kh = -1;
	std::string cur;
	for (int i = 0; i < (int)ls.size(); i++)
	{
		std::string t = lower(ls[i]);
		while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
		if (!t.empty() && t[0] == '[') { cur = t; if (t == "[video]") sec = i; continue; }
		if (cur != "[video]") continue;
		if (t.rfind("screenwidth=", 0) == 0) kw = i;
		if (t.rfind("screenheight=", 0) == 0) kh = i;
	}
	auto val = [&](int i) { return i < 0 ? 0 : atoi(ls[i].substr(ls[i].find('=') + 1).c_str()); };
	int ow = val(kw), oh = val(kh);
	// (always: the Options list cannot offer this mode, and 4:3 sizes leave black bars; RA2_KEEPRES in the game folder keeps the INI)
	if (ow == (int)w && oh == (int)h) return;
	if (exists(dir + "/RA2_KEEPRES")) return;
	std::string W = "ScreenWidth=" + std::to_string(w) + "\r\n", H = "ScreenHeight=" + std::to_string(h) + "\r\n";
	if (sec < 0) { ls.push_back("\r\n[Video]\r\n"); ls.push_back(W); ls.push_back(H); }
	else
	{
		if (kw >= 0) ls[kw] = W; else ls.insert(ls.begin() + sec + 1, W);
		if (kh >= 0) ls[kh + (kw < 0 && kh > sec ? 1 : 0)] = H; else ls.insert(ls.begin() + sec + 1, H);
	}
	if (FILE* f = fopen(path.c_str(), "w")) { for (auto& l : ls) fputs(l.c_str(), f); fclose(f); }
	rt::log("resolution: %ux%u (screen %dx%d)", w, h, sw, sh);
}

void launchGame(const std::string& game)
{
	rt::config.gameRoot = game.substr(0, game.rfind('/'));
	fitResolution(rt::config.gameRoot);
	pushLine("game: " + game);
	started = true;
	rt::spawnHostThread([game] {
		int code = rt::launch(game);
		rt::log("game exited with code %d", code);
		_exit(0);
	}, 256u << 20);
}

bool gameShown() { return started && !fatal && !picking && !choosingLang; }

float downY = 0, lastY = 0;
bool dragged = false;
int fingers = 0;
int64_t threeAt = 0;

std::atomic<bool> touchSeen{false};
int32_t onInput(android_app*, AInputEvent* ev)
{
	touchSeen = true;
	if (gameShown())
	{
		int32_t src = AInputEvent_getSource(ev);
		if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_KEY)
		{
			int k = AKeyEvent_getKeyCode(ev), a = AKeyEvent_getAction(ev);
			if (k == AKEYCODE_VOLUME_UP || k == AKEYCODE_VOLUME_DOWN || k == AKEYCODE_VOLUME_MUTE) return 0;
			if (k == AKEYCODE_BACK && (src & AINPUT_SOURCE_MOUSE) == AINPUT_SOURCE_MOUSE) return 1;   // a mouse's right button
			// BACK = Esc (skips videos, opens the in-game menu)
			if (a == AKEY_EVENT_ACTION_DOWN || a == AKEY_EVENT_ACTION_UP) input::onKey(a == AKEY_EVENT_ACTION_DOWN, k, AKeyEvent_getMetaState(ev));
			return 1;
		}
		if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION)
		{
			int32_t raw = AMotionEvent_getAction(ev);
			int act = raw & AMOTION_EVENT_ACTION_MASK, idx = (raw & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
			if ((src & AINPUT_SOURCE_MOUSE) == AINPUT_SOURCE_MOUSE || AMotionEvent_getToolType(ev, 0) == AMOTION_EVENT_TOOL_TYPE_MOUSE)
			{
				input::onMouse(act, AMotionEvent_getX(ev, 0), AMotionEvent_getY(ev, 0), AMotionEvent_getButtonState(ev), AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_VSCROLL, 0));
				return 1;
			}
			if (act == AMOTION_EVENT_ACTION_HOVER_MOVE || act == AMOTION_EVENT_ACTION_HOVER_ENTER || act == AMOTION_EVENT_ACTION_HOVER_EXIT || act == AMOTION_EVENT_ACTION_SCROLL) return 1;
			int n = (int)std::min<size_t>(AMotionEvent_getPointerCount(ev), 5);
			// three fingers at once: the soft keyboard (names, chat)
			if (act == AMOTION_EVENT_ACTION_POINTER_DOWN && n == 3) toggleKeyboard(gApp);
			float xs[5], ys[5];
			for (int i = 0; i < n; i++) { xs[i] = AMotionEvent_getX(ev, i); ys[i] = AMotionEvent_getY(ev, i); }
			input::onTouch(act, idx, n, xs, ys);
			return 1;
		}
		return 0;
	}
	if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return 0;
	int act = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
	float y = AMotionEvent_getY(ev, 0);
	if (act == AMOTION_EVENT_ACTION_DOWN) { downY = lastY = y; dragged = false; }
	else if (act == AMOTION_EVENT_ACTION_MOVE && picking)
	{
		if (fabsf(y - downY) > pickCh / 2) dragged = true;
		int rowsMoved = (int)((lastY - y) / pickCh);
		if (rowsMoved != 0)
		{
			pickScroll = std::max(0, std::min(pickScroll + rowsMoved, std::max(0, (int)pickEntries.size() - 1)));
			lastY = y;
			dirty = true;
		}
	}
	else if (act == AMOTION_EVENT_ACTION_UP && !dragged && choosingLang)
	{
		int line = (int)(y / pickCh) - 3;   // text row 0 (the header) is drawn one line down; the rows start at text row 2
		setupTouched = true;
		dirty = true;
		if (line >= 0 && line < (int)setupRows.size())
			switch (setupRows[line])
			{
			case ROW_LANG: langSel = (langSel + 1) % (int)langs.size(); break;
			case ROW_RES: resSel = (resSel + 1) % 5; break;
			case ROW_FILTER: filterSel = (filterSel + 1) % 4; break;
			default: chooseLang(0); break;
			}
	}
	else if (act == AMOTION_EVENT_ACTION_UP && !dragged)
	{
		int line = (int)(y / pickCh) - 2;   // text row 0 (the header) is drawn one line down
		if (!picking) { if (line < 0) startPicking(); }
		else if (line >= 0)
		{
			int i = pickScroll + line;
			if (i < (int)pickEntries.size())
			{
				PickEntry e = pickEntries[i];
				if (e.kind == 2)
				{
					std::string game = gameIn(e.path);
					if (FILE* f = fopen(savedFile.c_str(), "w")) { fputs(game.c_str(), f); fclose(f); }
					picking = false;
					dirty = true;
					if (started) pushLine("Folder saved: " + game + " - restart the app to use it.");
					else startGame(game);
				}
				else { pickDir = e.path; rebuildPick(); }
			}
		}
		else rebuildPick();
	}
	return 1;
}

void onCmd(android_app* app, int32_t cmd)
{
	if (cmd == APP_CMD_INIT_WINDOW) { window = app->window; gfx::setWindow(window); dirty = true; }
	if (cmd == APP_CMD_TERM_WINDOW) { gfx::setWindow(nullptr); window = nullptr; }
	if (cmd == APP_CMD_PAUSE && started) rt::setBackground(true);
	if (cmd == APP_CMD_RESUME) rt::setBackground(false);
}
}

void android_main(android_app* app)
{
	gApp = app;
	registerNatives(app);
	app->onAppCmd = onCmd;
	app->onInputEvent = onInput;
	ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);
	gfx::setLooper(ALooper_forThread());
	std::string data = app->activity->internalDataPath ? app->activity->internalDataPath : "/data/local/tmp";
	// (per game: both share the app's data folder)
	std::string tag = gb::kExe;
	tag = tag.substr(0, tag.find('.'));
	savedFile = data + "/gamepath_" + tag + ".txt";
	langFile = data + "/language_" + tag + ".txt";
	settingsFile = data + "/settings_" + tag + ".txt";
	rt::logHook = logSink;
	rt::config.dataRoot = data;
	// the log file can be switched off in the launcher (logging.txt = 0); the on-screen console keeps working
	std::string logPath = std::string("/sdcard/ra2_native") + (strcmp(gb::kExe, "game.exe") == 0 ? "_ra2" : "") + ".log";
	bool logOn = true;
	if (FILE* f = fopen((data + "/logging.txt").c_str(), "r")) { logOn = fgetc(f) != '0'; fclose(f); }
	if (FILE* f = fopen((data + "/widemenu.txt").c_str(), "r")) { wideMenu = fgetc(f) != '0'; fclose(f); }
	if (FILE* f = fopen((data + "/haptics.txt").c_str(), "r")) { hapticsOn = fgetc(f) != '0'; fclose(f); }
	unlink(logPath.c_str());
	rt::config.logFile = logOn ? logPath : "";
	bool asked = false;
	int tick = 0;

	while (!app->destroyRequested)
	{
		int ev;
		android_poll_source* src;
		// while the game runs the loop shows its pictures (the swap waits for the display); otherwise ~10 times a second
		// (the game's pictures wake the loop: gfx::setLooper; touches wake it too)
		int timeout = gameShown() ? 250 : 100;
		while (ALooper_pollOnce(timeout, nullptr, &ev, (void**)&src) >= 0)
		{
			if (src) src->process(app, src);
			timeout = 0;
		}
		if (!started && !choosingLang && window && !picking && tick % 10 == 0)
		{
			if (!hasAllFilesAccess(app))
			{
				if (!asked) { asked = true; pushLine("Grant 'All files access' to RA2 Native in Settings, then return here."); requestAllFilesAccess(app); }
			}
			else
			{
				std::string game;
				if (FILE* f = fopen(savedFile.c_str(), "r")) { char buf[1024] = {}; if (fgets(buf, sizeof buf, f)) game = buf; fclose(f); }
				if (game.empty() || !exists(game)) game = findGame();
				if (game.empty())
				{
					pushLine(std::string(gb::kExe) + " not found: copy the game folder (Red Alert 2 / Yuri's Revenge with its .mix files) to the phone and pick it.");
					startPicking();
				}
				else startGame(game);
			}
		}
		tick++;
		if (choosingLang && !setupTouched) { if (nowMs() >= langUntil) chooseLang(0); else if (tick % 5 == 0) dirty = true; }
		if (!window) continue;
		if (gameShown())
		{
			// draw only for a new picture, after touches (button highlights) or twice a second (the counter): the
			// counter then shows the pictures really shown
			static int64_t lastDraw = 0;
			int64_t since = nowMs() - lastDraw;
			bool touched = since >= 16 && touchSeen.exchange(false);   // (touches redraw at most 60 times a second)
			if (!gfx::pending() && !touched && since < 500) continue;
			lastDraw = nowMs();
			layout();
			gfx::setPieces(input::zoomPieces());
			input::dragTick();
			static std::vector<gfx::Rect> hudRects;
			hudRects.clear();
			if (!rt::shellActive())
			{
				// the on-screen buttons as in RA3 Native: the keyboard button and the side panels (translucent fills, letters
				// nearly opaque; opaque while the button editor is open)
				bool opaque = hud::editingNow();
				auto rect = [&](int x, int y, int w, int h, float r, float g, float b) {
					float lum = 0.3f * r + 0.59f * g + 0.11f * b;
					float a = opaque ? 1.f : (lum < 0.2f ? 0.3f : lum < 0.6f ? 0.6f : 0.9f);
					hudRects.push_back({x, y, w, h, r, g, b, a});
				};
				int kx, ky, kw, kh;
				input::kbButtonRect(kx, ky, kw, kh);
				rect(kx, ky, kw, 2, 0.75f, 0.75f, 0.78f); rect(kx, ky + kh - 2, kw, 2, 0.75f, 0.75f, 0.78f);
				rect(kx, ky + 2, 2, kh - 4, 0.75f, 0.75f, 0.78f); rect(kx + kw - 2, ky + 2, 2, kh - 4, 0.75f, 0.75f, 0.78f);
				rect(kx + 2, ky + 2, kw - 4, kh - 4, 0.12f, 0.12f, 0.14f);
				int pad = kh / 8, rows = 3, cols = 7, cw = (kw - 4 - pad * 2) / cols, rh = (kh - 4 - pad * 2) / rows;
				for (int r = 0; r < rows; r++)
					for (int cc = 0; cc < cols; cc++)
						if (!(r == 2 && cc > 0 && cc < cols - 1) || cc == 3) rect(kx + 2 + pad + cc * cw + 1, ky + 2 + pad + r * rh + 1, (r == 2 && cc == 3 ? cw * 3 : cw) - 2, rh - 2, 0.85f, 0.85f, 0.88f);
				hud::draw(rect);
			}
			if (input::takeKeyboardToggle()) toggleKeyboard(gApp);
			buzz(gApp, input::takeHaptic());
			gfx::drawOverlayAndPresent(false, &hudRects);
		}
		else if (dirty.exchange(false))
		{
			drawConsole();
			gfx::setViewport(0, 0, 0, 0);
			gfx::setPieces({});
			gfx::drawOverlayAndPresent(true);
		}
	}
	if (started) _exit(0);
}
