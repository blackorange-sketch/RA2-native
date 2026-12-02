// The Westwood Blowfish COM server (Blowfish.dll, CLSID {1440AD10-6AA8-11D1-B6F9-00A024DDAFD1}) the game creates
// through CoCreateInstance to decrypt the headers of its MIX archives. Implemented natively with the Westwood engine.
//
// IBlowfish {E0113100-6A7C-11D1-B6F9-00A024DDAFD1} as the game calls it:
//   3 Submit_Key(length, key)   6 Encrypt(length, in, out)   7 Decrypt(length, in, out)   (4, 5: not used by the game)
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "rt.h"
#include "westwood/blowfish.h"

using namespace rt;

thread_local int gBfFresh = 0;
namespace
{
const uint8_t kClsid[16] = {0x10, 0xad, 0x40, 0x14, 0xa8, 0x6a, 0xd1, 0x11, 0xb6, 0xf9, 0x00, 0xa0, 0x24, 0xdd, 0xaf, 0xd1};
const uint8_t kIid[16] = {0x00, 0x31, 0x11, 0xe0, 0x7c, 0x6a, 0xd1, 0x11, 0xb6, 0xf9, 0x00, 0xa0, 0x24, 0xdd, 0xaf, 0xd1};
const uint8_t kIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};

struct Bf { uint32_t ref = 1; BlowfishEngine engine; };
std::mutex mu;
std::map<uint32_t, std::unique_ptr<Bf>> objs;
uint32_t vtable = 0;

Bf* of(uint32_t self) { std::lock_guard<std::mutex> l(mu); auto it = objs.find(self); return it == objs.end() ? nullptr : it->second.get(); }
bool guidIs(uint32_t p, const uint8_t* g) { return p && memcmp(guest::host(p), g, 16) == 0; }

void method(CPU* c)
{
	uint32_t m = imports::current->user, self = ARG(0);
	Bf* b = of(self);
	if (!b) { SET(0x80004003); return; }
	switch (m)
	{
	case 0:   // QueryInterface
		if (guidIs(ARG(1), kIid) || guidIs(ARG(1), kIUnknown)) { b->ref++; guest::store<uint32_t>(ARG(2), self); SET(0); }
		else { guest::store<uint32_t>(ARG(2), 0); SET(0x80004002); }
		return;
	case 1: SET(++b->ref); return;
	case 2:
		if (--b->ref == 0) { std::lock_guard<std::mutex> l(mu); objs.erase(self); SET(0); return; }
		SET(b->ref);
		return;
	case 3:
	{
		// Submit_Key(length, key); tolerate the arguments the other way round
		uint32_t len = ARG(1), key = ARG(2);
		if (len > 0x10000) std::swap(len, key);
		if (len > BlowfishEngine::MAX_KEY_LENGTH) len = BlowfishEngine::MAX_KEY_LENGTH;
		b->engine.Submit_Key(guest::host(key), (int)len);
		{ gBfFresh = 1; static int n = 0; if (n++ < 6) { std::string h; for (uint32_t i = 0; i < len && i < 56; i++) { char t[4]; snprintf(t, 4, "%02x", guest::load<uint8_t>(key + i)); h += t; } log("Blowfish key (%u, args %08x %08x): %s", len, ARG(1), ARG(2), h.c_str()); } }
		SET(0);
		return;
	}
	case 6: b->engine.Encrypt(guest::host(ARG(2)), (int)ARG(1), guest::host(ARG(3))); SET(0); return;
	case 7:
	{
		uint8_t in[8]; memcpy(in, guest::host(ARG(2)), 8);
		b->engine.Decrypt(guest::host(ARG(2)), (int)ARG(1), guest::host(ARG(3)));
		static thread_local int n = 0;
		if (gBfFresh) { gBfFresh = 0; n = 0; }
		if (n++ < 2) { const uint8_t* o = guest::host(ARG(3)); log("Blowfish decrypt %u: %02x%02x%02x%02x%02x%02x%02x%02x -> %02x%02x%02x%02x%02x%02x%02x%02x", ARG(1), in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7], o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7]); }
		SET(0);
		return;
	}
	default:
		log("IBlowfish method %u (%08x, %08x, %08x) not implemented", m, ARG(1), ARG(2), ARG(3));
		SET(0x80004001);
	}
}
const int kArgs[8] = {2, 0, 0, 2, 3, 3, 3, 3};
}

namespace rt
{
// CoCreateInstance for the Blowfish class: true when handled
bool createBlowfish(uint32_t clsid, uint32_t iid, uint32_t out)
{
	if (!guidIs(clsid, kClsid)) return false;
	if (!vtable)
	{
		vtable = gmalloc(4 * 8);
		static const char* names[8] = {"QueryInterface", "AddRef", "Release", "Submit_Key", "Method4", "Method5", "Encrypt", "Decrypt"};
		for (uint32_t i = 0; i < 8; i++)
			guest::store<uint32_t>(vtable + 4 * i, imports::addDynamic("blowfish.dll", std::string("IBlowfish::") + names[i], method, 4 * (kArgs[i] + 1), i));
	}
	uint32_t self = gmalloc(16);
	guest::store<uint32_t>(self, vtable);
	{ std::lock_guard<std::mutex> l(mu); objs[self] = std::make_unique<Bf>(); }
	(void)iid;   // IUnknown or IBlowfish: one object answers both
	guest::store<uint32_t>(out, self);
	return true;
}
}
