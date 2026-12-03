// Structured storage for saved games: StgCreateDocfile / StgOpenStorage give IStorage objects whose streams (IStream)
// live in host memory; a root storage is written to its file on Commit and on its last Release. The file format is our
// own (not an OLE compound file): saves made here load here. OleSaveToStream / OleLoadFromStream persist the game's
// objects through their IPersistStream.
//
// File: "RA2STG1\n", then the root storage: clsid[16], u32 count, entries { u8 kind (1 stream, 2 storage),
// u32 nameLen, utf-8 name, stream: u32 size + bytes | storage: (recursively) }.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rt.h"

using namespace rt;

namespace
{
const uint8_t kIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
const uint8_t kIStream[16] = {0x0c, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
const uint8_t kISequentialStream[16] = {0x30, 0x3a, 0x73, 0x0c, 0x1c, 0x2a, 0xce, 0x11, 0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d};
const uint8_t kIStorage[16] = {0x0b, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
const uint8_t kIPersistStream[16] = {0x09, 0x01, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
enum : uint32_t { S_OK = 0, E_NOINTERFACE = 0x80004002, E_FAIL = 0x80004005, E_NOTIMPL = 0x80004001, E_POINTER = 0x80004003,
	STG_E_FILENOTFOUND = 0x80030002, STG_E_FILEALREADYEXISTS = 0x80030050, STG_E_INVALIDFUNCTION = 0x80030001 };

struct Node   // a stream's data, or a storage's children
{
	bool storage = false;
	std::vector<uint8_t> data;
	std::map<std::string, std::shared_ptr<Node>> kids;   // (names compared case-insensitively: stored lower case)
	std::vector<std::string> order;
	std::map<std::string, std::string> realName;
	uint8_t clsid[16] = {};
};

struct Obj
{
	bool isStream = false;
	uint32_t ref = 1;
	std::shared_ptr<Node> node;
	size_t pos = 0;           // streams
	std::string file;         // root storages: where Commit writes
	bool writable = false;
	std::shared_ptr<Node> root;   // the root node (to save on commit) and its file
	std::string rootFile;
	std::shared_ptr<bool> dirty = std::make_shared<bool>(false);   // shared by a root and everything opened from it
};

std::recursive_mutex mu;
std::map<uint32_t, std::unique_ptr<Obj>> objs;
uint32_t stmVt = 0, stgVt = 0;

std::string lowerS(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
bool guidIs(uint32_t p, const uint8_t* g) { return p && memcmp(guest::host(p), g, 16) == 0; }
Obj* of(uint32_t self) { auto it = objs.find(self); return it == objs.end() ? nullptr : it->second.get(); }

// ---- the file format
void put32(std::vector<uint8_t>& o, uint32_t v) { for (int i = 0; i < 4; i++) o.push_back((uint8_t)(v >> 8 * i)); }
void writeNode(std::vector<uint8_t>& o, const Node& n)
{
	o.insert(o.end(), n.clsid, n.clsid + 16);
	put32(o, (uint32_t)n.order.size());
	for (auto& key : n.order)
	{
		const Node& k = *n.kids.at(key);
		const std::string& name = n.realName.at(key);
		o.push_back(k.storage ? 2 : 1);
		put32(o, (uint32_t)name.size());
		o.insert(o.end(), name.begin(), name.end());
		if (k.storage) writeNode(o, k);
		else { put32(o, (uint32_t)k.data.size()); o.insert(o.end(), k.data.begin(), k.data.end()); }
	}
}
bool readNode(const std::vector<uint8_t>& d, size_t& p, Node& n, int depth)
{
	auto get32 = [&](uint32_t& v) { if (p + 4 > d.size()) return false; v = d[p] | d[p + 1] << 8 | d[p + 2] << 16 | (uint32_t)d[p + 3] << 24; p += 4; return true; };
	if (depth > 16 || p + 16 > d.size()) return false;
	memcpy(n.clsid, &d[p], 16); p += 16;
	uint32_t cnt;
	if (!get32(cnt)) return false;
	for (uint32_t i = 0; i < cnt; i++)
	{
		if (p >= d.size()) return false;
		uint8_t kind = d[p++];
		uint32_t len;
		if (!get32(len) || p + len > d.size()) return false;
		std::string name((const char*)&d[p], len); p += len;
		auto k = std::make_shared<Node>();
		k->storage = kind == 2;
		if (k->storage) { if (!readNode(d, p, *k, depth + 1)) return false; }
		else
		{
			uint32_t sz;
			if (!get32(sz) || p + sz > d.size()) return false;
			k->data.assign(d.begin() + p, d.begin() + p + sz); p += sz;
		}
		std::string key = lowerS(name);
		if (!n.kids.count(key)) n.order.push_back(key);
		n.kids[key] = k; n.realName[key] = name;
	}
	return true;
}
bool saveRoot(const Obj* o)
{
	if (!o->root || o->rootFile.empty() || !*o->dirty) return false;   // (opened to read the description: nothing to write)
	*o->dirty = false;
	std::vector<uint8_t> out = {'R', 'A', '2', 'S', 'T', 'G', '1', '\n'};
	writeNode(out, *o->root);
	std::string tmp = o->rootFile + ".tmp";
	FILE* f = fopen(tmp.c_str(), "wb");
	if (!f) { log("storage: cannot write %s", o->rootFile.c_str()); return false; }
	bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
	ok = fclose(f) == 0 && ok;
	if (ok) ok = rename(tmp.c_str(), o->rootFile.c_str()) == 0;
	dirCacheInvalidate();
	log("storage: saved %s (%zu bytes)%s", o->rootFile.c_str(), out.size(), ok ? "" : " - FAILED");
	return ok;
}

uint32_t makeObj(std::unique_ptr<Obj> o);

void putStat(uint32_t st, const Obj* o, const std::string& name, uint32_t flag)
{
	memset(guest::host(st), 0, 72);
	if (!(flag & 1) && !name.empty()) { std::u16string w(name.begin(), name.end()); uint32_t p = gmalloc((uint32_t)(w.size() + 1) * 2); putWStr(p, w); guest::store<uint32_t>(st, p); }
	guest::store<uint32_t>(st + 4, o->isStream ? 2 : 1);   // STGTY_STREAM / STGTY_STORAGE
	guest::store<uint64_t>(st + 8, o->node->data.size());
	guest::store<uint32_t>(st + 40, o->writable ? 0x12 : 0x10);
	if (!o->isStream) memcpy(guest::host(st + 52), o->node->clsid, 16);
}

void method(CPU* c)
{
	uint32_t m = imports::current->user, self = ARG(0);
	std::lock_guard<std::recursive_mutex> l(mu);
	Obj* o = of(self);
	if (!o) { SET(E_POINTER); return; }
	if (m == 0)
	{
		bool ok = guidIs(ARG(1), kIUnknown) || (o->isStream ? guidIs(ARG(1), kIStream) || guidIs(ARG(1), kISequentialStream) : guidIs(ARG(1), kIStorage));
		if (ok) { o->ref++; guest::store<uint32_t>(ARG(2), self); SET(S_OK); return; }
		{ static int n = 0; if (n++ < 10) { const uint8_t* g = (const uint8_t*)guest::host(ARG(1)); log("storage: QueryInterface for %02x%02x%02x%02x-... not supported", g[3], g[2], g[1], g[0]); } }
		guest::store<uint32_t>(ARG(2), 0); SET(E_NOINTERFACE); return;
	}
	if (m == 1) { SET(++o->ref); return; }
	if (m == 2)
	{
		if (--o->ref) { SET(o->ref); return; }
		if (!o->isStream && o->writable && !o->rootFile.empty()) saveRoot(o);
		objs.erase(self);
		gfree(self);
		SET(0);
		return;
	}
	if (o->isStream)
	{
		auto& d = o->node->data;
		switch (m)
		{
		case 3:   // Read(pv, cb, pcbRead)
		{
			size_t n = o->pos < d.size() ? std::min<size_t>(ARG(2), d.size() - o->pos) : 0;
			if (n) memcpy(guest::host(ARG(1)), d.data() + o->pos, n);
			o->pos += n;
			if (ARG(3)) guest::store<uint32_t>(ARG(3), (uint32_t)n);
			SET(n == ARG(2) ? S_OK : 1);   // S_FALSE at the end
			return;
		}
		case 4:   // Write(pv, cb, pcbWritten)
		{
			if (!o->writable) { SET(0x800300fe); return; }   // STG_E_ACCESSDENIED... (STG_E_CANTSAVE)
			size_t n = ARG(2);
			*o->dirty = true;
			if (o->pos + n > d.size()) d.resize(o->pos + n);
			if (n) memcpy(d.data() + o->pos, guest::host(ARG(1)), n);
			o->pos += n;
			if (ARG(3)) guest::store<uint32_t>(ARG(3), (uint32_t)n);
			SET(S_OK);
			return;
		}
		case 5:   // Seek(LARGE_INTEGER move (2 dwords), origin, plibNew)
		{
			int64_t mv = (int64_t)((uint64_t)ARG(1) | (uint64_t)ARG(2) << 32), base = ARG(3) == 0 ? 0 : ARG(3) == 1 ? (int64_t)o->pos : (int64_t)d.size();
			int64_t np = base + mv;
			if (np < 0) { SET(STG_E_INVALIDFUNCTION); return; }
			o->pos = (size_t)np;
			if (ARG(4)) guest::store<uint64_t>(ARG(4), (uint64_t)np);
			SET(S_OK);
			return;
		}
		case 6: d.resize((size_t)ARG(1)); *o->dirty = true; SET(S_OK); return;   // SetSize
		case 8: case 9: SET(S_OK); return;                    // Commit / Revert
		case 10: case 11: SET(S_OK); return;                  // Lock / UnlockRegion
		case 12: putStat(ARG(1), o, "", ARG(2) | 1); SET(S_OK); return;
		case 13:   // Clone
		{
			auto n = std::make_unique<Obj>(*o);
			n->ref = 1;
			guest::store<uint32_t>(ARG(1), makeObj(std::move(n)));
			SET(S_OK);
			return;
		}
		default: log("IStream method %u not implemented", m); SET(E_NOTIMPL); return;
		}
	}
	Node& n = *o->node;
	switch (m)
	{
	case 3: case 5:   // CreateStream / CreateStorage(name, mode, r1, r2, pp)
	case 4: case 6:   // OpenStream(name, r1, mode, r2, pp) / OpenStorage(name, priority, mode, snb, r, pp)
	{
		bool create = m == 3 || m == 5, wantStg = m == 5 || m == 6;
		std::string name = utf16to8(gwstr(ARG(1))), key = lowerS(name);
		uint32_t out = m == 6 ? ARG(6) : ARG(5);
		guest::store<uint32_t>(out, 0);
		auto it = n.kids.find(key);
		std::shared_ptr<Node> k;
		if (create)
		{
			if (!o->writable) { SET(0x80030005); return; }   // STG_E_ACCESSDENIED
			k = std::make_shared<Node>();
			k->storage = wantStg;
			*o->dirty = true;
			if (it == n.kids.end()) n.order.push_back(key);
			n.kids[key] = k; n.realName[key] = name;
		}
		else
		{
			if (it == n.kids.end() || it->second->storage != wantStg) { SET(STG_E_FILENOTFOUND); return; }
			k = it->second;
		}
		auto no = std::make_unique<Obj>();
		no->isStream = !wantStg;
		no->node = k;
		no->writable = o->writable;
		no->root = o->root;
		no->dirty = o->dirty;
		guest::store<uint32_t>(out, makeObj(std::move(no)));
		SET(S_OK);
		return;
	}
	case 9: if (o->writable && !o->rootFile.empty()) saveRoot(o); SET(S_OK); return;   // Commit
	case 10: SET(S_OK); return;                                                         // Revert
	case 12:   // DestroyElement(name)
	{
		std::string key = lowerS(utf16to8(gwstr(ARG(1))));
		if (n.kids.erase(key)) { *o->dirty = true; n.order.erase(std::find(n.order.begin(), n.order.end(), key)); n.realName.erase(key); SET(S_OK); }
		else SET(STG_E_FILENOTFOUND);
		return;
	}
	case 15: memcpy(n.clsid, guest::host(ARG(1)), 16); *o->dirty = true; SET(S_OK); return;   // SetClass
	case 14: case 16: SET(S_OK); return;                                    // SetElementTimes / SetStateBits
	case 17: putStat(ARG(1), o, o->rootFile, ARG(2)); SET(S_OK); return;    // Stat
	default: log("IStorage method %u not implemented", m); SET(E_NOTIMPL); return;
	}
}

uint32_t makeObj(std::unique_ptr<Obj> o)
{
	if (!stmVt)
	{
		static const char* sn[14] = {"QueryInterface", "AddRef", "Release", "Read", "Write", "Seek", "SetSize", "CopyTo", "Commit", "Revert", "LockRegion", "UnlockRegion", "Stat", "Clone"};
		static const int sa[14] = {2, 0, 0, 3, 3, 4, 2, 5, 1, 0, 5, 5, 2, 1};
		stmVt = gmalloc(4 * 14);
		for (uint32_t i = 0; i < 14; i++) guest::store<uint32_t>(stmVt + 4 * i, imports::addDynamic("ole32.dll", std::string("IStream::") + sn[i], method, 4 * (sa[i] + 1), i));
		static const char* gn[18] = {"QueryInterface", "AddRef", "Release", "CreateStream", "OpenStream", "CreateStorage", "OpenStorage", "CopyTo", "MoveElementTo",
			"Commit", "Revert", "EnumElements", "DestroyElement", "RenameElement", "SetElementTimes", "SetClass", "SetStateBits", "Stat"};
		static const int ga[18] = {2, 0, 0, 5, 5, 5, 6, 4, 4, 1, 0, 4, 1, 2, 4, 1, 2, 2};
		stgVt = gmalloc(4 * 18);
		for (uint32_t i = 0; i < 18; i++) guest::store<uint32_t>(stgVt + 4 * i, imports::addDynamic("ole32.dll", std::string("IStorage::") + gn[i], method, 4 * (ga[i] + 1), i));
	}
	uint32_t self = gmalloc(16);
	guest::store<uint32_t>(self, o->isStream ? stmVt : stgVt);
	objs[self] = std::move(o);
	return self;
}

uint32_t vcall(CPU* c, uint32_t obj, int idx, std::initializer_list<uint32_t> args, uint32_t pop)
{
	std::vector<uint32_t> a = {obj};
	a.insert(a.end(), args);
	uint32_t fn = guest::load<uint32_t>(guest::load<uint32_t>(obj) + 4 * idx);
	switch (a.size())
	{
	case 1: return callGuestRet(c, fn, {a[0]}, pop);
	case 2: return callGuestRet(c, fn, {a[0], a[1]}, pop);
	case 3: return callGuestRet(c, fn, {a[0], a[1], a[2]}, pop);
	default: return callGuestRet(c, fn, {a[0], a[1], a[2], a[3]}, pop);
	}
}
}

namespace rt { bool comCreateRegistered(CPU* c, uint32_t clsid, uint32_t outer, uint32_t riid, uint32_t ppv, uint32_t& hr); }

#define OLE "ole32.dll"
// (name, mode, reserved, ppstg)
IMP_ID(OLE, "StgCreateDocfile", StgCreateDocfile, 16)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	std::string file = ARG(0) ? hostPath(utf16to8(gwstr(ARG(0)))) : "";
	auto o = std::make_unique<Obj>();
	o->node = o->root = std::make_shared<Node>();
	o->node->storage = true;
	o->writable = true;
	o->rootFile = file;
	*o->dirty = true;
	log("storage: create %s (mode %x)", file.c_str(), ARG(1));
	guest::store<uint32_t>(ARG(3), makeObj(std::move(o)));
	SET(S_OK);
}
// (name, priority, mode, snbExclude, reserved, ppstg)
IMP_ID(OLE, "StgOpenStorage", StgOpenStorage, 24)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	guest::store<uint32_t>(ARG(5), 0);
	std::string file = hostPath(utf16to8(gwstr(ARG(0))));
	FILE* f = fopen(file.c_str(), "rb");
	if (!f) { SET(STG_E_FILENOTFOUND); return; }
	std::vector<uint8_t> d;
	uint8_t buf[65536];
	size_t r;
	while ((r = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + r);
	fclose(f);
	auto o = std::make_unique<Obj>();
	o->node = o->root = std::make_shared<Node>();
	o->node->storage = true;
	size_t p = 8;
	if (d.size() < 8 || memcmp(d.data(), "RA2STG1\n", 8) || !readNode(d, p, *o->node, 0))
	{
		log("storage: %s is not a save made by RA2 Native", file.c_str());
		SET(0x800300fb);   // STG_E_FILEALREADYEXISTS... (STG_E_NOTSTORAGE / invalid header)
		return;
	}
	o->writable = (ARG(2) & 3) != 0;
	o->rootFile = file;
	guest::store<uint32_t>(ARG(5), makeObj(std::move(o)));
	SET(S_OK);
}

// OleSaveToStream(pPStm, pStm): the class id, then IPersistStream::Save(pStm, TRUE)
IMP_ID(OLE, "OleSaveToStream", OleSaveToStream, 8)
{
	uint32_t ps = ARG(0), stm = ARG(1);
	uint32_t g = gmalloc(16);
	memset(guest::host(g), 0, 16);
	uint32_t hr = S_OK;
	if (ps) hr = vcall(c, ps, 3, {g}, 8);                     // IPersistStream::GetClassID
	if ((int32_t)hr >= 0) hr = vcall(c, stm, 4, {g, 16u, 0u}, 16);   // IStream::Write
	if ((int32_t)hr >= 0 && ps) hr = vcall(c, ps, 6, {stm, 1u}, 12);   // IPersistStream::Save
	gfree(g);
	SET(hr);
}

// OleLoadFromStream(pStm, iidInterface, ppvObj): read the class id, create it, IPersistStream::Load, then the interface
IMP_ID(OLE, "OleLoadFromStream", OleLoadFromStream, 12)
{
	uint32_t stm = ARG(0), iid = ARG(1), out = ARG(2);
	guest::store<uint32_t>(out, 0);
	uint32_t tmp = gmalloc(36), g = tmp, pp = tmp + 16, pv = tmp + 20, iidPS = tmp + 24;
	memset(guest::host(tmp), 0, 36);
	uint32_t hr = vcall(c, stm, 3, {g, 16u, 0u}, 16);   // IStream::Read
	if ((int32_t)hr < 0) { gfree(tmp); SET(hr); return; }
	// the game's own classes (CoRegisterClassObject); ask for IUnknown first
	uint32_t iu = gmalloc(16);
	memcpy(guest::host(iu), kIUnknown, 16);
	if (!comCreateRegistered(c, g, 0, iu, pv, hr) || (int32_t)hr < 0 || !guest::load<uint32_t>(pv))
	{
		const uint8_t* b = (const uint8_t*)guest::host(g);
		log("storage: OleLoadFromStream: class %02x%02x%02x%02x-... cannot be created", b[3], b[2], b[1], b[0]);
		gfree(iu); gfree(tmp); SET(0x80040154); return;
	}
	uint32_t obj = guest::load<uint32_t>(pv);
	memcpy(guest::host(iidPS), kIPersistStream, 16);
	hr = vcall(c, obj, 0, {iidPS, pp}, 12);   // QueryInterface(IPersistStream)
	if ((int32_t)hr >= 0)
	{
		uint32_t ps = guest::load<uint32_t>(pp);
		hr = vcall(c, ps, 5, {stm}, 8);       // Load
		vcall(c, ps, 2, {}, 4);               // Release
	}
	if ((int32_t)hr >= 0) hr = vcall(c, obj, 0, {iid, out}, 12);
	vcall(c, obj, 2, {}, 4);
	gfree(iu); gfree(tmp);
	SET(hr);
}
