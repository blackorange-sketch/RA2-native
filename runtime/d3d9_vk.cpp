// Vulkan renderer: Direct3D 9 draws recorded into Vulkan command buffers (see d3d9_vk.h, docs/VULKAN_PLAN.md).
//
// Frames: two in flight, each with its own command buffers, a host-visible ring (vertices and indices of dynamic
// buffers, shader constants), descriptor pools and a list of objects to destroy once the GPU has finished it.
// Texture uploads go into a separate command buffer submitted before the frame's draws, so they never break a render
// pass; an image the frame already used is replaced by a new one instead of being overwritten.
// Render passes use dynamic rendering (Vulkan 1.3): a pass starts when the target changes and ends before copies,
// layout changes and the present. Depth/stencil, cull mode, topology, viewport and the like are dynamic state, so a
// pipeline is one per shader pair, vertex layout, blend state and target formats.
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include "d3d9_vk.h"
#include "d3d9_sh.h"
#include "d3d9_tex.h"
#include "d3d9_ui.h"
#include "hud.h"
#include "input.h"
#include "rt.h"
#include "vkb.h"
#include "vksh.h"
#include "upscale.h"
#include "third_party/vma/vk_mem_alloc.h"
#include <algorithm>
#include <unistd.h>
#include <sys/stat.h>
#include <cstring>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <deque>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <pthread.h>
#include <sys/resource.h>

using rt::log;

namespace d3d
{
namespace glr { uint32_t frameNo(); }
namespace vkr
{
using namespace ui;
using namespace tex;
namespace
{
// ---- Vulkan 1.3 entry points (Android's libvulkan for API 29 exports 1.1 only): loaded from the device
PFN_vkCmdBeginRendering pBeginRendering;
PFN_vkCmdEndRendering pEndRendering;
PFN_vkCmdSetCullMode pSetCullMode;
PFN_vkCmdSetFrontFace pSetFrontFace;
PFN_vkCmdSetPrimitiveTopology pSetTopology;
PFN_vkCmdSetDepthTestEnable pSetDepthTest;
PFN_vkCmdSetDepthWriteEnable pSetDepthWrite;
PFN_vkCmdSetDepthCompareOp pSetDepthCompare;
PFN_vkCmdSetStencilTestEnable pSetStencilTest;
PFN_vkCmdSetStencilOp pSetStencilOp;
PFN_vkCmdSetDepthBiasEnable pSetDepthBiasEnable;

std::recursive_mutex gMu;
bool gInit = false, gOk = false;
VkDevice D = VK_NULL_HANDLE;
VmaAllocator gA = VK_NULL_HANDLE;
uint32_t gUboAlign = 256;
VkFormat gDepthFmt = VK_FORMAT_D24_UNORM_S8_UINT;
VkDescriptorSetLayout gConstLayout = VK_NULL_HANDLE, gTexLayout = VK_NULL_HANDLE;
VkPipelineLayout gLayout = VK_NULL_HANDLE;
VkDescriptorPool gConstPool = VK_NULL_HANDLE;
VkPipelineCache gPipeCache = VK_NULL_HANDLE;
uint32_t gNewPipes = 0;
uint64_t gSerial = 1, gDone = 0;   // serial of the frame being recorded / of the last one the GPU finished
uint32_t gDraws = 0, gDrawsTotal = 0;
// once a minute: GPU time per frame, CPU time in the renderer, passes, barriers
struct Stats
{
	uint64_t recNs = 0, gpuNs = 0, cpuNs = 0, presentNs = 0, phaseNs[8] = {}, renameBytes = 0, copyBytes = 0, ringBytes = 0, convVerts = 0, uploadBytes = 0;
	uint32_t storesDropped = 0, storesPredicted = 0, storeMisses = 0, batched = 0, batches = 0, swaps = 0, swapResolves = 0, swapFree = 0, backSkips = 0, gpuFrames = 0, frames = 0, draws = 0, passes = 0, clearPasses = 0, barriers = 0, uploads = 0, renames = 0, descSets = 0, texUploads = 0, newPipes = 0, convRebuilds = 0;
} gSt;
uint64_t nowNs() { return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct CpuTimer { uint64_t t0 = nowNs(); ~CpuTimer() { gSt.cpuNs += nowNs() - t0; } };

struct Push { float ui[4]; float hp[2]; int32_t bgra; uint32_t vsb; float at[4]; uint32_t psb; uint32_t pad[3]; float w[12]; };
static_assert(sizeof(Push) == shdr::kVkPushSize, "push constant layout");

// ---- images and buffers
// the store ops of one pass, decided after it is recorded (the recording thread reads them when it replays the pass):
// an attachment whose next use overwrites it entirely is not written back to memory (tiled GPUs)
struct PassStore
{
	VkAttachmentStoreOp c = VK_ATTACHMENT_STORE_OP_STORE, d = VK_ATTACHMENT_STORE_OP_STORE, s = VK_ATTACHMENT_STORE_OP_STORE;
	bool sealed = false;   // handed to the recording thread: no more changes
};
struct VTex
{
	VkImage img = VK_NULL_HANDLE;
	VmaAllocation mem = VK_NULL_HANDLE;
	VkFormat fmt = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
	VkImageViewType vtype = VK_IMAGE_VIEW_TYPE_2D;
	uint32_t w = 1, h = 1, d = 1, levels = 1, layers = 1;
	VkImageView sampled = VK_NULL_HANDLE;
	std::unordered_map<uint32_t, VkImageView> att;   // attachment views: level | layer << 8
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	uint64_t useSerial = 0;     // last frame whose commands use it
	float ss = 1.f;             // its size / the size the game gave it (a target of the screen's size with the 3D drawn scaled)
	VTex* up = nullptr;         // a scaled depth buffer at full size (drawing over the interface), made from contents upContent
	uint32_t upContent = ~0u;
	uint32_t ver = 0;           // uploaded content version
	bool rt = false, depth = false, stencil = false, noFilter = false;
	VkComponentMapping swz{};
	uint32_t content = 0;       // render target: bumped by every draw / clear into it
	VTex* fb = nullptr;         // its copy for draws that sample the target they draw to (water reads the scene)
	uint8_t pendClr = 0;        // a clear not done yet (1 colour, 2 depth, 4 stencil): the load op of its next pass
	VkClearValue pendColor{}, pendDS{};
	uint32_t fbContent = ~0u;
	// copy avoided (StretchRect of a whole render target into a texture of the same kind: the images are swapped):
	// pendSrc - this target's contents are held by that texture, copied back only if they are needed here before
	// the target is cleared; pendDst - the target waiting for this texture's contents
	VTex* pendSrc = nullptr;
	VTex* pendDst = nullptr;
	// store ops: the last pass that wrote this image, while nothing has read it since (see PassStore)
	PassStore* lw = nullptr;
	bool inLw = false;                  // in gLwList
	uint32_t useFrame = 0, clrStreak = 0;   // frames in a row whose first use cleared it entirely
	bool predicted = false;             // its last frame's store dropped on that streak
};
struct VBuf
{
	VkBuffer buf = VK_NULL_HANDLE;
	VmaAllocation mem = VK_NULL_HANDLE;
	uint8_t* map = nullptr;
	uint32_t size = 0, ver = 0;
	uint64_t useSerial = 0;
};

// ---- per-frame resources
// constant blocks are bound with a range of their size class: the driver loads the whole bound range into the
// GPU's constant memory on every draw, the largest block (4.3 KB) for every shader would be wasted work
const uint32_t kConstClass[4] = {256, 1024, 2048, shdr::kVkConstRange};
inline int constClass(uint32_t size) { int c = 0; while (c < 3 && size > kConstClass[c]) c++; return c; }
struct Chunk { VkBuffer buf = VK_NULL_HANDLE; VmaAllocation mem = VK_NULL_HANDLE; uint8_t* map = nullptr; VkDeviceSize size = 0, pos = 0; VkDescriptorSet constSet[16] = {}; };
struct Dump { VkBuffer buf; VmaAllocation mem; uint32_t w, h; VkFormat fmt; std::string name; };
struct Frame
{
	std::deque<PassStore> stores;
	std::vector<Dump> dumps;
	VkQueryPool queries = VK_NULL_HANDLE;   // GPU time of the frame: timestamps at its start and end
	bool timed = false;
	VkQueryPool passQ = VK_NULL_HANDLE;     // one frame in 900: GPU time of each render pass
	uint32_t nPassQ = 0;
	std::vector<std::string> passNames;
	VkCommandPool pool = VK_NULL_HANDLE, upPool = VK_NULL_HANDLE;   // the frame's commands (recording thread) / uploads (game thread)
	VkCommandBuffer cmd = VK_NULL_HANDLE, up = VK_NULL_HANDLE;
	bool upUsed = false;
	VkFence fence = VK_NULL_HANDLE;
	VkSemaphore acq = VK_NULL_HANDLE;
	std::vector<VkDescriptorPool> texPools;
	size_t texPool = 0;
	// texture sets written this frame, by their textures and samplers: draws that come back to the same textures
	// (another object of the same kind after something else) bind the set again instead of writing a new one
	struct TexSetEntry { VkDescriptorSet set; uint32_t mask; VkImageView views[16]; VkSampler samps[16]; };
	std::unordered_map<uint64_t, TexSetEntry> texSets;
	std::vector<Chunk> chunks;
	size_t chunk = 0;
	std::vector<std::function<void()>> trash;
	uint64_t serial = 0;
};
const int kFrames = 2;
Frame gF[kFrames];
int gFi = 0;
Frame* F = nullptr;
VkCommandBuffer C = VK_NULL_HANDLE;

// ---- recording thread: the frame's command buffer is filled by a thread of its own (as the OpenGL renderer's
// render thread): the game thread does the state work and queues each command with copies of its arguments; the
// recording thread replays them into the command buffer and submits the frame. Commands into the upload buffer
// (F->up, its own pool) stay on the game thread. /sdcard/ra3_vkst: everything on the game thread.
namespace cq
{
bool gOn = false;
struct Cmd { void (*run)(void*); uint32_t total; uint32_t pad; };
struct QChunk { uint8_t* buf; size_t cap, used; };
const size_t kQChunk = 256u << 10;
std::mutex qm;
std::condition_variable qcv, dcv;
std::deque<QChunk*> ready, freeL;
QChunk* cur = nullptr;
uint64_t doneSerial = 0, marks = 0, marksDone = 0;   // (qm)
std::atomic<uint64_t> busyNs{0};
std::atomic<int> tid{0};   // the recording thread
template <class T> void runDestroy(void* p) { T* t = (T*)p; (*t)(); t->~T(); }
std::vector<QChunk*> held;   // full chunks of the frame being recorded: handed over at the frame's end (store ops still change)
void (*onPublish)() = nullptr;
void publish()
{
	bool any = !held.empty() || (cur && cur->used);
	if (!any) return;
	if (onPublish) onPublish();
	{
		std::lock_guard<std::mutex> l(qm);
		for (QChunk* h : held) ready.push_back(h);
		if (cur && cur->used) ready.push_back(cur);
	}
	held.clear();
	qcv.notify_one();
	if (cur && cur->used) cur = nullptr;
}
void* reserve(size_t payload, void (*run)(void*))
{
	size_t need = (sizeof(Cmd) + payload + 15) & ~(size_t)15;
	if (!cur || cur->used + need > cur->cap)
	{
		if (cur && cur->used) { held.push_back(cur); cur = nullptr; }
		{
			std::lock_guard<std::mutex> l(qm);
			if (need <= kQChunk && !freeL.empty()) { cur = freeL.front(); freeL.pop_front(); cur->used = 0; }
		}
		if (!cur) { cur = new QChunk; cur->cap = std::max(need, kQChunk); cur->buf = (uint8_t*)malloc(cur->cap); cur->used = 0; }
	}
	Cmd* c = (Cmd*)(cur->buf + cur->used);
	c->run = run; c->total = (uint32_t)need;
	cur->used += need;
	return c + 1;
}
template <class Fn> void q(Fn&& f)
{
	using T = typename std::decay<Fn>::type;
	void* p = reserve(sizeof(T), &runDestroy<T>);
	new (p) T(std::forward<Fn>(f));
}
void loop()
{
	for (;;)
	{
		QChunk* c;
		{
			std::unique_lock<std::mutex> l(qm);
			qcv.wait(l, [] { return !ready.empty(); });
			c = ready.front(); ready.pop_front();
		}
		uint64_t t0 = nowNs();
		for (size_t off = 0; off < c->used;)
		{
			Cmd* cmd = (Cmd*)(c->buf + off);
			off += cmd->total;
			cmd->run(cmd + 1);
		}
		busyNs += nowNs() - t0;
		{
			std::lock_guard<std::mutex> l(qm);
			if (c->cap <= kQChunk && freeL.size() < 16) freeL.push_back(c);
			else { free(c->buf); delete c; }
		}
	}
}
void start()
{
	gOn = access("/sdcard/ra3_vkst", F_OK) != 0;
	log("vulkan: commands recorded on %s", gOn ? "a thread of their own" : "the game thread (ra3_vkst)");
	if (!gOn) return;
	std::thread([] {
		pthread_setname_np(pthread_self(), "ra3-vkrecord");
		tid = (int)gettid();
		setpriority(PRIO_PROCESS, 0, -10);
		loop();
	}).detach();
}
// the frame with this serial has been submitted (queued after its submit)
void frameDone(uint64_t serial)
{
	if (!gOn) return;
	q([serial] { { std::lock_guard<std::mutex> l(qm); doneSerial = std::max(doneSerial, serial); } dcv.notify_all(); });
}
void waitFrame(uint64_t serial)
{
	if (!gOn) return;
	std::unique_lock<std::mutex> l(qm);
	if (doneSerial >= serial) return;
	l.unlock(); publish(); l.lock();
	dcv.wait(l, [&] { return doneSerial >= serial; });
}
// everything queued so far has run
void waitIdle()
{
	if (!gOn) return;
	uint64_t m;
	{ std::lock_guard<std::mutex> l(qm); m = ++marks; }
	q([m] { { std::lock_guard<std::mutex> l(qm); marksDone = std::max(marksDone, m); } dcv.notify_all(); });
	publish();
	std::unique_lock<std::mutex> l(qm);
	dcv.wait(l, [&] { return marksDone >= m; });
}
inline bool thr(VkCommandBuffer cb) { return gOn && cb == C; }

// ---- the commands (copies of everything their pointers point to)
inline void BindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { if (!thr(cb)) { (vkCmdBindPipeline)(cb, bp, p); return; } q([=] { (vkCmdBindPipeline)(cb, bp, p); }); }
inline void SetViewport(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkViewport* v) { if (!thr(cb) || n != 1) { (vkCmdSetViewport)(cb, f, n, v); return; } VkViewport c = *v; q([=] { (vkCmdSetViewport)(cb, f, 1, &c); }); }
inline void SetScissor(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkRect2D* v) { if (!thr(cb) || n != 1) { (vkCmdSetScissor)(cb, f, n, v); return; } VkRect2D c = *v; q([=] { (vkCmdSetScissor)(cb, f, 1, &c); }); }
inline void SetBlendConstants(VkCommandBuffer cb, const float* v) { if (!thr(cb)) { (vkCmdSetBlendConstants)(cb, v); return; } float c[4] = {v[0], v[1], v[2], v[3]}; q([=] { (vkCmdSetBlendConstants)(cb, c); }); }
inline void SetDepthBias(VkCommandBuffer cb, float a, float b, float c) { if (!thr(cb)) { (vkCmdSetDepthBias)(cb, a, b, c); return; } q([=] { (vkCmdSetDepthBias)(cb, a, b, c); }); }
inline void SetStencilCompareMask(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (!thr(cb)) { (vkCmdSetStencilCompareMask)(cb, f, v); return; } q([=] { (vkCmdSetStencilCompareMask)(cb, f, v); }); }
inline void SetStencilWriteMask(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (!thr(cb)) { (vkCmdSetStencilWriteMask)(cb, f, v); return; } q([=] { (vkCmdSetStencilWriteMask)(cb, f, v); }); }
inline void SetStencilReference(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (!thr(cb)) { (vkCmdSetStencilReference)(cb, f, v); return; } q([=] { (vkCmdSetStencilReference)(cb, f, v); }); }
inline void BindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout lay, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t nd, const uint32_t* offs)
{
	if (!thr(cb) || n != 1 || nd > 2) { (vkCmdBindDescriptorSets)(cb, bp, lay, first, n, sets, nd, offs); return; }
	VkDescriptorSet st = sets[0]; uint32_t o[2] = {nd > 0 ? offs[0] : 0, nd > 1 ? offs[1] : 0};
	q([=] { (vkCmdBindDescriptorSets)(cb, bp, lay, first, 1, &st, nd, o); });
}
inline void PushConstants(VkCommandBuffer cb, VkPipelineLayout lay, VkShaderStageFlags st, uint32_t off, uint32_t size, const void* data)
{
	if (!thr(cb) || size > 128) { (vkCmdPushConstants)(cb, lay, st, off, size, data); return; }
	struct D128 { uint8_t b[128]; } d; memcpy(d.b, data, size);
	q([=] { (vkCmdPushConstants)(cb, lay, st, off, size, d.b); });
}
inline void BindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o)
{
	if (!thr(cb) || n != 1) { (vkCmdBindVertexBuffers)(cb, first, n, b, o); return; }
	VkBuffer bb = b[0]; VkDeviceSize oo = o[0];
	q([=] { (vkCmdBindVertexBuffers)(cb, first, 1, &bb, &oo); });
}
inline void BindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) { if (!thr(cb)) { (vkCmdBindIndexBuffer)(cb, b, o, t); return; } q([=] { (vkCmdBindIndexBuffer)(cb, b, o, t); }); }
inline void Draw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { if (!thr(cb)) { (vkCmdDraw)(cb, a, b, c, d); return; } q([=] { (vkCmdDraw)(cb, a, b, c, d); }); }
inline void DrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) { if (!thr(cb)) { (vkCmdDrawIndexed)(cb, a, b, c, d, e); return; } q([=] { (vkCmdDrawIndexed)(cb, a, b, c, d, e); }); }
inline void ResetQueryPool(VkCommandBuffer cb, VkQueryPool p, uint32_t a, uint32_t n) { if (!thr(cb)) { (vkCmdResetQueryPool)(cb, p, a, n); return; } q([=] { (vkCmdResetQueryPool)(cb, p, a, n); }); }
inline void WriteTimestamp(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool p, uint32_t i) { if (!thr(cb)) { (vkCmdWriteTimestamp)(cb, st, p, i); return; } q([=] { (vkCmdWriteTimestamp)(cb, st, p, i); }); }
inline void PipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags df, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* bm, uint32_t ni, const VkImageMemoryBarrier* im)
{
	if (!thr(cb) || nm || nb || ni != 1) { (vkCmdPipelineBarrier)(cb, ss, ds, df, nm, m, nb, bm, ni, im); return; }
	VkImageMemoryBarrier b = im[0];
	q([=] { (vkCmdPipelineBarrier)(cb, ss, ds, df, 0, nullptr, 0, nullptr, 1, &b); });
}
inline void BlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r, VkFilter f)
{
	if (!thr(cb) || n != 1) { (vkCmdBlitImage)(cb, s, sl, d, dl, n, r, f); return; }
	VkImageBlit b = r[0];
	q([=] { (vkCmdBlitImage)(cb, s, sl, d, dl, 1, &b, f); });
}
inline void CopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r)
{
	if (!thr(cb) || n != 1) { (vkCmdCopyImage)(cb, s, sl, d, dl, n, r); return; }
	VkImageCopy c = r[0];
	q([=] { (vkCmdCopyImage)(cb, s, sl, d, dl, 1, &c); });
}
inline void CopyImageToBuffer(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n, const VkBufferImageCopy* r)
{
	if (!thr(cb) || n != 1) { (vkCmdCopyImageToBuffer)(cb, s, sl, d, n, r); return; }
	VkBufferImageCopy c = r[0];
	q([=] { (vkCmdCopyImageToBuffer)(cb, s, sl, d, 1, &c); });
}
inline void CopyBufferToImage(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n, const VkBufferImageCopy* r)
{
	if (!thr(cb)) { (vkCmdCopyBufferToImage)(cb, s, d, dl, n, r); return; }
	std::vector<VkBufferImageCopy> v(r, r + n);
	q([=] { (vkCmdCopyBufferToImage)(cb, s, d, dl, (uint32_t)v.size(), v.data()); });
}
inline void ClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment* a, uint32_t nr, const VkClearRect* r)
{
	if (!thr(cb)) { (vkCmdClearAttachments)(cb, na, a, nr, r); return; }
	std::vector<VkClearAttachment> va(a, a + na); std::vector<VkClearRect> vr(r, r + nr);
	q([=] { (vkCmdClearAttachments)(cb, (uint32_t)va.size(), va.data(), (uint32_t)vr.size(), vr.data()); });
}
inline VkResult EndCommandBuffer(VkCommandBuffer cb) { if (!thr(cb)) return (vkEndCommandBuffer)(cb); q([=] { (vkEndCommandBuffer)(cb); }); return VK_SUCCESS; }
inline void BeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri)
{
	if (!thr(cb) || ri->colorAttachmentCount > 1 || ri->pNext) { (pBeginRendering)(cb, ri); return; }
	struct R { VkRenderingInfo ri; VkRenderingAttachmentInfo ca, da, sa; bool c, d, s; } r{};
	r.ri = *ri; r.c = ri->colorAttachmentCount == 1; r.d = ri->pDepthAttachment != nullptr; r.s = ri->pStencilAttachment != nullptr;
	if (r.c) r.ca = ri->pColorAttachments[0];
	if (r.d) r.da = *ri->pDepthAttachment;
	if (r.s) r.sa = *ri->pStencilAttachment;
	q([=]() mutable {
		r.ri.pColorAttachments = r.c ? &r.ca : nullptr; r.ri.pDepthAttachment = r.d ? &r.da : nullptr; r.ri.pStencilAttachment = r.s ? &r.sa : nullptr;
		(pBeginRendering)(cb, &r.ri);
	});
}
// with store ops read when the recording thread replays it (patched until the frame is handed over)
inline void BeginRenderingP(VkCommandBuffer cb, const VkRenderingInfo* ri, const PassStore* ps)
{
	struct R { VkRenderingInfo ri; VkRenderingAttachmentInfo ca, da, sa; bool c, d, s; } r{};
	r.ri = *ri; r.c = ri->colorAttachmentCount == 1; r.d = ri->pDepthAttachment != nullptr; r.s = ri->pStencilAttachment != nullptr;
	if (r.c) r.ca = ri->pColorAttachments[0];
	if (r.d) r.da = *ri->pDepthAttachment;
	if (r.s) r.sa = *ri->pStencilAttachment;
	q([=]() mutable {
		if (r.c) r.ca.storeOp = ps->c;
		if (r.d) r.da.storeOp = ps->d;
		if (r.s) r.sa.storeOp = ps->s;
		r.ri.pColorAttachments = r.c ? &r.ca : nullptr; r.ri.pDepthAttachment = r.d ? &r.da : nullptr; r.ri.pStencilAttachment = r.s ? &r.sa : nullptr;
		(pBeginRendering)(cb, &r.ri);
	});
}
inline void EndRendering(VkCommandBuffer cb) { if (!thr(cb)) { (pEndRendering)(cb); return; } q([=] { (pEndRendering)(cb); }); }
template <class Fp, class... A> inline void dyn(Fp* fp, VkCommandBuffer cb, A... a) { if (!thr(cb)) { (*fp)(cb, a...); return; } q([=] { (*fp)(cb, a...); }); }
}   // namespace cq
#define vkCmdBindPipeline(...) cq::BindPipeline(__VA_ARGS__)
#define vkCmdSetViewport(...) cq::SetViewport(__VA_ARGS__)
#define vkCmdSetScissor(...) cq::SetScissor(__VA_ARGS__)
#define vkCmdSetBlendConstants(...) cq::SetBlendConstants(__VA_ARGS__)
#define vkCmdSetDepthBias(...) cq::SetDepthBias(__VA_ARGS__)
#define vkCmdSetStencilCompareMask(...) cq::SetStencilCompareMask(__VA_ARGS__)
#define vkCmdSetStencilWriteMask(...) cq::SetStencilWriteMask(__VA_ARGS__)
#define vkCmdSetStencilReference(...) cq::SetStencilReference(__VA_ARGS__)
#define vkCmdBindDescriptorSets(...) cq::BindDescriptorSets(__VA_ARGS__)
#define vkCmdPushConstants(...) cq::PushConstants(__VA_ARGS__)
#define vkCmdBindVertexBuffers(...) cq::BindVertexBuffers(__VA_ARGS__)
#define vkCmdBindIndexBuffer(...) cq::BindIndexBuffer(__VA_ARGS__)
#define vkCmdDraw(...) cq::Draw(__VA_ARGS__)
#define vkCmdDrawIndexed(...) cq::DrawIndexed(__VA_ARGS__)
#define vkCmdResetQueryPool(...) cq::ResetQueryPool(__VA_ARGS__)
#define vkCmdWriteTimestamp(...) cq::WriteTimestamp(__VA_ARGS__)
#define vkCmdPipelineBarrier(...) cq::PipelineBarrier(__VA_ARGS__)
#define vkCmdBlitImage(...) cq::BlitImage(__VA_ARGS__)
#define vkCmdCopyImage(...) cq::CopyImage(__VA_ARGS__)
#define vkCmdCopyImageToBuffer(...) cq::CopyImageToBuffer(__VA_ARGS__)
#define vkCmdCopyBufferToImage(...) cq::CopyBufferToImage(__VA_ARGS__)
#define vkCmdClearAttachments(...) cq::ClearAttachments(__VA_ARGS__)
#define vkEndCommandBuffer(...) cq::EndCommandBuffer(__VA_ARGS__)
#define pBeginRendering(...) cq::BeginRendering(__VA_ARGS__)
#define pEndRendering(...) cq::EndRendering(__VA_ARGS__)
#define pSetCullMode(...) cq::dyn(pSetCullMode, __VA_ARGS__)
#define pSetFrontFace(...) cq::dyn(pSetFrontFace, __VA_ARGS__)
#define pSetTopology(...) cq::dyn(pSetTopology, __VA_ARGS__)
#define pSetDepthTest(...) cq::dyn(pSetDepthTest, __VA_ARGS__)
#define pSetDepthWrite(...) cq::dyn(pSetDepthWrite, __VA_ARGS__)
#define pSetDepthCompare(...) cq::dyn(pSetDepthCompare, __VA_ARGS__)
#define pSetStencilTest(...) cq::dyn(pSetStencilTest, __VA_ARGS__)
#define pSetStencilOp(...) cq::dyn(pSetStencilOp, __VA_ARGS__)
#define pSetDepthBiasEnable(...) cq::dyn(pSetDepthBiasEnable, __VA_ARGS__)
const VkDeviceSize kChunk = 16u << 20;

void later(std::function<void()> f) { F->trash.push_back(std::move(f)); }

bool vkOk(VkResult r, const char* what)
{
	if (r == VK_SUCCESS) return true;
	static int n = 0;
	if (n++ < 30) log("vulkan: %s failed (%d)", what, (int)r);
	return false;
}

// ---- ring allocations (vertices, indices, constants) from the frame's chunks
struct RingPos { VkBuffer buf; VkDeviceSize off; uint8_t* ptr; size_t chunk; };
bool newChunk(Frame& f)
{
	Chunk c;
	VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bi.size = kChunk;
	bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	VmaAllocationCreateInfo ai{};
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo inf;
	if (!vkOk(vmaCreateBuffer(gA, &bi, &ai, &c.buf, &c.mem, &inf), "ring buffer")) return false;
	c.map = (uint8_t*)inf.pMappedData; c.size = kChunk;
	VkDescriptorSetLayout lays[16];
	for (auto& l : lays) l = gConstLayout;
	VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	dai.descriptorPool = gConstPool; dai.descriptorSetCount = 16; dai.pSetLayouts = lays;
	if (!vkOk(vkAllocateDescriptorSets(D, &dai, c.constSet), "constant sets")) return false;
	for (int k = 0; k < 16; k++)
	{
		VkDescriptorBufferInfo b[2] = {{c.buf, 0, kConstClass[k & 3]}, {c.buf, 0, kConstClass[k >> 2]}};   // set k: VS class k & 3, PS class k >> 2
		VkWriteDescriptorSet w[2] = {};
		for (int i = 0; i < 2; i++)
		{
			w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = c.constSet[k]; w[i].dstBinding = i; w[i].descriptorCount = 1;
			w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; w[i].pBufferInfo = &b[i];
		}
		vkUpdateDescriptorSets(D, 2, w, 0, nullptr);
	}
	f.chunks.push_back(c);
	static int n = 0;
	if (n++ < 6 || f.chunks.size() > 4) log("vulkan: frame ring chunk #%zu (%u MB)", f.chunks.size(), (unsigned)(kChunk >> 20));
	return true;
}
bool ringAlloc(VkDeviceSize size, VkDeviceSize align, RingPos& out, VkDeviceSize reserve = 0)
{
	if (size + reserve > kChunk) return false;
	for (;;)
	{
		if (F->chunk >= F->chunks.size() && !newChunk(*F)) return false;
		Chunk& c = F->chunks[F->chunk];
		VkDeviceSize at = (c.pos + align - 1) / align * align;
		if (at + size + reserve <= c.size)
		{
			c.pos = at + size;
			gSt.ringBytes += size;
			out = {c.buf, at, c.map + at, F->chunk};
			return true;
		}
		F->chunk++;
	}
}

// ---- formats
struct Fmt { VkFormat vk = VK_FORMAT_B8G8R8A8_UNORM; VkComponentMapping swz{}; bool convert = false, bc = false, depth = false, stencil = false, none = false, noFilter = false; };
Fmt fmtOf(uint32_t f)
{
	Fmt t;
	auto sw = [&](VkComponentSwizzle r, VkComponentSwizzle g, VkComponentSwizzle b, VkComponentSwizzle a) { t.swz = {r, g, b, a}; };
	const auto R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, Z = VK_COMPONENT_SWIZZLE_ZERO, O = VK_COMPONENT_SWIZZLE_ONE, I = VK_COMPONENT_SWIZZLE_IDENTITY;
	switch (f)
	{
	case 21: t.vk = VK_FORMAT_B8G8R8A8_UNORM; break;                    // A8R8G8B8: B, G, R, A in memory
	case 22: t.vk = VK_FORMAT_B8G8R8A8_UNORM; sw(I, I, I, O); break;    // X8R8G8B8
	case 23: t.vk = VK_FORMAT_R5G6B5_UNORM_PACK16; break;
	case 25: t.vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; break;
	case 24: t.vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; sw(I, I, I, O); break;
	case 28: t.vk = VK_FORMAT_R8_UNORM; sw(Z, Z, Z, R); break;          // A8
	case 50: t.vk = VK_FORMAT_R8_UNORM; sw(R, R, R, O); break;          // L8
	case 51: t.vk = VK_FORMAT_R8G8_UNORM; sw(R, R, R, G); break;        // A8L8
	case 111: t.vk = VK_FORMAT_R16_SFLOAT; break;
	case 112: t.vk = VK_FORMAT_R16G16_SFLOAT; break;
	case 113: t.vk = VK_FORMAT_R16G16B16A16_SFLOAT; break;
	case 114: t.vk = VK_FORMAT_R32_SFLOAT; t.noFilter = true; break;
	case 115: t.vk = VK_FORMAT_R32G32_SFLOAT; t.noFilter = true; break;
	case 116: t.vk = VK_FORMAT_R32G32B32A32_SFLOAT; t.noFilter = true; break;
	case 0x31545844: t.vk = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; t.bc = true; break;
	case 0x33545844: t.vk = VK_FORMAT_BC2_UNORM_BLOCK; t.bc = true; break;
	case 0x35545844: t.vk = VK_FORMAT_BC3_UNORM_BLOCK; t.bc = true; break;
	case 80: t.vk = VK_FORMAT_D16_UNORM; t.depth = true; break;
	case 71: t.vk = VK_FORMAT_D32_SFLOAT; t.depth = true; break;
	case 75: case 77: case 0x5a544e49: case 0x34324644: case 0x36314644: t.vk = gDepthFmt; t.depth = true; t.stencil = true; break;
	case 0x4c4c554e: t.none = true; break;   // "NULL" render target
	default: t.vk = VK_FORMAT_R8G8B8A8_UNORM; t.convert = true; break;   // expanded to RGBA8 on the CPU (expandLevel)
	}
	if (t.bc && !vkb::handles().bc) { t.bc = false; t.convert = true; t.vk = VK_FORMAT_R8G8B8A8_UNORM; }
	return t;
}

VkImageView makeView(VTex* t, VkImageViewType type, uint32_t level, uint32_t nLevels, uint32_t layer, uint32_t nLayers, VkImageAspectFlags aspect, VkComponentMapping swz)
{
	VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vi.image = t->img; vi.viewType = type; vi.format = t->fmt; vi.components = swz;
	vi.subresourceRange = {aspect, level, nLevels, layer, nLayers};
	VkImageView v = VK_NULL_HANDLE;
	vkOk(vkCreateImageView(D, &vi, nullptr, &v), "vkCreateImageView");
	return v;
}

void beforeWrite(VTex* t, bool whole);
VTex* readOf(VTex* t);
extern std::vector<VTex*> gLwList;
void markRead(VTex* t);
void destroyTex(VTex* t)
{
	if (!t) return;
	beforeWrite(t, true);
	if (t->pendSrc) { t->pendSrc->pendDst = nullptr; t->pendSrc = nullptr; }
	if (t->inLw) { gLwList.erase(std::remove(gLwList.begin(), gLwList.end(), t), gLwList.end()); t->inLw = false; t->lw = nullptr; }
	if (t->fb) { destroyTex(t->fb); t->fb = nullptr; }
	if (t->up) { destroyTex(t->up); t->up = nullptr; }
	VkImageView s = t->sampled; auto att = t->att; VkImage img = t->img; VmaAllocation m = t->mem;
	later([s, att, img, m] {
		if (s) vkDestroyImageView(D, s, nullptr);
		for (auto& kv : att) vkDestroyImageView(D, kv.second, nullptr);
		if (img) vmaDestroyImage(gA, img, m);
	});
	delete t;
}
void destroyBuf(VBuf* b)
{
	if (!b) return;
	VkBuffer buf = b->buf; VmaAllocation m = b->mem;
	later([buf, m] { vmaDestroyBuffer(gA, buf, m); });
	delete b;
}

VTex* createTex(uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t layers, bool cube, bool vol, const Fmt& f, bool rt, VkComponentMapping swz)
{
	VTex* t = new VTex;
	t->fmt = f.vk; t->w = w; t->h = h; t->d = d; t->levels = std::max(1u, levels); t->layers = layers; t->rt = rt;
	t->depth = f.depth; t->stencil = f.stencil; t->noFilter = f.noFilter; t->swz = swz;
	t->aspect = f.depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (f.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
	VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ii.imageType = vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ii.format = f.vk; ii.extent = {w, h, vol ? d : 1}; ii.mipLevels = t->levels; ii.arrayLayers = layers;
	ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
	ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	if (rt) ii.usage |= f.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if (cube) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo ai{};
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	if (!vkOk(vmaCreateImage(gA, &ii, &ai, &t->img, &t->mem, nullptr), "vmaCreateImage"))
	{
		log("vulkan: image %ux%ux%u fmt %d levels %u layers %u rt %d could not be made", w, h, d, (int)f.vk, levels, layers, (int)rt);
		delete t;
		return nullptr;
	}
	t->vtype = cube ? VK_IMAGE_VIEW_TYPE_CUBE : vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
	// sampled: depth only for a depth/stencil image
	t->sampled = makeView(t, t->vtype, 0, t->levels, 0, layers, f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, f.depth ? VkComponentMapping{} : swz);
	return t;
}
VkImageView attView(VTex* t, uint32_t level, uint32_t layer)
{
	uint32_t k = level | layer << 8;
	auto it = t->att.find(k);
	if (it != t->att.end()) return it->second;
	VkImageView v = makeView(t, VK_IMAGE_VIEW_TYPE_2D, level, 1, layer, 1, t->aspect, VkComponentMapping{});
	t->att[k] = v;
	return v;
}

// ---- layouts: one layout per image (all levels and layers); each barrier waits only for the stages that used the
// image in its old layout and blocks only those that use it in the new one (a full barrier drains the whole GPU)
uint32_t gBarriers = 0;
void stagesOf(VkImageLayout l, bool src, VkPipelineStageFlags& st, VkAccessFlags& ac)
{
	switch (l)
	{
	case VK_IMAGE_LAYOUT_UNDEFINED: st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; ac = 0; break;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; ac = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (src ? 0 : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT); break;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		ac = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | (src ? 0 : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT); break;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: st = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; ac = src ? 0 : VK_ACCESS_SHADER_READ_BIT; break;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: st = VK_PIPELINE_STAGE_TRANSFER_BIT; ac = src ? 0 : VK_ACCESS_TRANSFER_READ_BIT; break;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: st = VK_PIPELINE_STAGE_TRANSFER_BIT; ac = VK_ACCESS_TRANSFER_WRITE_BIT; break;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: st = src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; ac = 0; break;
	default: st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; ac = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; break;
	}
}
void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, uint32_t level = 0, uint32_t nLevels = VK_REMAINING_MIP_LEVELS)
{
	VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	VkPipelineStageFlags ss, ds;
	stagesOf(from, true, ss, b.srcAccessMask);
	stagesOf(to, false, ds, b.dstAccessMask);
	b.oldLayout = from; b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img; b.subresourceRange = {aspect, level, nLevels, 0, VK_REMAINING_ARRAY_LAYERS};
	vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
	gBarriers++;
}

// ---- render pass state
// s: pixels of the images per pixel the game means (the 3D drawn scaled); depthUp: a full-size colour target with a
// scaled depth buffer (the interface's phase of the frame): the depth used at full size (upDepth) when a draw needs it
struct Target { VTex* color = nullptr; uint32_t cLevel = 0, cLayer = 0; VTex* depth = nullptr; uint32_t w = 0, h = 0; float s = 1.f; bool depthUp = false; };
bool gInPass = false;
Target gPass;
uint32_t gPassDraws = 0, gPasses = 0, gPassClears = 0;   // draws since the pass began; passes / passes opened by a clear this frame
// ---- frame dump (/sdcard/ra3_vkdump, optionally holding a frame number; default 1800): every render pass of that
// frame saved to /sdcard/ra3_dump/vkNN_*.bmp when it ends, and its draws logged
uint32_t gDumpFrame = 0;
int gDumpPass = 0;
bool dumping()
{
	static const uint32_t f = [] {
		uint32_t n = 0;
		if (FILE* fp = fopen("/sdcard/ra3_vkdump", "r")) { if (fscanf(fp, "%u", &n) != 1 || n < 10) n = 1800; fclose(fp); mkdir("/sdcard/ra3_dump", 0777); log("vulkan: frame %u will be dumped to /sdcard/ra3_dump", n); }
		return n;
	}();
	gDumpFrame = f;
	return f && glr::frameNo() == f;
}
void dumpTarget(VTex* t, uint32_t level, uint32_t layer, const char* what)
{
	if (!t || t->depth || gDumpPass >= 60) return;
	t = readOf(t);
	markRead(t);
	uint32_t w = std::max(1u, t->w >> level), h = std::max(1u, t->h >> level);
	uint32_t bpp = t->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : t->fmt == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : (t->fmt == VK_FORMAT_R16_SFLOAT || t->fmt == VK_FORMAT_R5G6B5_UNORM_PACK16) ? 2 : 4;
	VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bi.size = (VkDeviceSize)w * h * bpp; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo ai{}; ai.usage = VMA_MEMORY_USAGE_AUTO; ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	Dump d; d.w = w; d.h = h; d.fmt = t->fmt;
	if (vmaCreateBuffer(gA, &bi, &ai, &d.buf, &d.mem, nullptr) != VK_SUCCESS) return;
	VkImageLayout l = t->layout;
	barrier(C, t->img, t->aspect, l, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	VkBufferImageCopy c{};
	c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1}; c.imageExtent = {w, h, 1};
	vkCmdCopyImageToBuffer(C, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buf, 1, &c);
	barrier(C, t->img, t->aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l);
	char nm[96];
	snprintf(nm, sizeof nm, "/sdcard/ra3_dump/vk%02d_%s_%ux%u_f%d.bmp", gDumpPass++, what, w, h, (int)t->fmt);
	d.name = nm;
	F->dumps.push_back(d);
}
float hf(uint16_t h)
{
	uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 1023, f;
	if (e == 0) f = s; else if (e == 31) f = s | 0x7f800000u; else f = s | (e - 15 + 127) << 23 | m << 13;
	float r; memcpy(&r, &f, 4); return r;
}
void writeDumps(Frame& f)
{
	for (Dump& d : f.dumps)
	{
		VmaAllocationInfo inf; vmaGetAllocationInfo(gA, d.mem, &inf);
		vmaInvalidateAllocation(gA, d.mem, 0, VK_WHOLE_SIZE);
		const uint8_t* px = (const uint8_t*)inf.pMappedData;
		uint32_t sc = d.w > 1200 ? 2 : 1, ow = d.w / sc, oh = d.h / sc, rowB = (ow * 3 + 3) & ~3u, imgB = rowB * oh;
		std::vector<uint8_t> bmp(54 + imgB, 0);
		auto w32 = [&](size_t o, uint32_t v) { memcpy(&bmp[o], &v, 4); };
		bmp[0] = 'B'; bmp[1] = 'M'; w32(2, 54 + imgB); w32(10, 54); w32(14, 40); w32(18, ow); w32(22, oh); bmp[26] = 1; bmp[28] = 24; w32(34, imgB);
		float lo = 1e30f, hi = -1e30f;
		if (d.fmt == VK_FORMAT_R32_SFLOAT)
			for (uint32_t i = 0; i < d.w * d.h; i++) { float v; memcpy(&v, px + 4 * i, 4); if (v == v && v > -1e20f && v < 1e20f) { lo = std::min(lo, v); hi = std::max(hi, v); } }
		for (uint32_t y = 0; y < oh; y++)
			for (uint32_t x = 0; x < ow; x++)
			{
				size_t i = (size_t)(sc * y) * d.w + sc * x;
				float r = 0, g = 0, b = 0;
				switch (d.fmt)
				{
				case VK_FORMAT_B8G8R8A8_UNORM: b = px[4 * i] / 255.f; g = px[4 * i + 1] / 255.f; r = px[4 * i + 2] / 255.f; break;
				case VK_FORMAT_R8G8B8A8_UNORM: r = px[4 * i] / 255.f; g = px[4 * i + 1] / 255.f; b = px[4 * i + 2] / 255.f; break;
				case VK_FORMAT_R16G16B16A16_SFLOAT: { uint16_t v[4]; memcpy(v, px + 8 * i, 8); r = hf(v[0]); g = hf(v[1]); b = hf(v[2]); break; }
				case VK_FORMAT_R32_SFLOAT: { float v; memcpy(&v, px + 4 * i, 4); r = g = b = hi > lo ? (v - lo) / (hi - lo) : 0.f; break; }
				case VK_FORMAT_R16G16_SFLOAT: { uint16_t v[2]; memcpy(v, px + 4 * i, 4); r = hf(v[0]); g = hf(v[1]); break; }
				default: { uint8_t v = px[4 * i]; r = g = b = v / 255.f; break; }
				}
				uint8_t* o = &bmp[54 + (size_t)(oh - 1 - y) * rowB + x * 3];
				auto cl = [](float v) { return (uint8_t)std::max(0.f, std::min(255.f, v * 255.f)); };
				o[0] = cl(b); o[1] = cl(g); o[2] = cl(r);
			}
		writeWhole(d.name, bmp);
		log("vulkan: dumped %s%s", d.name.c_str(), d.fmt == VK_FORMAT_R32_SFLOAT ? (" (R32F range " + std::to_string(lo) + ".." + std::to_string(hi) + ")").c_str() : "");
		vmaDestroyBuffer(gA, d.buf, d.mem);
	}
	f.dumps.clear();
}

// ---- draw merging (as the OpenGL renderer): consecutive opaque draws of the same mesh with the same shaders,
// textures, states and constants that differ only in their World matrix become one instanced draw. The first one is
// recorded without its draw command; following identical draws only add their World rows (per-instance vertex
// data); anything else recorded first issues it. /sdcard/ra3_nobatch: off.
constexpr uint32_t kBatchMax = 64, kInstBinding = 16;
struct BatchSig
{
	ShaderObj* vs; ShaderObj* ps; Obj* decl; Obj* ib; uint32_t ibVer;
	Obj* vb[16]; uint32_t vbVer[16], off[16], stride[16], freq[16];
	Obj* tex[16]; uint32_t texVer[16];
	Obj* rt; Obj* ds; uint32_t vp[4]; float vpZ[2]; int32_t sc[4];
	uint32_t prim, count, start, minIdx, numV; int32_t base;
};
struct Batch
{
	bool open = false;
	int wreg = -1;
	uint32_t nvs = 0, nps = 0, count = 0, nv = 0, first = 0;
	int32_t vtxOff = 0;
	float* rows = nullptr;   // kBatchMax x 12 floats in the ring
	BatchSig sig;
	uint32_t rs[256], samp[16][16];
	float vsF[256 * 4], psF[224 * 4];
	int32_t vsI[16 * 4], psI[16 * 4], vsB[16], psB[16];
} gBat;
bool batchOn()
{
	static const bool on = [] { bool off = access("/sdcard/ra3_nobatch", F_OK) == 0; log("vulkan: draw merging %s", off ? "off (ra3_nobatch)" : "on"); return !off; }();
	return on;
}
void batchSig(const DrawCall& dc, BatchSig& g)
{
	memset(&g, 0, sizeof g);
	g.vs = dev.vs; g.ps = dev.ps; g.decl = dev.vdecl; g.ib = dev.ib; g.ibVer = dev.ib ? dev.ib->ver : 0;
	for (int i = 0; i < 16; i++)
	{
		const Stream& st = dev.streams[i];
		g.vb[i] = st.vb; g.vbVer[i] = st.vb ? st.vb->ver : 0; g.off[i] = st.offset; g.stride[i] = st.stride; g.freq[i] = st.freq;
		g.tex[i] = dev.tex[i]; g.texVer[i] = dev.tex[i] ? dev.tex[i]->ver : 0;
	}
	g.rt = dev.rt0; g.ds = dev.ds; memcpy(g.vp, dev.vp, sizeof g.vp); memcpy(g.vpZ, dev.vpZ, sizeof g.vpZ); memcpy(g.sc, dev.scissor, sizeof g.sc);
	g.prim = dc.prim; g.count = dc.primCount; g.start = dc.startIndex; g.minIdx = dc.minIndex; g.numV = dc.numVertices; g.base = dc.baseVertex;
}
void batchOpen(const DrawCall& dc, int wreg)
{
	Batch& b = gBat;
	b.open = true; b.wreg = wreg; b.count = 1;
	b.nvs = std::min(256, dev.vs->info.numC); b.nps = dev.ps->info.relC ? 224 : std::min(224, dev.ps->info.numC);
	batchSig(dc, b.sig);
	memcpy(b.rs, dev.rs, sizeof b.rs); memcpy(b.samp, dev.samp, sizeof b.samp);
	memcpy(b.vsF, dev.vsF, 16ull * b.nvs); memcpy(b.psF, dev.psF, 16ull * b.nps);
	memcpy(b.vsI, dev.vsI, sizeof b.vsI); memcpy(b.psI, dev.psI, sizeof b.psI); memcpy(b.vsB, dev.vsB, sizeof b.vsB); memcpy(b.psB, dev.psB, sizeof b.psB);
	memcpy(b.rows, dev.vsF + 4 * wreg, 48);
	gSt.batches++;
}
bool batchAppend(const DrawCall& dc)
{
	Batch& b = gBat;
	if (!b.open || b.count >= kBatchMax) return false;
	BatchSig g;
	batchSig(dc, g);
	int w = b.wreg;
	bool same = !memcmp(&g, &b.sig, sizeof g) && !memcmp(b.rs, dev.rs, sizeof b.rs) && !memcmp(b.samp, dev.samp, sizeof b.samp) &&
		!memcmp(b.vsF, dev.vsF, 16ull * std::min<uint32_t>(w, b.nvs)) &&
		(w + 3 >= (int)b.nvs || !memcmp(b.vsF + 4 * (w + 3), dev.vsF + 4 * (w + 3), 16ull * (b.nvs - w - 3))) &&
		!memcmp(b.psF, dev.psF, 16ull * b.nps) &&
		!memcmp(b.vsI, dev.vsI, sizeof b.vsI) && !memcmp(b.psI, dev.psI, sizeof b.psI) && !memcmp(b.vsB, dev.vsB, sizeof b.vsB) && !memcmp(b.psB, dev.psB, sizeof b.psB);
	if (!same) return false;
	memcpy(b.rows + 12 * b.count, dev.vsF + 4 * w, 48);
	b.count++;
	gSt.batched++;
	return true;
}
// the merged draw's command, before anything else is recorded
void flushBatch()
{
	if (!gBat.open) return;
	gBat.open = false;
	vkCmdDrawIndexed(C, gBat.nv, gBat.count, gBat.first, gBat.vtxOff, 0);
}

void endPass()
{
	flushBatch();
	if (!gInPass) return;
	pEndRendering(C);
	gInPass = false;
	if (F->nPassQ & 1)
	{
		vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, F->passQ, F->nPassQ++);
		char b[24]; snprintf(b, sizeof b, " %u draws", gPassDraws); F->passNames.back() += b;
	}
	if (dumping()) dumpTarget(gPass.color, gPass.cLevel, gPass.cLayer, "pass");
}
// ---- store ops (PassStore): which pass results are never read
std::vector<VTex*> gLwList;   // images whose last writing pass has not been read since
// the first use of an image in a frame: a whole clear (or overwrite) continues its streak, anything else ends it
void noteUse(VTex* t, bool whole)
{
	if (t->useFrame == (uint32_t)gSerial) return;
	t->useFrame = (uint32_t)gSerial;
	if (t->predicted && !whole) gSt.storeMisses++;   // its store was dropped, then it was read: one frame of wrong contents
	t->predicted = false;
	t->clrStreak = whole ? t->clrStreak + 1 : 0;
}
void markRead(VTex* t)
{
	if (!t) return;
	noteUse(t, false);
	t->lw = nullptr;   // the last pass keeps its STORE
}
// the next use overwrites (depth / stencil: which of the two): the last pass need not store it
void overwrite(VTex* t, bool depth = true, bool stencil = true)
{
	if (!t) return;
	bool whole = !t->depth || (depth && (stencil || !t->stencil));
	noteUse(t, whole);
	if (t->lw && !t->lw->sealed)
	{
		if (!t->depth) { t->lw->c = VK_ATTACHMENT_STORE_OP_DONT_CARE; gSt.storesDropped++; }
		else
		{
			if (depth) { t->lw->d = VK_ATTACHMENT_STORE_OP_DONT_CARE; gSt.storesDropped++; }
			if (stencil || !t->stencil) t->lw->s = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		}
	}
	t->lw = nullptr;
}
void setLastWrite(VTex* t, PassStore* ps)
{
	t->lw = ps;
	if (ps && !t->inLw) { t->inLw = true; gLwList.push_back(t); }
}
// the frame is handed to the recording thread: depth images whose every frame starts with a clear (30 in a row) drop
// the last pass's store; then nothing changes any more
void sealStores(bool frameEnd)
{
	for (VTex* t : gLwList)
	{
		if (frameEnd && t->lw && !t->lw->sealed && t->depth && t->clrStreak >= 30)
		{
			t->lw->d = VK_ATTACHMENT_STORE_OP_DONT_CARE; t->lw->s = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			t->predicted = true; gSt.storesPredicted++;
		}
		t->lw = nullptr; t->inLw = false;
	}
	gLwList.clear();
	if (F) for (auto& ps : F->stores) ps.sealed = true;
}
void sealOnPublish() { sealStores(false); }

void flushClear(VTex* t);
void toLayout(VTex* t, VkImageLayout l)
{
	if (l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_GENERAL) markRead(t);
	if (t->pendClr && l != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && l != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) flushClear(t);
	if (t->layout == l) return;
	endPass();
	barrier(C, t->img, t->aspect, t->layout, l);
	t->layout = l;
}

// a pending clear done on its own (the image is read before anything is drawn into it)
uint32_t gClearFlushes = 0;
void flushClear(VTex* t)
{
	if (!t->pendClr) return;
	endPass();
	if (!t->depth || ((t->pendClr & 2) && ((t->pendClr & 4) || !t->stencil))) overwrite(t, (t->pendClr & 2) != 0, (t->pendClr & 4) != 0); else markRead(t);
	VkImageLayout al = t->depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	if (t->layout != al) { barrier(C, t->img, t->aspect, t->layout, al); t->layout = al; }
	VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, st{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	a.imageView = attView(t, 0, 0); a.imageLayout = al; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	st = a;
	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, {t->w, t->h}}; ri.layerCount = 1;
	if (t->depth)
	{
		a.loadOp = (t->pendClr & 2) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD; a.clearValue = t->pendDS;
		st.loadOp = (t->pendClr & 4) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD; st.clearValue = t->pendDS;
		ri.pDepthAttachment = &a;
		if (t->stencil) ri.pStencilAttachment = &st;
	}
	else { a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.clearValue = t->pendColor; ri.colorAttachmentCount = 1; ri.pColorAttachments = &a; }
	pBeginRendering(C, &ri);
	pEndRendering(C);
	t->pendClr = 0;
	t->useSerial = gSerial;
	gClearFlushes++;
}

// ---- back buffer
VTex* gBack = nullptr;
VTex* gBackDepth = nullptr;
// The 3D drawn at a share of the screen's resolution, the interface at full resolution (launcher: render resolution with
// the Vulkan renderer): targets of the screen's size are made scaled (the back buffer has a scaled twin, gBackLow); the
// first interface draw of a frame (or its end) upscales the back buffer's picture into the full-size one, and the rest of
// the frame draws there (gUiSerial: the frame in that phase)
float gSS = 1.f;
VTex* gBackLow = nullptr;
uint64_t gUiSerial = 0;
uint32_t scaledLen(uint32_t v) { return std::max(2u, (uint32_t)lroundf(v * gSS) & ~1u); }
bool uiPhase() { return gSS >= 1.f || gUiSerial == gSerial; }
float gSS_() { return gSS; }
void ensureBack()
{
	if (gBack && gBack->w == backW && gBack->h == backH) return;
	endPass();
	destroyTex(gBack); destroyTex(gBackDepth); destroyTex(gBackLow); gBackLow = nullptr;
	float sc = rt::config.sceneScale;
	gSS = sc >= 0.25f && sc < 0.999f ? sc : 1.f;
	Fmt c; c.vk = VK_FORMAT_B8G8R8A8_UNORM;
	Fmt d; d.vk = gDepthFmt; d.depth = true; d.stencil = true;
	gBack = createTex(backW, backH, 1, 1, 1, false, false, c, true, VkComponentMapping{});
	if (gSS < 1.f)
	{
		gBackLow = createTex(scaledLen(backW), scaledLen(backH), 1, 1, 1, false, false, c, true, VkComponentMapping{});
		gBackDepth = createTex(scaledLen(backW), scaledLen(backH), 1, 1, 1, false, false, d, true, VkComponentMapping{});
		if (gBackLow) gBackLow->ss = gSS;
		if (gBackDepth) gBackDepth->ss = gSS;
		if (!gBackLow || !gBackDepth) { destroyTex(gBackLow); destroyTex(gBackDepth); gBackLow = nullptr; gSS = 1.f; gBackDepth = createTex(backW, backH, 1, 1, 1, false, false, d, true, VkComponentMapping{}); }
	}
	else gBackDepth = createTex(backW, backH, 1, 1, 1, false, false, d, true, VkComponentMapping{});
	if (gSS < 1.f) log("vulkan: back buffer %ux%u, the 3D drawn at %ux%u (%.0f%%), the interface at full size", backW, backH, gBackLow->w, gBackLow->h, gSS * 100.f);
	else log("vulkan: back buffer %ux%u", backW, backH);
}

// ---- textures of the game
Obj* texOwner(Obj* o) { if (o->iface == ISurface && o->parent) if (Obj* p = objectAt(o->parent)) return p; return o; }
bool isBack(Obj* rt) { return !rt || rt == gBackBuffer; }

void upload(Obj* o, VTex* t, const Fmt& f)
{
	// staging: every level and face of the guest copy (DXT as BC, the "convert" formats expanded to RGBA8)
	struct Reg { VkDeviceSize off; uint32_t level, layer, w, h, d; };
	std::vector<Reg> regs;
	std::vector<uint8_t> tmp;
	VkDeviceSize total = 0;
	auto lvl = [&](uint32_t l, uint32_t& w, uint32_t& h, uint32_t& d) { w = std::max(1u, o->w >> l); h = std::max(1u, o->h >> l); d = std::max(1u, o->d >> l); };
	for (uint32_t fc = 0; fc < o->faces; fc++)
		for (uint32_t l = 0; l < o->levels; l++)
		{
			uint32_t w, h, d; lvl(l, w, h, d);
			VkDeviceSize sz = f.convert ? (VkDeviceSize)w * h * d * 4 : (VkDeviceSize)levelBytes(o->fmt, w, h) * d;
			total = (total + 15) & ~(VkDeviceSize)15;
			regs.push_back({total, l, fc, w, h, d});
			total += sz;
		}
	// staging: the frame's ring for anything up to 4 MB (the shroud and other textures the game rewrites every
	// frame), a buffer of its own for bigger ones
	VkBuffer sb = VK_NULL_HANDLE; VmaAllocation sm = VK_NULL_HANDLE;
	uint8_t* map = nullptr;
	VkDeviceSize base = 0;
	RingPos rp;
	if (total <= (4u << 20) && ringAlloc(std::max<VkDeviceSize>(total, 16), 16, rp)) { sb = rp.buf; base = rp.off; map = rp.ptr; }
	else
	{
		VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bi.size = std::max<VkDeviceSize>(total, 16); bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		VmaAllocationCreateInfo ai{};
		ai.usage = VMA_MEMORY_USAGE_AUTO; ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo inf;
		if (!vkOk(vmaCreateBuffer(gA, &bi, &ai, &sb, &sm, &inf), "staging buffer")) return;
		map = (uint8_t*)inf.pMappedData;
	}
	std::vector<VkBufferImageCopy> copies;
	for (auto& r : regs)
	{
		const uint8_t* src = (const uint8_t*)guest::host(o->data + o->levelOff[r.layer * o->levels + r.level]);
		if (f.convert)
		{
			size_t slice = (size_t)levelBytes(o->fmt, r.w, r.h);
			for (uint32_t z = 0; z < r.d; z++)
			{
				expandLevel(o->fmt, src + z * slice, r.w, r.h, tmp);
				memcpy(map + r.off + (size_t)z * r.w * r.h * 4, tmp.data(), (size_t)r.w * r.h * 4);
			}
		}
		else memcpy(map + r.off, src, (size_t)levelBytes(o->fmt, r.w, r.h) * r.d);
		VkBufferImageCopy c{};
		c.bufferOffset = base + r.off;
		c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, r.level, r.layer, 1};
		c.imageExtent = {r.w, r.h, r.d};
		copies.push_back(c);
	}
	if (!F->upUsed)
	{
		VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(F->up, &b);
		F->upUsed = true;
	}
	barrier(F->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	vkCmdCopyBufferToImage(F->up, sb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)copies.size(), copies.data());
	barrier(F->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	if (sm) later([sb, sm] { vmaDestroyBuffer(gA, sb, sm); });
	gSt.texUploads++; gSt.uploadBytes += total;
}

VTex* ensureTex(Obj* o0)
{
	Obj* o = texOwner(o0);
	o->lastUse = o0->lastUse = glr::frameNo();
	if (o->iface == ISurface && !o->rtTex && o->levelOff.empty()) o->rtTex = true;   // stand-alone surface: only as an attachment
	VTex* t = (VTex*)o->vk;
	Fmt f = fmtOf(o->fmt);
	if (f.none) return nullptr;
	if (!t)
	{
		bool cube = o->iface == ICube, vol = o->iface == IVolume;
		Fmt cf = f;
		if (o->rtTex && !f.depth && (f.convert || f.bc)) { cf.vk = VK_FORMAT_B8G8R8A8_UNORM; cf.convert = cf.bc = false; }
		if (backW) ensureBack();
		bool scaled = gSS < 1.f && o->rtTex && !cube && !vol && o->levels == 1 && o->w == backW && o->h == backH;   // the 3D's targets
		t = createTex(scaled ? scaledLen(o->w) : o->w, scaled ? scaledLen(o->h) : o->h, o->d, o->levels, cube ? 6 : 1, cube, vol, cf, o->rtTex, f.swz);
		if (!t) return nullptr;
		if (scaled) t->ss = gSS;
		o->vk = t;
		if (o->rtTex) t->ver = o->ver;
	}
	if (!o->rtTex && t->ver != o->ver && o->data)
	{
		if (t->useSerial == gSerial)
		{
			// this frame already draws with the old contents: a new image for the new ones
			VTex* n = createTex(t->w, t->h, t->d, t->levels, t->layers, t->vtype == VK_IMAGE_VIEW_TYPE_CUBE, t->vtype == VK_IMAGE_VIEW_TYPE_3D, f, false, f.swz);
			if (n) { destroyTex(t); t = n; o->vk = t; }
		}
		upload(o, t, f);
		t->ver = o->ver;
	}
	return t;
}

VBuf* ensureBuf(Obj* o, VkBufferUsageFlags usage)
{
	o->lastUse = glr::frameNo();
	VBuf* b = (VBuf*)o->vk;
	if (b && b->size < o->size) { destroyBuf(b); b = nullptr; o->vk = nullptr; }
	auto make = [&]() -> VBuf* {
		VBuf* n = new VBuf;
		VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bi.size = std::max(16u, o->size); bi.usage = usage;
		VmaAllocationCreateInfo ai{};
		ai.usage = VMA_MEMORY_USAGE_AUTO; ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo inf;
		if (!vkOk(vmaCreateBuffer(gA, &bi, &ai, &n->buf, &n->mem, &inf), "buffer")) { delete n; return nullptr; }
		n->map = (uint8_t*)inf.pMappedData; n->size = std::max(16u, o->size);
		return n;
	};
	if (!b) { b = make(); if (!b) return nullptr; o->vk = b; b->ver = 0; }
	if (b->ver != o->ver && o->data)
	{
		bool inFlight = b->useSerial > gDone;
		if (inFlight)
		{
			VBuf* n = make();
			if (n) { destroyBuf(b); b = n; o->vk = b; o->dirtyLo = 0xffffffffu; gSt.renames++; gSt.renameBytes += o->size; }
		}
		const uint8_t* src = (const uint8_t*)guest::host(o->data);
		if (!inFlight && b->ver && o->dirtyLo < o->dirtyHi && o->dirtyHi <= o->size) { memcpy(b->map + o->dirtyLo, src + o->dirtyLo, o->dirtyHi - o->dirtyLo); gSt.copyBytes += o->dirtyHi - o->dirtyLo; }
		else { memcpy(b->map, src, o->size); gSt.copyBytes += o->size; }
		vmaFlushAllocation(gA, b->mem, 0, VK_WHOLE_SIZE);
		o->dirtyLo = 0xffffffffu; o->dirtyHi = 0;
		b->ver = o->ver;
	}
	b->useSerial = gSerial;
	return b;
}

// ---- dummy textures for samplers without one
VTex* gDummy[3] = {};   // 2D, cube, 3D
void makeDummies()
{
	Fmt f; f.vk = VK_FORMAT_R8G8B8A8_UNORM;
	for (int k = 0; k < 3; k++)
	{
		gDummy[k] = createTex(1, 1, 1, 1, k == 1 ? 6 : 1, k == 1, k == 2, f, false, VkComponentMapping{});
		if (!gDummy[k]) continue;
		VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bi.size = 64; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		VmaAllocationCreateInfo ai{}; ai.usage = VMA_MEMORY_USAGE_AUTO; ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VkBuffer sb; VmaAllocation sm; VmaAllocationInfo inf;
		if (vmaCreateBuffer(gA, &bi, &ai, &sb, &sm, &inf) != VK_SUCCESS) continue;
		for (int i = 0; i < 6; i++) ((uint32_t*)inf.pMappedData)[i] = 0xff000000u;   // black, opaque (as OpenGL)
		if (!F->upUsed) { VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(F->up, &b); F->upUsed = true; }
		barrier(F->up, gDummy[k]->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkBufferImageCopy c{};
		c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, k == 1 ? 6u : 1u}; c.imageExtent = {1, 1, 1};
		vkCmdCopyBufferToImage(F->up, sb, gDummy[k]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
		barrier(F->up, gDummy[k]->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		gDummy[k]->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		later([sb, sm] { vmaDestroyBuffer(gA, sb, sm); });
	}
	// a vertex buffer for shader inputs the vertex layout does not have: (0, 0, 0, 1) as OpenGL's constant attribute
}
VkBuffer gZeroVb = VK_NULL_HANDLE; VmaAllocation gZeroVbMem = VK_NULL_HANDLE;

// ---- samplers
std::unordered_map<uint64_t, VkSampler> gSamplers;
VkSamplerAddressMode addr(uint32_t a)
{
	switch (a) { case 2: case 5: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; default: return VK_SAMPLER_ADDRESS_MODE_REPEAT; }
}
VkSampler sampler(const uint32_t* s, bool hasMips, bool noFilter)
{
	uint32_t mag = s[5], mn = s[6], mip = s[7];
	const vkb::Handles& H = vkb::handles();
	float aniso = 1.f;
	if (!noFilter && H.aniso && H.maxAniso > 1.f && (mn == 3 || mag == 3)) aniso = std::max(1.f, std::min((float)std::max(1u, s[10]), H.maxAniso));
	bool border = s[1] == 4 || s[2] == 4 || s[3] == 4;
	uint32_t bc = border ? s[4] : 0;
	VkBorderColor bcol = (bc >> 24) < 128 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : (bc & 0xffffff) >= 0x808080 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
	uint64_t key = (uint64_t)(s[1] & 7) | (uint64_t)(s[2] & 7) << 3 | (uint64_t)(s[3] & 7) << 6 | (uint64_t)(mag & 3) << 9 | (uint64_t)(mn & 3) << 11 | (uint64_t)(mip & 3) << 13 |
		(uint64_t)hasMips << 15 | (uint64_t)noFilter << 16 | (uint64_t)bcol << 17 | (uint64_t)(aniso * 4.f) << 24;
	auto it = gSamplers.find(key);
	if (it != gSamplers.end()) return it->second;
	VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	si.magFilter = (noFilter || mag == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	si.minFilter = (noFilter || mn == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	si.mipmapMode = (noFilter || mip != 2) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
	si.addressModeU = addr(s[1]); si.addressModeV = addr(s[2]); si.addressModeW = addr(s[3]);
	si.anisotropyEnable = aniso > 1.f; si.maxAnisotropy = aniso;
	si.minLod = 0.f; si.maxLod = (!hasMips || mip == 0) ? 0.f : VK_LOD_CLAMP_NONE;
	si.borderColor = bcol;
	VkSampler sm = VK_NULL_HANDLE;
	vkOk(vkCreateSampler(D, &si, nullptr, &sm), "vkCreateSampler");
	gSamplers[key] = sm;
	return sm;
}

// ---- shaders and pipelines
uint64_t fnv(const void* d, size_t n, uint64_t h = 1469598103934665603ull)
{
	const uint8_t* p = (const uint8_t*)d;
	for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
	return h;
}
std::unordered_map<uint64_t, VkShaderModule> gModules;
VkShaderModule module(const std::string& src, bool vertex, uint64_t key)
{
	auto it = gModules.find(key);
	if (it != gModules.end()) return it->second;
	std::vector<uint32_t> spv;
	std::string err;
	VkShaderModule m = VK_NULL_HANDLE;
	if (vksh::compile(src, vertex, spv, err))
	{
		VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		ci.codeSize = spv.size() * 4; ci.pCode = spv.data();
		vkOk(vkCreateShaderModule(D, &ci, nullptr, &m), "vkCreateShaderModule");
	}
	else { static int n = 0; if (n++ < 5) log("vulkan: shader does not compile: %s\n%s", err.c_str(), src.c_str()); }
	gModules[key] = m;
	return m;
}
// instLoc (merged draws): the World rows come from per-instance attributes at these three locations instead
VkShaderModule vsModule(ShaderObj* vs, uint32_t intMask, uint32_t uintMask, int worldReg, const int* instLoc = nullptr)
{
	uint64_t k = (vs->hash * 31 + 1) ^ ((uint64_t)intMask << 20) * 0x9e3779b97f4a7c15ull ^ ((uint64_t)uintMask << 40) * 0xc2b2ae3d27d4eb4full ^ (uint64_t)(worldReg + 2) * 0xff51afd7ed558ccdull;
	if (instLoc) k ^= 0x2545f4914f6cdd1dull * (uint64_t)(1 + instLoc[0] + 16 * instLoc[1] + 256 * instLoc[2]);
	auto it = gModules.find(k);
	if (it != gModules.end()) return it->second;
	std::string src = shdr::composeVk(vs->info, nullptr, false, intMask, uintMask, worldReg);
	if (instLoc)
	{
		size_t m = src.find("void main()");
		if (m == std::string::npos) { gModules[k] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
		std::string head = src.substr(0, m), body = src.substr(m);
		for (int j = 0; j < 3; j++)
		{
			std::string from = "u_w" + std::to_string(j), to = "i_w" + std::to_string(j);
			for (size_t at = body.find(from); at != std::string::npos; at = body.find(from, at + to.size())) body.replace(at, from.size(), to);
			head += "layout(location = " + std::to_string(instLoc[j]) + ") in vec4 " + to + ";\n";
		}
		src = head + body;
	}
	return module(src, true, k);
}
// three attribute locations (0..15) the vertex shader does not read, for the per-instance World rows; false: none
bool instLocsOf(ShaderObj* vs, int loc[3])
{
	uint32_t used = 0;
	for (auto& kv : vs->info.inputs) if (kv.second >= 0 && kv.second < 16) used |= 1u << kv.second;
	int n = 0;
	for (int l = 15; l >= 0 && n < 3; l--) if (!(used >> l & 1)) loc[n++] = l;
	return n == 3;
}
// register of a vertex shader's World matrix (three rows, from its constant table), -1 none (as the OpenGL renderer)
int worldRegOf(ShaderObj* vs)
{
	if (vs->info.worldReg == -2)
	{
		vs->info.worldReg = -1;
		if (!vs->info.relC)
			for (auto& c : vs->info.ctab)
				if (c.regSet == 2 && c.name == "World" && c.regCount == 3) { vs->info.worldReg = (int)c.regIndex; break; }
	}
	return vs->info.worldReg;
}
bool gScaled = false;   // the GPU reads USCALED/SSCALED vertex formats
struct PairKey { ShaderObj* ps; ShaderObj* vs; int flags; bool operator==(const PairKey& o) const { return ps == o.ps && vs == o.vs && flags == o.flags; } };
struct PairHash { size_t operator()(const PairKey& k) const { return std::hash<void*>()(k.ps) * 31 ^ std::hash<void*>()(k.vs) ^ (size_t)k.flags; } };
std::unordered_map<PairKey, VkShaderModule, PairHash> gPsPair;
float gSS_();
VkShaderModule psModuleSlow(ShaderObj* ps, ShaderObj* vs, bool precise, bool fcScaled);
// fcScaled: drawn into a scaled target: the pixel position (vPos) given in the game's pixels
VkShaderModule psModule(ShaderObj* ps, ShaderObj* vs, bool precise, bool fcScaled = false)
{
	int fl = (precise ? 1 : 0) | (fcScaled ? 2 : 0);
	auto it = gPsPair.find({ps, vs, fl});
	if (it != gPsPair.end()) return it->second;
	VkShaderModule m = psModuleSlow(ps, vs, precise, fcScaled);
	gPsPair[{ps, vs, fl}] = m;
	return m;
}
VkShaderModule psModuleSlow(ShaderObj* ps, ShaderObj* vs, bool precise, bool fcScaled)
{
	uint64_t k = ps->hash * 31 + 2;
	for (auto& n : vs->info.outputs) k = fnv(n.data(), n.size(), k);
	if (precise) k ^= 0x5bd1e9955bd1e995ull;
	if (fcScaled) k ^= 0x2545f4914f6cdd1dull + (uint64_t)lroundf(gSS_() * 1000.f);
	auto it = gModules.find(k);
	if (it != gModules.end()) return it->second;
	std::string src = shdr::composeVk(ps->info, &vs->info.outputs, precise);
	if (fcScaled)
	{
		const std::string from = "vec4 vPos = vec4(gl_FragCoord.xy, 0.0, 0.0);";
		size_t at = src.find(from);
		char to[96];
		snprintf(to, sizeof to, "vec4 vPos = vec4(gl_FragCoord.xy * %.6f, 0.0, 0.0);", 1.0 / gSS_());
		if (at != std::string::npos) src.replace(at, from.size(), to);
	}
	return module(src, false, k);
}

VkFormat attrFormat(uint8_t type)
{
	switch (type)
	{
	case 0: return VK_FORMAT_R32_SFLOAT; case 1: return VK_FORMAT_R32G32_SFLOAT; case 2: return VK_FORMAT_R32G32B32_SFLOAT; case 3: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case 4: return VK_FORMAT_B8G8R8A8_UNORM;   // D3DCOLOR: the hardware swaps red and blue (no u_bgra swizzle)
	case 5: return gScaled ? VK_FORMAT_R8G8B8A8_USCALED : VK_FORMAT_R8G8B8A8_UINT;
	case 6: return gScaled ? VK_FORMAT_R16G16_SSCALED : VK_FORMAT_R16G16_SINT;
	case 7: return gScaled ? VK_FORMAT_R16G16B16A16_SSCALED : VK_FORMAT_R16G16B16A16_SINT;
	case 8: return VK_FORMAT_R8G8B8A8_UNORM; case 9: return VK_FORMAT_R16G16_SNORM; case 10: return VK_FORMAT_R16G16B16A16_SNORM;
	case 11: return VK_FORMAT_R16G16_UNORM; case 12: return VK_FORMAT_R16G16B16A16_UNORM;
	case 13: return gScaled ? VK_FORMAT_A2B10G10R10_USCALED_PACK32 : VK_FORMAT_A2B10G10R10_UINT_PACK32; case 14: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
	case 15: return VK_FORMAT_R16G16_SFLOAT; case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;
	}
	return VK_FORMAT_UNDEFINED;
}
VkBlendFactor blendFactor(uint32_t b, bool alpha)
{
	switch (b)
	{
	case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE; case 3: return VK_BLEND_FACTOR_SRC_COLOR; case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case 5: return VK_BLEND_FACTOR_SRC_ALPHA; case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; case 7: return VK_BLEND_FACTOR_DST_ALPHA; case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case 9: return VK_BLEND_FACTOR_DST_COLOR; case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; case 11: return alpha ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	case 12: return VK_BLEND_FACTOR_SRC_ALPHA; case 13: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; default: return VK_BLEND_FACTOR_ONE;
	}
}
VkBlendOp blendOp(uint32_t o) { switch (o) { case 2: return VK_BLEND_OP_SUBTRACT; case 3: return VK_BLEND_OP_REVERSE_SUBTRACT; case 4: return VK_BLEND_OP_MIN; case 5: return VK_BLEND_OP_MAX; default: return VK_BLEND_OP_ADD; } }
VkCompareOp cmpOp(uint32_t f) { switch (f) { case 1: return VK_COMPARE_OP_NEVER; case 2: return VK_COMPARE_OP_LESS; case 3: return VK_COMPARE_OP_EQUAL; case 4: return VK_COMPARE_OP_LESS_OR_EQUAL; case 5: return VK_COMPARE_OP_GREATER; case 6: return VK_COMPARE_OP_NOT_EQUAL; case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL; default: return VK_COMPARE_OP_ALWAYS; } }
VkStencilOp stOp(uint32_t o) { switch (o) { case 2: return VK_STENCIL_OP_ZERO; case 3: return VK_STENCIL_OP_REPLACE; case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP; case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP; case 6: return VK_STENCIL_OP_INVERT; case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP; case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP; default: return VK_STENCIL_OP_KEEP; } }
VkPrimitiveTopology topo(uint32_t p) { switch (p) { case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST; case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST; case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; } }
int topoClass(uint32_t p) { return p == 1 ? 0 : (p == 2 || p == 3) ? 1 : 2; }

// ---- vertex formats the GPU cannot fetch (Adreno has no USCALED/SSCALED): the stream is rewritten on the CPU with
// every element as four floats, as Direct3D expands them
float h2f(uint16_t h)
{
	uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 1023, f;
	if (e == 0) { if (!m) f = s; else { e = 127 - 15 + 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; f = s | e << 23 | m << 13; } }
	else if (e == 31) f = s | 0x7f800000u | m << 13;
	else f = s | (e - 15 + 127) << 23 | m << 13;
	float r; memcpy(&r, &f, 4); return r;
}
uint32_t attrBytes(uint8_t t)
{
	static const uint8_t n[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};
	return t < 17 ? n[t] : 0;
}
void decodeAttr(uint8_t t, const uint8_t* p, float* o)
{
	o[0] = o[1] = o[2] = 0.f; o[3] = 1.f;
	switch (t)
	{
	case 0: case 1: case 2: case 3: memcpy(o, p, 4 * (t + 1)); break;
	case 4: o[0] = p[2] / 255.f; o[1] = p[1] / 255.f; o[2] = p[0] / 255.f; o[3] = p[3] / 255.f; break;   // D3DCOLOR
	case 5: for (int i = 0; i < 4; i++) o[i] = p[i]; break;
	case 6: case 7: { int16_t v[4]; memcpy(v, p, t == 6 ? 4 : 8); for (int i = 0; i < (t == 6 ? 2 : 4); i++) o[i] = v[i]; break; }
	case 8: for (int i = 0; i < 4; i++) o[i] = p[i] / 255.f; break;
	case 9: case 10: { int16_t v[4]; memcpy(v, p, t == 9 ? 4 : 8); for (int i = 0; i < (t == 9 ? 2 : 4); i++) o[i] = std::max(-1.f, v[i] / 32767.f); break; }
	case 11: case 12: { uint16_t v[4]; memcpy(v, p, t == 11 ? 4 : 8); for (int i = 0; i < (t == 11 ? 2 : 4); i++) o[i] = v[i] / 65535.f; break; }
	case 13: { uint32_t v; memcpy(&v, p, 4); o[0] = (float)(v & 1023); o[1] = (float)((v >> 10) & 1023); o[2] = (float)((v >> 20) & 1023); o[3] = 1.f; break; }
	case 14: { uint32_t v; memcpy(&v, p, 4); for (int i = 0; i < 3; i++) { int x = (int)((v >> (10 * i)) & 1023); if (x & 512) x -= 1024; o[i] = std::max(-1.f, x / 511.f); } o[3] = 1.f; break; }
	case 15: case 16: { uint16_t v[4]; memcpy(v, p, t == 15 ? 4 : 8); for (int i = 0; i < (t == 15 ? 2 : 4); i++) o[i] = h2f(v[i]); break; }
	}
}
// elements of one stream rewritten as float4s: `nEl` elements (types, source offsets)
struct ConvLayout { uint32_t n = 0; uint8_t type[16] = {}; uint16_t off[16] = {}; };   // no padding: hashed as bytes
void convertVerts(const ConvLayout& cl, const uint8_t* src, uint32_t srcStride, uint32_t count, float* dst)
{
	gSt.convVerts += count;
	for (uint32_t v = 0; v < count; v++, src += srcStride)
		for (uint32_t k = 0; k < cl.n; k++, dst += 4) decodeAttr(cl.type[k], src + cl.off[k], dst);
}
struct ConvBuf { uint32_t ver = 0; uint64_t key = 0; VBuf* buf = nullptr; };
std::map<std::pair<Obj*, uint32_t>, ConvBuf> gConv;   // (buffer, stream offset modulo the stride) -> its float copy

struct VtxLayout
{
	uint32_t nAttr = 0, nBind = 0;
	VkVertexInputAttributeDescription attr[20];
	VkVertexInputBindingDescription bind[18];
};
struct PipeKey
{
	VkShaderModule vs, ps;
	uint64_t vtx;
	uint32_t blend[7], colorMask;
	VkFormat cf, df;
	int topo;
	bool hasStencil;
};
std::unordered_map<uint64_t, VkPipeline> gPipes;
VkPipeline pipeline(const PipeKey& k, const VtxLayout& vl)
{
	uint64_t h = fnv(&k, sizeof k);
	auto it = gPipes.find(h);
	if (it != gPipes.end()) return it->second;
	VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = k.vs; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = k.ps; st[1].pName = "main";
	VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vi.vertexBindingDescriptionCount = vl.nBind; vi.pVertexBindingDescriptions = vl.bind;
	vi.vertexAttributeDescriptionCount = vl.nAttr; vi.pVertexAttributeDescriptions = vl.attr;
	VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = k.topo == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k.topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1; vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.f;
	// Direct3D's front faces are clockwise on screen, and the frame is laid out as on screen: clockwise in Vulkan's
	// framebuffer too. Static state: the Adreno driver ignored the dynamic front face (the ground, a single-sided
	// surface, was culled away until the static default was the right one)
	rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
	VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	ds.minDepthBounds = 0.f; ds.maxDepthBounds = 1.f;
	VkPipelineColorBlendAttachmentState ba{};
	ba.blendEnable = k.blend[0] != 0;
	ba.srcColorBlendFactor = (VkBlendFactor)k.blend[1]; ba.dstColorBlendFactor = (VkBlendFactor)k.blend[2]; ba.colorBlendOp = (VkBlendOp)k.blend[3];
	ba.srcAlphaBlendFactor = (VkBlendFactor)k.blend[4]; ba.dstAlphaBlendFactor = (VkBlendFactor)k.blend[5]; ba.alphaBlendOp = (VkBlendOp)k.blend[6];
	ba.colorWriteMask = k.colorMask;
	VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = k.cf != VK_FORMAT_UNDEFINED ? 1 : 0; cb.pAttachments = &ba;
	const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
		VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
	VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dy.dynamicStateCount = sizeof dyn / sizeof dyn[0]; dy.pDynamicStates = dyn;
	VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	ri.colorAttachmentCount = cb.attachmentCount; ri.pColorAttachmentFormats = &k.cf;
	ri.depthAttachmentFormat = k.df; ri.stencilAttachmentFormat = k.hasStencil ? k.df : VK_FORMAT_UNDEFINED;
	VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	pi.pNext = &ri;
	pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
	pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &ds; pi.pColorBlendState = &cb; pi.pDynamicState = &dy;
	pi.layout = gLayout;
	VkPipeline p = VK_NULL_HANDLE;
	vkOk(vkCreateGraphicsPipelines(D, gPipeCache, 1, &pi, nullptr, &p), "vkCreateGraphicsPipelines");
	gPipes[h] = p;
	gNewPipes++; gSt.newPipes++;
	static int n = 0;
	if (n++ < 6 || gPipes.size() % 100 == 0) log("vulkan: %zu pipelines", gPipes.size());
	return p;
}

std::string pipeCachePath() { return rt::config.dataRoot + "/vkpipelines.bin"; }
void savePipeCache()
{
	size_t n = 0;
	if (vkGetPipelineCacheData(D, gPipeCache, &n, nullptr) != VK_SUCCESS || !n) return;
	std::vector<uint8_t> d(n);
	if (vkGetPipelineCacheData(D, gPipeCache, &n, d.data()) != VK_SUCCESS) return;
	d.resize(n);
	writeWhole(pipeCachePath(), d);
	log("vulkan: pipeline cache saved (%zu pipelines, %zu KB)", gPipes.size(), n >> 10);
	gNewPipes = 0;
}

// ---- command buffer state (dynamic state, bindings), reset at the start of a frame
struct CmdState
{
	bool valid = false;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkViewport vp{}; VkRect2D sc{};
	float blendC[4]; uint32_t cull, topo, dTest, dWrite, dCmp, sTest, sOps[4], sMaskR, sMaskW, sRef, biasOn; float bias[2];
	Push push; bool pushValid = false;
	VkDescriptorSet constSet = VK_NULL_HANDLE; uint32_t constOff[2] = {~0u, ~0u};
	VkDescriptorSet texSet = VK_NULL_HANDLE;
	VkImageView texViews[16]; VkSampler texSamp[16]; uint32_t texMask = 0;
};
CmdState S;

// constants: the last block written per stage, reused when the next draw's is the same
struct ConstCache { std::vector<uint8_t> data; VkDeviceSize off = 0; size_t chunk = ~(size_t)0; };
ConstCache gCC[2];
// two parts (the int registers, then the float registers at `split`) compared and copied in place, without first
// assembling the block
bool writeConsts2(int stage, const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb, VkDeviceSize& off, size_t& chunk)
{
	ConstCache& c = gCC[stage];
	uint32_t size = na + nb;
	if (c.chunk < F->chunks.size() && c.data.size() == size && (!na || !memcmp(c.data.data(), a, na)) && !memcmp(c.data.data() + na, b, nb)) { off = c.off; chunk = c.chunk; return true; }
	RingPos rp;
	if (!ringAlloc(std::max<uint32_t>(size, 16), gUboAlign, rp, shdr::kVkConstRange)) return false;
	if (na) memcpy(rp.ptr, a, na);
	memcpy(rp.ptr + na, b, nb);
	c.data.resize(size);
	if (na) memcpy(c.data.data(), a, na);
	memcpy(c.data.data() + na, b, nb);
	c.off = rp.off; c.chunk = rp.chunk;
	off = rp.off; chunk = rp.chunk;
	return true;
}
bool writeConsts(int stage, const uint8_t* data, uint32_t size, VkDeviceSize& off, size_t& chunk)
{
	ConstCache& c = gCC[stage];
	if (c.chunk < F->chunks.size() && c.data.size() == size && !memcmp(c.data.data(), data, size)) { off = c.off; chunk = c.chunk; return true; }
	RingPos rp;
	if (!ringAlloc(std::max<uint32_t>(size, 16), gUboAlign, rp, shdr::kVkConstRange)) return false;
	memcpy(rp.ptr, data, size);
	c.data.assign(data, data + size); c.off = rp.off; c.chunk = rp.chunk;
	off = rp.off; chunk = rp.chunk;
	return true;
}

// ---- frames
void beginFrame()
{
	F = &gF[gFi];
	if (F->serial)
	{
		cq::waitFrame(F->serial);   // submitted by the recording thread (else its fence never signals)
		vkWaitForFences(D, 1, &F->fence, VK_TRUE, UINT64_MAX);
		gDone = std::max(gDone, F->serial);
	}
	if (!F->dumps.empty()) writeDumps(*F);
	if (F->timed)
	{
		uint64_t ts[2] = {0, 0};
		if (vkGetQueryPoolResults(D, F->queries, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0])
		{
			uint64_t ns = (uint64_t)((ts[1] - ts[0]) * (double)vkb::handles().timestampPeriod);
			if (ns < 1000000000ull) { gSt.gpuNs += ns; gSt.gpuFrames++; hud::setGpuNs(ns); }
		}
		F->timed = false;
	}
	if (F->nPassQ >= 2)
	{
		uint32_t n = F->nPassQ & ~1u;
		std::vector<uint64_t> ts(n);
		if (vkGetQueryPoolResults(D, F->passQ, 0, n, n * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
		{
			double per = vkb::handles().timestampPeriod / 1e6, tot = 0;
			std::string o;
			char b[160];
			for (uint32_t i = 0; i + 1 < n; i += 2)
			{
				double ms = (ts[i + 1] - ts[i]) * per, gap = i ? (ts[i] - ts[i - 1]) * per : 0.0;
				tot += ms;
				snprintf(b, sizeof b, "\n    %6.2f ms (gap before %.2f) %s", ms, gap, i / 2 < F->passNames.size() ? F->passNames[i / 2].c_str() : "?");
				o += b;
			}
			log("vulkan gpu: passes of one frame (%u passes, %.2f ms in passes, %.2f ms first to last):%s", n / 2, tot, (ts[n - 1] - ts[0]) * per, o.c_str());
		}
	}
	F->nPassQ = 0;
	F->passNames.clear();
	for (auto& f : F->trash) f();
	F->trash.clear();
	vkResetFences(D, 1, &F->fence);
	vkResetCommandPool(D, F->upPool, 0);
	for (auto p : F->texPools) vkResetDescriptorPool(D, p, 0);
	F->texPool = 0;
	F->texSets.clear();
	F->stores.clear();   // (the recording thread has replayed this slot's last frame)
	for (auto& c : F->chunks) c.pos = 0;
	F->chunk = 0;
	F->upUsed = false;
	F->serial = gSerial;
	VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	C = F->cmd;
	if (cq::gOn) { VkCommandPool pl = F->pool; VkCommandBuffer cb = C; cq::q([pl, cb, b] { vkResetCommandPool(D, pl, 0); vkBeginCommandBuffer(cb, &b); }); }
	else { vkResetCommandPool(D, F->pool, 0); vkBeginCommandBuffer(F->cmd, &b); }
	if (F->passQ) vkCmdResetQueryPool(C, F->passQ, 0, 256);
	if (F->queries)
	{
		vkCmdResetQueryPool(C, F->queries, 0, 2);
		vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, F->queries, 0);
	}
	S = CmdState();
	gCC[0].chunk = gCC[1].chunk = ~(size_t)0;
	gInPass = false;
}

VkDescriptorSet allocTexSet()
{
	for (;;)
	{
		if (F->texPool >= F->texPools.size())
		{
			VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * 1024};
			VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
			pci.maxSets = 1024; pci.poolSizeCount = 1; pci.pPoolSizes = &ps;
			VkDescriptorPool p;
			if (!vkOk(vkCreateDescriptorPool(D, &pci, nullptr, &p), "descriptor pool")) return VK_NULL_HANDLE;
			F->texPools.push_back(p);
		}
		VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		ai.descriptorPool = F->texPools[F->texPool]; ai.descriptorSetCount = 1; ai.pSetLayouts = &gTexLayout;
		VkDescriptorSet s;
		VkResult r = vkAllocateDescriptorSets(D, &ai, &s);
		if (r == VK_SUCCESS) return s;
		F->texPool++;
	}
}


// ---- copies drawn as a full-screen triangle: on Adreno vkCmdBlitImage of a 2306x1080 float picture took ~1 ms
// (OpenGL's blit a fraction of that); a draw renders it in the GPU's tile memory like any pass
VkPipelineLayout gBlitLayout = VK_NULL_HANDLE;
std::unordered_map<int, VkPipeline> gBlitPipes;
VkSampler gBlitSamp[2] = {};   // nearest, linear (clamped)
void invalidateCmdState() { S.pipe = VK_NULL_HANDLE; S.valid = false; S.constSet = VK_NULL_HANDLE; S.texSet = VK_NULL_HANDLE; S.texMask = 0; S.pushValid = false; }
// kind: 0 a plain copy, 1 SGSR, 2 FSR EASU, 3 FSR RCAS (upscale.h: their size info in l.zw)
VkPipeline blitPipeline(VkFormat fmt, int kind = 0)
{
	auto it = gBlitPipes.find((int)fmt * 8 + kind);
	if (it != gBlitPipes.end()) return it->second;
	if (!gBlitLayout)
	{
		VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
		VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		li.setLayoutCount = 1; li.pSetLayouts = &gTexLayout; li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pr;
		vkCreatePipelineLayout(D, &li, nullptr, &gBlitLayout);
		for (int k = 0; k < 2; k++)
		{
			VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
			si.magFilter = si.minFilter = k ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
			si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
			si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
			si.maxLod = VK_LOD_CLAMP_NONE;
			vkCreateSampler(D, &si, nullptr, &gBlitSamp[k]);
		}
	}
	const char* vs = "#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 l; };\nlayout(location = 0) out vec2 uv;\n"
		"void main() { vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2)); uv = mix(r.xy, r.zw, p); vec2 q = p * 2.0 - 1.0;\n"
		// l.y: pre-rotation of the screen image (1: 90 degrees, 3: 270), the clip position turned (Android guide)
		"  if (l.y > 0.5 && l.y < 1.5) q = vec2(-q.y, q.x); else if (l.y > 2.5) q = vec2(q.y, -q.x);\n"
		"  gl_Position = vec4(q, 0.0, 1.0); }\n";
	const char* fs = "#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 l; };\nlayout(set = 0, binding = 0) uniform sampler2D s;\n"
		"layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\nvoid main() { o = textureLod(s, uv, l.x); }\n";
	std::string upFs;
	if (kind == 4) upFs = "#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 l; };\nlayout(set = 0, binding = 0) uniform sampler2D s;\n"
		"layout(location = 0) in vec2 uv;\nvoid main() { gl_FragDepth = textureLod(s, uv, 0.0).r; }\n";   // kind 4: a depth buffer resized
	else if (kind) upFs = up::vkFs(kind == 1 ? up::sgsrBody() : kind == 2 ? up::easuBody() : up::rcasBody());
	VkShaderModule v = module(vs, true, 0x626c697476ull), f = kind ? module(upFs, false, 0x7570736300ull + kind) : module(fs, false, 0x626c697466ull);
	VkPipeline p = VK_NULL_HANDLE;
	if (v && f)
	{
		VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
		st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = v; st[0].pName = "main";
		st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = f; st[1].pName = "main";
		VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
		VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
		ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
		vp.viewportCount = 1; vp.scissorCount = 1;
		VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
		rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.f; rs.cullMode = VK_CULL_MODE_NONE;
		VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkPipelineColorBlendAttachmentState ba{};
		ba.colorWriteMask = 15;
		VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
		cb.attachmentCount = kind == 4 ? 0 : 1; cb.pAttachments = &ba;
		VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
		ds.depthTestEnable = ds.depthWriteEnable = kind == 4; ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
		const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
		VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
		dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
		VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
		if (kind == 4) { ri.depthAttachmentFormat = fmt; ri.stencilAttachmentFormat = fmt; }
		else { ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &fmt; }
		VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
		pi.pNext = &ri; pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
		pi.pDepthStencilState = &ds;
		pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = gBlitLayout;
		vkOk(vkCreateGraphicsPipelines(D, gPipeCache, 1, &pi, nullptr, &p), "blit pipeline");
	}
	gBlitPipes[(int)fmt * 8 + kind] = p;
	return p;
}
// inside an open pass whose colour format is dstFmt: `uv` (u0, v0, u1, v1, normalised) of src drawn into the viewport
bool blitInPass(VTex* src, const float uv[4], float lod, bool linear, const VkViewport& vp, const VkRect2D& sc, VkFormat dstFmt, int rot = 0, int kind = 0, float i0 = 0.f, float i1 = 0.f)
{
	VkPipeline p = blitPipeline(dstFmt, kind);
	if (!p && kind) { kind = 0; p = blitPipeline(dstFmt); }   // (an upscaler that does not build: plain bilinear)
	if (!p) return false;
	VkDescriptorSet set = allocTexSet();
	if (!set) return false;
	VkDescriptorImageInfo ii{gBlitSamp[linear && !src->noFilter ? 1 : 0], src->sampled, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstSet = set; w.dstBinding = 0; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii;
	vkUpdateDescriptorSets(D, 1, &w, 0, nullptr);
	vkCmdBindPipeline(C, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	vkCmdBindDescriptorSets(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gBlitLayout, 0, 1, &set, 0, nullptr);
	float pc[8] = {uv[0], uv[1], uv[2], uv[3], lod, (float)rot, i0, i1};
	vkCmdPushConstants(C, gBlitLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
	vkCmdSetViewport(C, 0, 1, &vp);
	vkCmdSetScissor(C, 0, 1, &sc);
	vkCmdDraw(C, 3, 1, 0, 0);
	invalidateCmdState();
	src->useSerial = gSerial;
	return true;
}
// ---- copies avoided by swapping images (see VTex::pendSrc)
VTex* readOf(VTex* t) { return t && t->pendSrc ? t->pendSrc : t; }   // the image holding its contents
bool blitTo(VTex* src, uint32_t sLevel, const int32_t* sr, VTex* dst, uint32_t dLevel, uint32_t dLayer, const int32_t* dr, bool linear, int kind = 0, float i0 = 0.f, float i1 = 0.f);
// the target's contents are needed in its own image: copied back from the texture holding them
void resolvePending(VTex* t)
{
	VTex* h = t->pendSrc;
	if (!h) return;
	t->pendSrc = nullptr; h->pendDst = nullptr;
	int32_t r[4] = {0, 0, (int32_t)t->w, (int32_t)t->h};
	blitTo(h, 0, r, t, 0, 0, r, false);
	gSt.swapResolves++;
}
// about to be written: a target waiting for its contents gets them first; its own pending contents are copied
// back unless the write covers all of it
void beforeWrite(VTex* t, bool whole)
{
	if (!t) return;
	if (t->pendDst) resolvePending(t->pendDst);
	if (t->pendSrc)
	{
		if (whole) { t->pendSrc->pendDst = nullptr; t->pendSrc = nullptr; gSt.swapFree++; }
		else resolvePending(t);
	}
}
// StretchRect of a whole target into a texture of the same size and format: the texture takes the target's image
// and the target the texture's old one (its contents stay with the texture until the target is cleared or copied back)
bool swapCopy(VTex* s, VTex* d)
{
	static const bool off = access("/sdcard/ra3_noswap", F_OK) == 0;
	if (off || !s || !d || s == d || s->pendSrc || !s->rt || !d->rt || s->depth || d->depth || s->fmt != d->fmt || s->w != d->w || s->h != d->h
		|| s->levels != 1 || d->levels != 1 || s->layers != 1 || d->layers != 1 || s->vtype != VK_IMAGE_VIEW_TYPE_2D || d->vtype != VK_IMAGE_VIEW_TYPE_2D
		|| s->noFilter != d->noFilter || memcmp(&s->swz, &d->swz, sizeof s->swz) != 0)
		return false;
	endPass();
	if (s->pendClr) flushClear(s);
	beforeWrite(s, false);   // (only a target waiting for s: s has no pending contents here)
	beforeWrite(d, true);
	d->pendClr = 0;          // overwritten entirely
	std::swap(s->img, d->img); std::swap(s->mem, d->mem); std::swap(s->sampled, d->sampled); std::swap(s->att, d->att); std::swap(s->layout, d->layout);
	std::swap(s->lw, d->lw);   // (the pass that wrote an image follows the image)
	if (s->lw && !s->inLw) { s->inLw = true; gLwList.push_back(s); }
	if (d->lw && !d->inLw) { d->inLw = true; gLwList.push_back(d); }
	s->pendSrc = d; d->pendDst = s;
	d->content++;
	s->useSerial = d->useSerial = gSerial;
	gSt.swaps++;
	return true;
}

// a copy between images (rectangles x0, y0, x1, y1 in pixels of the source level / destination level and layer)
bool blitTo(VTex* src, uint32_t sLevel, const int32_t* sr, VTex* dst, uint32_t dLevel, uint32_t dLayer, const int32_t* dr, bool linear, int kind, float i0, float i1)
{
	if (!src || !dst || src->depth || dst->depth || !dst->rt || src->vtype != VK_IMAGE_VIEW_TYPE_2D || src == dst) return false;   // (dst must be renderable)
	uint32_t sw = std::max(1u, src->w >> sLevel), sh = std::max(1u, src->h >> sLevel), dw = std::max(1u, dst->w >> dLevel), dh = std::max(1u, dst->h >> dLevel);
	endPass();
	bool dstWhole = dLevel == 0 && dst->levels == 1 && dst->layers == 1 && std::min(dr[0], dr[2]) <= 0 && std::min(dr[1], dr[3]) <= 0 && std::max(dr[0], dr[2]) >= (int32_t)dw && std::max(dr[1], dr[3]) >= (int32_t)dh;
	beforeWrite(dst, dstWhole);
	if (dstWhole) overwrite(dst); else markRead(dst);
	src = readOf(src);   // (after: copying back into dst's waiting target may have changed where src's contents are)
	toLayout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	toLayout(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	int32_t x0 = std::max(0, std::min(dr[0], dr[2])), y0 = std::max(0, std::min(dr[1], dr[3]));
	int32_t x1 = std::min((int32_t)dw, std::max(dr[0], dr[2])), y1 = std::min((int32_t)dh, std::max(dr[1], dr[3]));
	if (x1 <= x0 || y1 <= y0) return true;
	bool full = x0 == 0 && y0 == 0 && x1 == (int32_t)dw && y1 == (int32_t)dh;
	VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	ca.imageView = attView(dst, dLevel, dLayer); ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = full ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}; ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
	bool timed = F->passQ && glr::frameNo() % 900 == 450 && F->nPassQ + 2 <= 256 && !(F->nPassQ & 1);
	if (timed)
	{
		vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, F->passQ, F->nPassQ++);
		char b[80]; snprintf(b, sizeof b, "copy %ux%u f%d -> %ux%u f%d", sw, sh, (int)src->fmt, dw, dh, (int)dst->fmt);
		F->passNames.push_back(b);
	}
	pBeginRendering(C, &ri);
	float uv[4] = {(float)sr[0] / sw, (float)sr[1] / sh, (float)sr[2] / sw, (float)sr[3] / sh};
	VkViewport vp{(float)dr[0], (float)dr[1], (float)(dr[2] - dr[0]), (float)(dr[3] - dr[1]), 0.f, 1.f};
	bool ok = blitInPass(src, uv, (float)sLevel, linear, vp, ri.renderArea, dst->fmt, 0, kind, i0, i1);
	pEndRendering(C);
	if (timed) vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, F->passQ, F->nPassQ++);
	dst->content++;
	dst->useSerial = gSerial;
	return ok;
}

// A scaled depth buffer at full size (a draw over the interface tests against the 3D's depth): resized by a draw that
// writes the depth (the stencil starts cleared); made again only when the scaled one changed
VTex* upDepth(VTex* lo, uint32_t w, uint32_t h)
{
	if (!lo) return nullptr;
	if (lo->up && (lo->up->w != w || lo->up->h != h)) { destroyTex(lo->up); lo->up = nullptr; }
	if (!lo->up)
	{
		Fmt f; f.vk = lo->fmt; f.depth = true; f.stencil = lo->stencil;
		lo->up = createTex(w, h, 1, 1, 1, false, false, f, true, VkComponentMapping{});
		if (!lo->up) return nullptr;
		lo->upContent = ~0u;
		log("vulkan: the 3D's depth buffer used at full size %ux%u (drawing over the interface)", w, h);
	}
	VTex* u = lo->up;
	if (lo->upContent == lo->content) return u;
	endPass();
	if (lo->pendClr) flushClear(lo);
	VkPipeline p = blitPipeline(lo->fmt, 4);
	VkDescriptorSet set = p ? allocTexSet() : VK_NULL_HANDLE;
	if (!set) return u;
	toLayout(lo, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	toLayout(u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
	VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	da.imageView = attView(u, 0, 0); da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	da.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	sa = da; sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil = {1.f, 0};
	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, {w, h}}; ri.layerCount = 1; ri.pDepthAttachment = &da;
	ri.pStencilAttachment = &sa;   // (the depth formats here all have stencil)
	pBeginRendering(C, &ri);
	VkDescriptorImageInfo ii{gBlitSamp[0], lo->sampled, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	wr.dstSet = set; wr.dstBinding = 0; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii;
	vkUpdateDescriptorSets(D, 1, &wr, 0, nullptr);
	vkCmdBindPipeline(C, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	vkCmdBindDescriptorSets(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gBlitLayout, 0, 1, &set, 0, nullptr);
	float pc[8] = {0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 0.f, 0.f};
	vkCmdPushConstants(C, gBlitLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
	VkViewport vp{0.f, 0.f, (float)w, (float)h, 0.f, 1.f};
	VkRect2D sc{{0, 0}, {w, h}};
	vkCmdSetViewport(C, 0, 1, &vp);
	vkCmdSetScissor(C, 0, 1, &sc);
	vkCmdDraw(C, 3, 1, 0, 0);
	pEndRendering(C);
	invalidateCmdState();
	lo->useSerial = u->useSerial = gSerial;
	lo->upContent = lo->content;
	u->content++;
	return u;
}

// The frame's interface begins (or the frame ends without one): the 3D picture upscaled into the full-size back buffer
// (the launcher's upscaler: SGSR, FSR's EASU + RCAS, or bilinear); the rest of the frame draws at full size
void enterUiPhase()
{
	if (uiPhase() || !gBackLow || !gBack) return;
	gUiSerial = gSerial;
	endPass();
	if (gBackLow->pendClr) flushClear(gBackLow);
	VTex* src = readOf(gBackLow);
	int32_t sr[4] = {0, 0, (int32_t)src->w, (int32_t)src->h}, dr[4] = {0, 0, (int32_t)backW, (int32_t)backH};
	int mode = rt::config.upscaler;
	bool done = false;
	if (mode == up::kFsr)
	{
		static VTex* easu = nullptr;
		if (easu && (easu->w != backW || easu->h != backH)) { destroyTex(easu); easu = nullptr; }
		if (!easu) { Fmt f; f.vk = VK_FORMAT_R8G8B8A8_UNORM; easu = createTex(backW, backH, 1, 1, 1, false, false, f, true, VkComponentMapping{}); }
		if (easu && blitTo(src, 0, sr, easu, 0, 0, dr, true, 2, (float)src->w, (float)src->h))
		{
			int32_t fr[4] = {0, 0, (int32_t)backW, (int32_t)backH};
			done = blitTo(easu, 0, fr, gBack, 0, 0, fr, true, 3, (float)backW, (float)backH);
		}
	}
	if (!done) blitTo(src, 0, sr, gBack, 0, 0, dr, true, mode == up::kSgsr ? 1 : 0, (float)src->w, (float)src->h);
	static int n = 0;
	if (n++ < 1) log("vulkan: the 3D picture %ux%u upscaled (%s) to %ux%u for the interface", src->w, src->h, up::name(mode), backW, backH);
}

// A draw that samples the target it draws to (the water reads the scene for its refraction): OpenGL on a tiled GPU
// gives it the contents from before the pass, Vulkan would give garbage. It reads a copy instead, made again only
// when the target has been drawn to since.
VTex* feedback(VTex* t, uint32_t level, uint32_t layer)
{
	uint32_t w = std::max(1u, t->w >> level), h = std::max(1u, t->h >> level);
	if (t->fb && (t->fb->w != w || t->fb->h != h)) { destroyTex(t->fb); t->fb = nullptr; }
	if (!t->fb)
	{
		Fmt f; f.vk = t->fmt; f.depth = t->depth; f.stencil = t->stencil; f.noFilter = t->noFilter;
		t->fb = createTex(w, h, 1, 1, 1, false, false, f, false, t->swz);
		if (!t->fb) return gDummy[0];
		t->fbContent = ~0u;
		static int n = 0;
		if (n++ < 8) log("vulkan: a draw samples its own render target (%ux%u format %d): it reads a copy", w, h, (int)t->fmt);
	}
	if (t->fbContent != t->content)
	{
		toLayout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		toLayout(t->fb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkImageCopy c{};
		c.srcSubresource = {t->aspect, level, layer, 1}; c.dstSubresource = {t->aspect, 0, 0, 1};
		c.extent = {w, h, 1};
		bool timed = F->passQ && glr::frameNo() % 900 == 450 && F->nPassQ + 2 <= 256 && !(F->nPassQ & 1);
		if (timed)
		{
			vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, F->passQ, F->nPassQ++);
			char b[64]; snprintf(b, sizeof b, "feedback copy %ux%u f%d", w, h, (int)t->fmt);
			F->passNames.push_back(b);
		}
		vkCmdCopyImage(C, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->fb->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
		if (timed) vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, F->passQ, F->nPassQ++);
		t->fbContent = t->content;
		t->useSerial = gSerial;
	}
	return t->fb;
}

// The bloom's bright-pass (5x5 reads two texels apart from the full-size HDR scene into a target a ninth of its
// size) reads a half-size copy instead, as in the OpenGL renderer (5.6 ms of GPU time a frame there at 1080p): the
// same texture coordinates land on the same 2x2 averages. /sdcard/ra3_nohalf: off.
VTex* brightPassCopy(VTex* src, const Target& t)
{
	static const bool off = access("/sdcard/ra3_nohalf", F_OK) == 0;
	static VTex* half = nullptr;
	static VTex* from = nullptr;
	static uint32_t fromContent = ~0u;
	if (off || src->fmt != VK_FORMAT_R16G16B16A16_SFLOAT || src->w < 4 * t.w || src->h < 4 * t.h || src->w < 64 || src->h < 64 || src->depth) return src;
	uint32_t w = src->w / 2, h = src->h / 2;
	if (half && (half->w != w || half->h != h)) { destroyTex(half); half = nullptr; }
	if (!half)
	{
		Fmt f; f.vk = VK_FORMAT_R16G16B16A16_SFLOAT;
		half = createTex(w, h, 1, 1, 1, false, false, f, true, VkComponentMapping{});
		if (!half) return src;
		from = nullptr;
		log("vulkan: bloom bright-pass reads a %ux%u copy of the %ux%u scene", w, h, src->w, src->h);
	}
	// a quarter-size copy (made from the half one: each step averages 2x2, nothing skipped) when the bright-pass target is
	// small enough: its 5x5 reads then cover the same area of the scene from 16x fewer texels (2.1 ms -> a fraction at
	// 2690x1260). /sdcard/ra3_noquarter: the half copy only.
	static const bool noQuarter = access("/sdcard/ra3_noquarter", F_OK) == 0;
	static VTex* quarter = nullptr;
	bool useQ = !noQuarter && src->w >= 8 * t.w && src->h >= 8 * t.h;
	uint32_t qw = w / 2, qh = h / 2;
	if (useQ)
	{
		if (quarter && (quarter->w != qw || quarter->h != qh)) { destroyTex(quarter); quarter = nullptr; }
		if (!quarter)
		{
			Fmt f; f.vk = VK_FORMAT_R16G16B16A16_SFLOAT;
			quarter = createTex(qw, qh, 1, 1, 1, false, false, f, true, VkComponentMapping{});
			if (quarter) { log("vulkan: bloom bright-pass reads a %ux%u copy (a quarter of the scene)", qw, qh); from = nullptr; }
		}
		if (!quarter) useQ = false;
	}
	if (from != src || fromContent != src->content)
	{
		int32_t sr[4] = {0, 0, (int32_t)(src->w & ~1u), (int32_t)(src->h & ~1u)}, dr[4] = {0, 0, (int32_t)w, (int32_t)h};
		blitTo(src, 0, sr, half, 0, 0, dr, true);
		if (useQ)
		{
			int32_t hr[4] = {0, 0, (int32_t)(qw * 2), (int32_t)(qh * 2)}, qr[4] = {0, 0, (int32_t)qw, (int32_t)qh};
			blitTo(half, 0, hr, quarter, 0, 0, qr, true);
		}
		from = src; fromContent = src->content;
		src->useSerial = gSerial;
	}
	half->useSerial = gSerial;
	if (useQ) { quarter->useSerial = gSerial; return quarter; }
	return half;
}

// begin rendering into the current target (layouts first: no barrier may fall inside a pass)
bool beginPass(const Target& t, const VkClearAttachment* clr = nullptr, uint32_t nClr = 0)
{
	if (!nClr && gInPass && t.color == gPass.color && t.cLevel == gPass.cLevel && t.cLayer == gPass.cLayer && t.depth == gPass.depth) return true;
	endPass();
	if (t.color)
	{
		bool whole = (t.color->pendClr & 1) != 0;
		for (uint32_t i = 0; i < nClr && clr; i++) if (clr[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) whole = true;
		beforeWrite(t.color, whole && t.cLevel == 0 && t.cLayer == 0);
	}
	gPassDraws = 0; gPasses++;
	if (t.color) toLayout(t.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	if (t.depth) toLayout(t.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
	VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, {t.w, t.h}};
	ri.layerCount = 1;
	if (t.color)
	{
		ca.imageView = attView(t.color, t.cLevel, t.cLayer); ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
		t.color->useSerial = gSerial;
	}
	if (t.depth)
	{
		da.imageView = attView(t.depth, 0, 0); da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		sa = da;
		ri.pDepthAttachment = &da;
		if (t.depth->stencil) ri.pStencilAttachment = &sa;
		t.depth->useSerial = gSerial;
	}
	// a clear at the start of a pass: the attachment is not read from memory at all (tiled GPUs)
	if (t.color && (t.color->pendClr & 1)) { ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.clearValue = t.color->pendColor; t.color->pendClr = 0; nClr++; }
	if (t.depth && (t.depth->pendClr & 6))
	{
		if (t.depth->pendClr & 2) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue = t.depth->pendDS; }
		if (t.depth->pendClr & 4) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue = t.depth->pendDS; }
		t.depth->pendClr = 0;
		nClr++;
	}
	if (nClr) gPassClears++;
	for (uint32_t i = 0; i < nClr && clr; i++)
	{
		if ((clr[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) && t.color) { ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.clearValue = clr[i].clearValue; }
		if ((clr[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) && t.depth) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue = clr[i].clearValue; }
		if ((clr[i].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && t.depth) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue = clr[i].clearValue; }
	}
	if (F->passQ && glr::frameNo() % 900 == 450 && F->nPassQ + 2 <= 256)
	{
		vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, F->passQ, F->nPassQ++);
		char b[80];
		snprintf(b, sizeof b, "%ux%u f%d%s%s", t.w, t.h, t.color ? (int)t.color->fmt : -1, t.depth ? "+depth" : "", nClr ? " cleared" : "");
		F->passNames.push_back(b);
	}
	// store ops: this pass overwrites or reads what the last pass on these images left
	if (t.color)
	{
		bool full = t.cLevel == 0 && t.cLayer == 0 && t.color->layers == 1 && t.w == t.color->w && t.h == t.color->h;
		if (ca.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD && full) overwrite(t.color); else markRead(t.color);
	}
	if (t.depth)
	{
		bool full = t.w == t.depth->w && t.h == t.depth->h;
		bool dc = da.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD, sc = !t.depth->stencil || sa.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD;
		if (full && (dc || sc)) { overwrite(t.depth, dc, sc); if (!(dc && sc)) t.depth->lw = nullptr; } else markRead(t.depth);
	}
	if (cq::gOn)
	{
		PassStore* ps = &F->stores.emplace_back();
		cq::BeginRenderingP(C, &ri, ps);
		if (t.color) setLastWrite(t.color, ps);
		if (t.depth) setLastWrite(t.depth, ps);
	}
	else pBeginRendering(C, &ri);
	gInPass = true;
	gPass = t;
	return true;
}

// the target of the device state
bool currentTarget(Target& t)
{
	ensureBack();
	Obj* rt = dev.rt0;
	if (isBack(rt))
	{
		bool lo = !uiPhase();
		t.color = lo ? gBackLow : gBack; t.depth = gBackDepth;
		if (!t.color || !t.depth) return false;
		t.w = t.color->w; t.h = t.color->h; t.s = t.color->ss;
		t.depthUp = t.depth->ss < t.color->ss;
		return true;
	}
	Obj* ow = texOwner(rt);
	Fmt f = fmtOf(ow->fmt);
	uint32_t lvl = rt->iface == ISurface ? rt->level : 0;
	t.w = std::max(1u, ow->w >> lvl); t.h = std::max(1u, ow->h >> lvl);
	if (!f.none)
	{
		t.color = ensureTex(rt);
		if (!t.color || t.color->depth) return false;
		t.w = std::max(1u, t.color->w >> lvl); t.h = std::max(1u, t.color->h >> lvl); t.s = t.color->ss;
		t.cLevel = lvl; t.cLayer = ow->iface == ICube && rt->iface == ISurface ? rt->face : 0;
		if (ow->levels > 1 && (ow->usage & 0x400) && lvl == 0) ow->mipDirty = true;   // auto-mipmapped target
	}
	Obj* ds = dev.ds;
	if (ds && ds->fmt != 0x4c4c554e && fmtOf(texOwner(ds)->fmt).depth)
	{
		t.depth = ensureTex(ds);
		if (t.depth)
		{
			if (!t.color) { t.w = t.depth->w; t.h = t.depth->h; t.s = t.depth->ss; }
			else if (t.depth->ss < t.color->ss) t.depthUp = true;   // (full size: upDepth)
			else if (t.depth->ss > t.color->ss) t.depth = nullptr;   // (a full-size depth buffer with a scaled target: not used)
			else { t.w = std::min(t.w, t.depth->w); t.h = std::min(t.h, t.depth->h); }   // the overlap (as OpenGL)
		}
	}
	return t.color || t.depth;
}

// mip chain of an auto-mipmapped render target, outside a pass
void genMips(VTex* t)
{
	endPass();
	markRead(t);
	barrier(C, t->img, t->aspect, t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	for (uint32_t l = 1; l < t->levels; l++)
	{
		barrier(C, t->img, t->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l - 1, 1);
		VkImageBlit b{};
		b.srcSubresource = {t->aspect, l - 1, 0, t->layers}; b.dstSubresource = {t->aspect, l, 0, t->layers};
		b.srcOffsets[1] = {(int32_t)std::max(1u, t->w >> (l - 1)), (int32_t)std::max(1u, t->h >> (l - 1)), 1};
		b.dstOffsets[1] = {(int32_t)std::max(1u, t->w >> l), (int32_t)std::max(1u, t->h >> l), 1};
		vkCmdBlitImage(C, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
	}
	barrier(C, t->img, t->aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, t->levels - 1);
	barrier(C, t->img, t->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, t->levels - 1, 1);
	t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

// ---- the present pass: a small pipeline for the on-screen buttons (alpha-blended rectangles)
VkPipeline gRectPipe = VK_NULL_HANDLE;
VkPipelineLayout gRectLayout = VK_NULL_HANDLE;
VkFormat gRectFmt = VK_FORMAT_UNDEFINED;
std::unordered_map<VkImage, VkImageView> gSwapViews;
void rectPipeline(VkFormat fmt)
{
	if (gRectPipe && gRectFmt == fmt) return;
	if (!gRectLayout)
	{
		VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
		VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pr;
		vkCreatePipelineLayout(D, &li, nullptr, &gRectLayout);
	}
	const char* vs = "#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 c; };\nvoid main() { vec2 p = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1)); gl_Position = vec4(mix(r.x, r.z, p.x), mix(r.y, r.w, p.y), 0.0, 1.0); }\n";
	const char* fs = "#version 450\nlayout(push_constant) uniform P { vec4 r; vec4 c; };\nlayout(location = 0) out vec4 o;\nvoid main() { o = c; }\n";
	VkShaderModule v = module(vs, true, 0x7265637476ull), f = module(fs, false, 0x7265637466ull);
	if (!v || !f) return;
	VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = v; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = f; st[1].pName = "main";
	VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1; vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.f; rs.cullMode = VK_CULL_MODE_NONE;
	VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState ba{};
	ba.blendEnable = VK_TRUE;
	ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.colorBlendOp = VK_BLEND_OP_ADD;
	ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.alphaBlendOp = VK_BLEND_OP_ADD;
	ba.colorWriteMask = 15;
	VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = 1; cb.pAttachments = &ba;
	const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
	VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &fmt;
	VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	pi.pNext = &ri; pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
	pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = gRectLayout;
	if (gRectPipe) { VkPipeline old = gRectPipe; later([old] { vkDestroyPipeline(D, old, nullptr); }); }
	gRectPipe = VK_NULL_HANDLE;
	vkOk(vkCreateGraphicsPipelines(D, gPipeCache, 1, &pi, nullptr, &gRectPipe), "rect pipeline");
	gRectFmt = fmt;
}

// ---- released objects: Vulkan resources and the guest copy freed (as the OpenGL renderer's reapReleased)
void reap(uint32_t frame)
{
	static uint64_t freedObjs = 0, freedBytes = 0;
	for (Obj* o : takeReleased())
	{
		if (o->ref > 0) { o->released = false; continue; }
		bool bound = o == dev.ib || o == dev.rt0 || o == dev.ds || o == gBackBuffer;
		for (int i = 0; i < 16 && !bound; i++) bound = dev.tex[i] == o || dev.streams[i].vb == o;
		if (bound || frame - o->lastUse < 1800 || o->lastUse > frame) { requeueReleased(o); continue; }
		{
			for (auto it = gConv.lower_bound({o, 0}); it != gConv.end() && it->first.first == o;) { destroyBuf(it->second.buf); it = gConv.erase(it); }
		}
		if (o->vk)
		{
			if (o->iface == IVB || o->iface == IIB) destroyBuf((VBuf*)o->vk);
			else destroyTex((VTex*)o->vk);
			o->vk = nullptr;
		}
		if (o->ownsData && o->data) { freedBytes += o->size; rt::gfree(o->data); o->data = 0; }
		freedObjs++;
		o->released = false;
	}
	static uint32_t last = 0;
	if (frame - last >= 3600) { last = frame; log("mem: guest heap %llu MiB live; reclaimed %llu d3d objects, %llu MiB so far (Vulkan)", (unsigned long long)(rt::heapLiveBytes() >> 20), (unsigned long long)freedObjs, (unsigned long long)(freedBytes >> 20)); }
}
}   // namespace

// ---------------------------------------------------------------------------------------------------------------
bool init()
{
	std::lock_guard<std::recursive_mutex> l(gMu);
	if (gInit) return gOk;
	gInit = true;
	const vkb::Handles& H = vkb::handles();
	D = H.device;
	if (!D) { log("vulkan: no device"); return false; }
	if (!vksh::available()) { log("vulkan: this build has no shader compiler"); return false; }
	pBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(D, "vkCmdBeginRendering");
	pEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(D, "vkCmdEndRendering");
	pSetCullMode = (PFN_vkCmdSetCullMode)vkGetDeviceProcAddr(D, "vkCmdSetCullMode");
	pSetFrontFace = (PFN_vkCmdSetFrontFace)vkGetDeviceProcAddr(D, "vkCmdSetFrontFace");
	pSetTopology = (PFN_vkCmdSetPrimitiveTopology)vkGetDeviceProcAddr(D, "vkCmdSetPrimitiveTopology");
	pSetDepthTest = (PFN_vkCmdSetDepthTestEnable)vkGetDeviceProcAddr(D, "vkCmdSetDepthTestEnable");
	pSetDepthWrite = (PFN_vkCmdSetDepthWriteEnable)vkGetDeviceProcAddr(D, "vkCmdSetDepthWriteEnable");
	pSetDepthCompare = (PFN_vkCmdSetDepthCompareOp)vkGetDeviceProcAddr(D, "vkCmdSetDepthCompareOp");
	pSetStencilTest = (PFN_vkCmdSetStencilTestEnable)vkGetDeviceProcAddr(D, "vkCmdSetStencilTestEnable");
	pSetStencilOp = (PFN_vkCmdSetStencilOp)vkGetDeviceProcAddr(D, "vkCmdSetStencilOp");
	pSetDepthBiasEnable = (PFN_vkCmdSetDepthBiasEnable)vkGetDeviceProcAddr(D, "vkCmdSetDepthBiasEnable");
	if (!pBeginRendering || !pEndRendering || !pSetCullMode || !pSetFrontFace || !pSetTopology || !pSetDepthTest || !pSetDepthWrite || !pSetDepthCompare ||
		!pSetStencilTest || !pSetStencilOp || !pSetDepthBiasEnable)
	{ log("vulkan: Vulkan 1.3 functions missing"); return false; }
	gUboAlign = std::max(16u, H.uboAlign);
	{
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(H.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
		const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
		gDepthFmt = (fp.optimalTilingFeatures & need) == need ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
		vkGetPhysicalDeviceFormatProperties(H.phys, VK_FORMAT_R8G8B8A8_USCALED, &fp);
		bool usc = fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
		vkGetPhysicalDeviceFormatProperties(H.phys, VK_FORMAT_R16G16_SSCALED, &fp);
		gScaled = usc && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
		log("vulkan: depth format %s, scaled vertex formats %s", gDepthFmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8", gScaled ? "yes" : "no (integer attributes converted in the shader)");
	}
	VmaAllocatorCreateInfo ai{};
	ai.physicalDevice = H.phys; ai.device = D; ai.instance = H.instance; ai.vulkanApiVersion = VK_API_VERSION_1_1;
	if (!vkOk(vmaCreateAllocator(&ai, &gA), "vmaCreateAllocator")) return false;
	// layouts: set 0 = the two constant blocks (dynamic offsets), set 1 = 16 textures, push constants
	{
		VkDescriptorSetLayoutBinding b[2] = {};
		for (int i = 0; i < 2; i++) { b[i].binding = i; b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; b[i].descriptorCount = 1; b[i].stageFlags = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; }
		VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		li.bindingCount = 2; li.pBindings = b;
		if (!vkOk(vkCreateDescriptorSetLayout(D, &li, nullptr, &gConstLayout), "const layout")) return false;
		VkDescriptorSetLayoutBinding t[16] = {};
		for (int i = 0; i < 16; i++) { t[i].binding = i; t[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; t[i].descriptorCount = 1; t[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT; }
		li.bindingCount = 16; li.pBindings = t;
		if (!vkOk(vkCreateDescriptorSetLayout(D, &li, nullptr, &gTexLayout), "texture layout")) return false;
		VkDescriptorSetLayout sets[2] = {gConstLayout, gTexLayout};
		VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, shdr::kVkPushSize};
		VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		pli.setLayoutCount = 2; pli.pSetLayouts = sets; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr;
		if (!vkOk(vkCreatePipelineLayout(D, &pli, nullptr, &gLayout), "pipeline layout")) return false;
		VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * 16 * 128};
		VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		pci.maxSets = 16 * 128; pci.poolSizeCount = 1; pci.pPoolSizes = &ps;
		if (!vkOk(vkCreateDescriptorPool(D, &pci, nullptr, &gConstPool), "const pool")) return false;
	}
	{
		std::vector<uint8_t> blob;
		readWhole(pipeCachePath(), blob);
		VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		ci.initialDataSize = blob.size(); ci.pInitialData = blob.empty() ? nullptr : blob.data();
		if (vkCreatePipelineCache(D, &ci, nullptr, &gPipeCache) != VK_SUCCESS) { ci.initialDataSize = 0; ci.pInitialData = nullptr; vkCreatePipelineCache(D, &ci, nullptr, &gPipeCache); }
		log("vulkan: pipeline cache %zu KB from disk", blob.size() >> 10);
	}
	for (auto& f : gF)
	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; pci.queueFamilyIndex = H.family;
		if (!vkOk(vkCreateCommandPool(D, &pci, nullptr, &f.pool), "command pool")) return false;
		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		if (!vkOk(vkCreateCommandPool(D, &pci, nullptr, &f.upPool), "command pool")) return false;
		cai.commandPool = f.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
		if (!vkOk(vkAllocateCommandBuffers(D, &cai, &f.cmd), "command buffers")) return false;
		cai.commandPool = f.upPool;
		if (!vkOk(vkAllocateCommandBuffers(D, &cai, &f.up), "command buffers")) return false;
		VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		vkCreateFence(D, &fci, nullptr, &f.fence);
		VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		vkCreateSemaphore(D, &sci, nullptr, &f.acq);
		if (H.timestampPeriod > 0.f)
		{
			VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
			qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2;
			vkCreateQueryPool(D, &qi, nullptr, &f.queries);
			qi.queryCount = 256;
			vkCreateQueryPool(D, &qi, nullptr, &f.passQ);
		}
	}
	gFi = 0;
	cq::start();
	cq::onPublish = sealOnPublish;
	beginFrame();
	makeDummies();
	{
		VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bi.size = 64; bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
		VmaAllocationCreateInfo vai{}; vai.usage = VMA_MEMORY_USAGE_AUTO; vai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo inf;
		if (!vkOk(vmaCreateBuffer(gA, &bi, &vai, &gZeroVb, &gZeroVbMem, &inf), "zero vertex buffer")) return false;
		float v[4] = {0.f, 0.f, 0.f, 1.f};
		memcpy(inf.pMappedData, v, 16);
	}
	gOk = true;
	log("vulkan: renderer ready");
	return true;
}

uint32_t drawsThisFrame() { return gDraws; }

void clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
	std::lock_guard<std::recursive_mutex> l(gMu);
	if (!gOk) return;
	flushBatch();
	Target t;
	if (!currentTarget(t)) return;
	if (t.depthUp) { t.depth = (flags & 6) ? upDepth(t.depth, t.w, t.h) : nullptr; t.depthUp = false; }
	VkClearAttachment a[2]; uint32_t na = 0;
	if ((flags & 1) && t.color)
	{
		a[na].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; a[na].colorAttachment = 0;
		a[na].clearValue.color = {{((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, ((color >> 24) & 255) / 255.f}};
		na++;
	}
	if ((flags & 6) && t.depth)
	{
		VkImageAspectFlags as = 0;
		if (flags & 2) as |= VK_IMAGE_ASPECT_DEPTH_BIT;
		if ((flags & 4) && t.depth->stencil) as |= VK_IMAGE_ASPECT_STENCIL_BIT;
		if (as) { a[na].aspectMask = as; a[na].colorAttachment = 0; a[na].clearValue.depthStencil = {z, stencil & 255}; na++; }
	}
	if (!na) return;
	// a whole-target clear is remembered on the images and becomes the load operation of the next pass that uses
	// them (unless the open pass already drew into them: then it is done in that pass). Saves writing the cleared
	// picture out and reading it back in (tiled GPUs), and lets a pass that does not use the depth buffer skip it.
	bool inUse = gInPass && gPassDraws > 0 && ((t.color && t.color == gPass.color) || (t.depth && t.depth == gPass.depth));
	bool single = (!t.color || (t.color->levels == 1 && t.color->layers == 1)) && (!t.depth || (t.depth->levels == 1 && t.depth->layers == 1));   // pending clears are per image
	if (!(count && rects) && !inUse && !single)
	{
		beginPass(t, a, na);   // a mip level or cube face: its pass starts with the clear right away
		if (t.color && (flags & 1)) t.color->content++;
		if (t.depth && (flags & 6)) t.depth->content++;
		return;
	}
	if (!(count && rects) && !inUse)
	{
		if (gInPass && ((t.color && t.color == gPass.color) || (t.depth && t.depth == gPass.depth))) endPass();   // its pass has nothing drawn yet
		for (uint32_t i = 0; i < na; i++)
		{
			if (a[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) { beforeWrite(t.color, true); t.color->pendClr |= 1; t.color->pendColor = a[i].clearValue; }
			else
			{
				uint8_t bits = ((a[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) ? 2 : 0) | ((a[i].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) ? 4 : 0);
				// a pending depth and a new stencil clear (or the reverse): keep both values
				VkClearDepthStencilValue v = t.depth->pendDS.depthStencil;
				if (bits & 2) v.depth = a[i].clearValue.depthStencil.depth;
				if (bits & 4) v.stencil = a[i].clearValue.depthStencil.stencil;
				t.depth->pendDS.depthStencil = v;
				t.depth->pendClr |= bits;
			}
		}
		if (t.color && (flags & 1)) t.color->content++;
		if (t.depth && (flags & 6)) t.depth->content++;
		if (dumping()) log("vkdump pass %d clear (pending) flags %x color %08x z %g rt %ux%u", gDumpPass, flags, color, (double)z, t.w, t.h);
		return;
	}
	beginPass(t);
	std::vector<VkClearRect> cr;
	if (count && rects)
		for (uint32_t i = 0; i < count; i++)
		{
			auto sc = [&](int32_t v) { return t.s == 1.f ? v : (int32_t)lroundf(v * t.s); };
			int32_t x1 = std::max(0, sc(guest::load<int32_t>(rects + 16 * i))), y1 = std::max(0, sc(guest::load<int32_t>(rects + 16 * i + 4)));
			int32_t x2 = std::min((int32_t)t.w, sc(guest::load<int32_t>(rects + 16 * i + 8))), y2 = std::min((int32_t)t.h, sc(guest::load<int32_t>(rects + 16 * i + 12)));
			if (x2 > x1 && y2 > y1) cr.push_back({{{x1, y1}, {(uint32_t)(x2 - x1), (uint32_t)(y2 - y1)}}, 0, 1});
		}
	else cr.push_back({{{0, 0}, {t.w, t.h}}, 0, 1});
	if (!cr.empty()) vkCmdClearAttachments(C, na, a, (uint32_t)cr.size(), cr.data());
	if (dumping()) log("vkdump pass %d clear flags %x color %08x z %g rects %u rt %ux%u", gDumpPass, flags, color, (double)z, count, t.w, t.h);
	if (t.color && (flags & 1)) t.color->content++;
	if (t.depth && (flags & 6)) t.depth->content++;
}

#define SKIP() do { if (dumping()) log("vkdump pass %d draw SKIPPED at line %d: vs %016llx ps %016llx", gDumpPass, __LINE__, (unsigned long long)(dev.vs ? dev.vs->hash : 0), (unsigned long long)(dev.ps ? dev.ps->hash : 0)); return; } while (0)
void draw(const DrawCall& dc)
{
	std::lock_guard<std::recursive_mutex> l(gMu);
	CpuTimer ct;
	static uint32_t sampleCtr = 0;
	const bool smp = (++sampleCtr & 7) == 0;
	uint64_t phT = smp ? nowNs() : 0;
#define PHASE(k) do { if (smp) { uint64_t pn_ = nowNs(); gSt.phaseNs[k] += (pn_ - phT) * 8; phT = pn_; } } while (0)
	if (!gOk) SKIP();
	ShaderObj *vs = dev.vs, *ps = dev.ps;
	if (!vs || !ps || !vs->ok || !ps->ok || !dev.vdecl) SKIP();
	// the frame's statistics the interface code relies on (as the OpenGL renderer)
	if (dev.rs[7] && !gUiNested) gUiWorldDraws++;
	if (!gUiNested) { if (vs->hash == kAptVs) gAptDraws++; else if (vs->hash == kVideoVs) gVideoDraws++; }
	if (!gUiNested && gSS < 1.f && (vs->hash == kAptVs || vs->hash == kVideoVs) && isBack(dev.rt0) && !uiPhase()) { flushBatch(); enterUiPhase(); }
	if (gBat.open)
	{
		if (!dc.upVerts && !gUiNested && batchAppend(dc))
		{
			gDraws++; gDrawsTotal++; gPassDraws++;
			if (Target t; currentTarget(t)) { if (t.color) t.color->content++; if (t.depth && !t.depthUp) t.depth->content++; }
			return;
		}
		flushBatch();
	}
	DeclElem els[64];
	uint32_t nEls = 0;
	{
		size_t n = std::min<size_t>(dev.vdecl->blob.size() / 8, 64);
		for (size_t i = 0; i < n; i++) { DeclElem e; memcpy(&e, dev.vdecl->blob.data() + 8 * i, 8); if (e.stream == 0xff) break; els[nEls++] = e; }
	}
	// interface scaling (HUD panels in the corners)
	float axN = 0, ayN = 0, ax = 0, ay = 0, kUi = 0;
	{
		static std::vector<uint8_t> split;
		split.clear();
		kUi = uiScaleFor(dc, els, nEls, axN, ayN, ax, ay, split);
		if (!split.empty())
		{
			static std::vector<uint8_t> keep;
			keep.swap(split);
			DrawCall d2;
			d2.prim = 4; d2.primCount = dc.primCount; d2.upVerts = keep.data(); d2.upStride = dev.streams[0].stride;
			for (uint32_t q = 0; q < nEls; q++) if (els[q].usage == 0 && els[q].index == 0) { uint32_t s = dev.streams[els[q].stream < 16 ? els[q].stream : 0].stride; if (s) d2.upStride = s; }
			if (dc.upVerts) d2.upStride = dc.upStride;
			gUiNested = true;
			draw(d2);
			gUiNested = false;
			keep.swap(split);
			SKIP();
		}
	}
	Target t;
	if (!currentTarget(t)) SKIP();
	const bool needDepth = t.depth && (dev.rs[7] || dev.rs[14] || dev.rs[52]);
	if (t.depthUp) { t.depth = needDepth ? upDepth(t.depth, t.w, t.h) : nullptr; t.depthUp = false; if (needDepth && !t.depth) SKIP(); }
	PHASE(0);
	bool precise = rt::config.fastShaders && vs->info.relC;
	if (rt::config.fastShaders && !precise)
		for (int i = 0; i < 16 && !precise; i++) if (ps->info.samplerType[i] && dev.tex[i] && (dev.tex[i]->usage & 3)) precise = true;
	VkShaderModule pm = psModule(ps, vs, precise, ps->info.usesFragCoord && t.s != 1.f);
	if (!pm) SKIP();

	// textures: uploaded, mip chains built and in the sampling layout before the pass starts
	VkImageView views[16]; VkSampler samps[16]; uint32_t mask = 0;
	bool selfRead = false;
	bool readsHolder = false;   // reads the texture that holds the target's own contents (see VTex::pendSrc)
	for (int i = 0; i < 16; i++)
	{
		int st = ps->info.samplerType[i] ? ps->info.samplerType[i] : vs->info.samplerType[i];
		if (!st) continue;
		int kind = st == 3 ? 1 : st == 4 ? 2 : 0;
		VTex* tx = nullptr;
		Obj* o = dev.tex[i];
		if (o)
		{
			Obj* ow = texOwner(o);
			int okind = ow->iface == ICube ? 1 : ow->iface == IVolume ? 2 : 0;
			if (okind == kind) tx = readOf(ensureTex(o));   // (a target whose contents a texture holds: read there)
			if (tx && t.color && t.color->pendSrc == tx) readsHolder = true;
			if (tx && (tx == t.color || tx == t.depth)) selfRead = true;
			if (tx && (tx == t.color || (tx == t.depth && needDepth))) tx = feedback(tx, tx == t.color ? t.cLevel : 0, tx == t.color ? t.cLayer : 0);   // reads its own target
			if (tx && ow->mipDirty && tx->levels > 1 && !tx->depth) { genMips(tx); ow->mipDirty = false; }
		}
		if (tx && i == 0 && kind == 0 && ps->hash == 0xfc2bc143afb0d7e0ull) tx = brightPassCopy(tx, t);
		if (!tx) tx = gDummy[kind];
		if (!tx) SKIP();
		toLayout(tx, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		tx->useSerial = gSerial;
		views[i] = tx->sampled;
		samps[i] = sampler(dev.samp[i], tx->levels > 1, tx->noFilter);
		mask |= 1u << i;
	}
	{
		// a draw that does not use the depth buffer does not open a pass with it (a full-screen effect then neither
		// reads nor writes the 10 MB depth buffer); it stays in an open pass that has it
		Target pt = t;
		// The scene copied into a texture, then drawn back over its whole target through that texture (a full-screen
		// effect, one or two triangles, nothing blended, tested or masked): the target's own contents would only be
		// overwritten, so they are not copied back first (1.2 ms a frame at 2690x1260). /sdcard/ra3_noskipback: off.
		static const bool noSkip = access("/sdcard/ra3_noskipback", F_OK) == 0;
		if (readsHolder && !noSkip && t.color && t.color->pendSrc && t.cLevel == 0 && t.cLayer == 0 && !(gInPass && gPass.color == t.color)
			&& dc.primCount <= 2 && (dc.prim == 4 || dc.prim == 5 || dc.prim == 6) && !dev.rs[27] && !dev.rs[15] && (dev.rs[168] & 0xf) == 0xf
			&& (!dev.rs[7] || dev.rs[23] == 8) && !dev.rs[52] && !dev.rs[152]
			&& dev.vp[0] == 0 && dev.vp[1] == 0 && (!dev.vp[2] || dev.vp[2] >= t.w) && (!dev.vp[3] || dev.vp[3] >= t.h)
			&& (!dev.rs[174] || (dev.scissor[0] <= 0 && dev.scissor[1] <= 0 && dev.scissor[2] >= (int32_t)t.w && dev.scissor[3] >= (int32_t)t.h)))
		{
			bool inst = false;
			for (int si = 0; si < 16; si++) if (dev.streams[si].freq & 0xc0000000u) inst = true;
			if (!inst)
			{
				endPass();
				beforeWrite(t.color, true);
				gSt.backSkips++;
				static int n = 0;
				if (n++ < 3) log("vulkan: a full-screen effect redraws its %ux%u target from the copy: no copy back", t.w, t.h);
			}
		}
		if (!needDepth)
		{
			if (gInPass && gPass.color == t.color && gPass.cLevel == t.cLevel && gPass.cLayer == t.cLayer && (gPass.depth == t.depth || !gPass.depth)) pt = gPass;
			else if (t.color) pt.depth = nullptr;
		}
		beginPass(pt);
	}
	PHASE(1);

	// vertex layout
	VtxLayout vl;
	uint32_t streamsUsed = 0;
	bool instanced = false; uint32_t instCount = 1;
	if (!dc.upVerts)
		for (int si = 0; si < 16; si++)
		{
			uint32_t fq = dev.streams[si].freq;
			if (fq & 0x40000000u) { instCount = std::max<uint32_t>(1, fq & 0x3fffffffu); instanced = true; }
			else if (fq & 0x80000000u) instanced = true;
		}
	uint32_t locs = 0, intMask = 0, uintMask = 0;
	// streams with a format the GPU cannot fetch: rewritten as float4s
	ConvLayout conv[15] = {};   // zeroed: the copies are keyed by its bytes
	uint32_t convMask = 0;
	if (!gScaled)
		for (uint32_t k = 0; k < nEls; k++)
		{
			uint8_t ty = els[k].type;
			if ((ty == 5 || ty == 6 || ty == 7 || ty == 13) && shdr::attrLocation(els[k].usage, els[k].index) >= 0) convMask |= 1u << (els[k].stream < 15 ? els[k].stream : 0);
		}
	for (uint32_t k = 0; k < nEls; k++)
	{
		const DeclElem& e = els[k];
		int loc = shdr::attrLocation(e.usage, e.index);
		if (loc < 0 || (locs >> loc & 1)) continue;
		VkFormat f = attrFormat(e.type);
		if (f == VK_FORMAT_UNDEFINED) continue;
		uint32_t si = e.stream < 15 ? e.stream : 0;
		if (dc.upVerts ? si != 0 : !dev.streams[si].vb) continue;
		if (convMask >> si & 1)
		{
			ConvLayout& c = conv[si];
			if (c.n >= 16) continue;
			vl.attr[vl.nAttr++] = {(uint32_t)loc, si, VK_FORMAT_R32G32B32A32_SFLOAT, 16 * c.n};
			c.type[c.n] = e.type; c.off[c.n] = e.offset; c.n++;
			locs |= 1u << loc;
			streamsUsed |= 1u << si;
			continue;
		}
		vl.attr[vl.nAttr++] = {(uint32_t)loc, si, f, e.offset};
		locs |= 1u << loc;
		if (f == VK_FORMAT_R16G16_SINT || f == VK_FORMAT_R16G16B16A16_SINT) intMask |= 1u << loc;
		else if (f == VK_FORMAT_R8G8B8A8_UINT || f == VK_FORMAT_A2B10G10R10_UINT_PACK32) uintMask |= 1u << loc;
		streamsUsed |= 1u << si;
	}
	bool needZero = false;
	for (auto& kv : vs->info.inputs)
		if (kv.second >= 0 && kv.second < 16 && !(locs >> kv.second & 1)) { vl.attr[vl.nAttr++] = {(uint32_t)kv.second, 15, VK_FORMAT_R32G32B32A32_SFLOAT, 0}; locs |= 1u << kv.second; needZero = true; }
	for (uint32_t si = 0; si < 15; si++)
		if (streamsUsed >> si & 1)
		{
			bool perInst = instanced && (dev.streams[si].freq & 0x80000000u);
			uint32_t stride = (convMask >> si & 1) ? 16 * conv[si].n : dc.upVerts ? dc.upStride : dev.streams[si].stride;
			vl.bind[vl.nBind++] = {si, stride, perInst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
		}
	if (needZero) vl.bind[vl.nBind++] = {15, 0, VK_VERTEX_INPUT_RATE_VERTEX};

	int wreg = worldRegOf(vs);
	if (wreg >= 0 && wreg + 3 > std::min(vs->info.numC, 256)) wreg = -1;
	// can this draw start a merged draw
	int iloc[3] = {-1, -1, -1};
	bool batching = wreg >= 0 && batchOn() && !dc.upVerts && dc.indexed && !dc.upIdx && dev.ib && !(dev.ib->usage & 0x200) && !dev.rs[27] && !instanced
		&& !convMask && kUi == 0.f && !gUiNested && !selfRead && !dumping() && vl.nAttr + 3 <= 20 && instLocsOf(vs, iloc);
	for (uint32_t si = 0; si < 15 && batching; si++) if ((streamsUsed >> si & 1) && (dev.streams[si].vb->usage & 0x200)) batching = false;
	RingPos instRp{};
	if (batching && !ringAlloc(kBatchMax * 48, 16, instRp)) batching = false;
	if (batching)
	{
		for (int j = 0; j < 3; j++) vl.attr[vl.nAttr++] = {(uint32_t)iloc[j], kInstBinding, VK_FORMAT_R32G32B32A32_SFLOAT, 16u * j};
		vl.bind[vl.nBind++] = {kInstBinding, 48, VK_VERTEX_INPUT_RATE_INSTANCE};
	}
	VkShaderModule vm = vsModule(vs, intMask, uintMask, wreg, batching ? iloc : nullptr);
	if (!vm) SKIP();
	// pipeline
	const uint32_t* rs = dev.rs;
	PipeKey pk;
	memset(&pk, 0, sizeof pk);
	pk.vs = vm; pk.ps = pm;
	pk.vtx = fnv(vl.attr, sizeof(vl.attr[0]) * vl.nAttr, fnv(vl.bind, sizeof(vl.bind[0]) * vl.nBind, vl.nAttr * 131 + vl.nBind));
	bool blend = rs[27] != 0 && t.color;
	if (blend)
	{
		bool sep = rs[206] != 0;
		pk.blend[0] = 1;
		pk.blend[1] = blendFactor(rs[19], false); pk.blend[2] = blendFactor(rs[20], false); pk.blend[3] = blendOp(rs[171]);
		pk.blend[4] = blendFactor(sep ? rs[207] : rs[19], true); pk.blend[5] = blendFactor(sep ? rs[208] : rs[20], true); pk.blend[6] = blendOp(sep ? rs[209] : rs[171]);
	}
	if (blend)
	{
		// float32 targets cannot blend on every GPU
		static std::unordered_map<int, bool> canBlend;
		auto it = canBlend.find((int)t.color->fmt);
		if (it == canBlend.end())
		{
			VkFormatProperties fp;
			vkGetPhysicalDeviceFormatProperties(vkb::handles().phys, t.color->fmt, &fp);
			it = canBlend.emplace((int)t.color->fmt, (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0).first;
			if (!it->second) log("vulkan: format %d cannot blend: blending off for it", (int)t.color->fmt);
		}
		if (!it->second) memset(pk.blend, 0, sizeof pk.blend);
	}
	pk.colorMask = rs[168] & 15;
	pk.cf = t.color ? t.color->fmt : VK_FORMAT_UNDEFINED;
	pk.df = gPass.depth ? gPass.depth->fmt : VK_FORMAT_UNDEFINED;
	pk.hasStencil = gPass.depth && gPass.depth->stencil;
	pk.topo = topoClass(dc.prim);
	VkPipeline pipe = pipeline(pk, vl);
	if (!pipe) SKIP();
	if (S.pipe != pipe) { vkCmdBindPipeline(C, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); S.pipe = pipe; }
	PHASE(2);

	// dynamic state (only what changed)
	bool full = !S.valid;
	S.valid = true;
	bool hasDepth = gPass.depth != nullptr;
	{
		uint32_t vx = dev.vp[0], vy = dev.vp[1], vw = dev.vp[2], vh = dev.vp[3];
		if (!vw || !vh) { vx = vy = 0; vw = t.w; vh = t.h; }
		else if (t.s != 1.f) { vx = (uint32_t)lroundf(vx * t.s); vy = (uint32_t)lroundf(vy * t.s); vw = std::max(1u, (uint32_t)lroundf(vw * t.s)); vh = std::max(1u, (uint32_t)lroundf(vh * t.s)); }
		VkViewport v{(float)vx, (float)vy, (float)vw, (float)vh, dev.vpZ[0], dev.vpZ[1]};
		if (full || memcmp(&v, &S.vp, sizeof v)) { vkCmdSetViewport(C, 0, 1, &v); S.vp = v; }
		VkRect2D sc{{0, 0}, {t.w, t.h}};
		if (rs[174] && dev.scissor[2] > dev.scissor[0])
		{
			float x0 = dev.scissor[0], y0 = dev.scissor[1], x1 = dev.scissor[2], y1 = dev.scissor[3];
			if (kUi != 0.f) { float s = kUi + 1.f; x0 = ax + (x0 - ax) * s; y0 = ay + (y0 - ay) * s; x1 = ax + (x1 - ax) * s; y1 = ay + (y1 - ay) * s; }   // the panel's clip grows with it
			if (t.s != 1.f) { x0 *= t.s; y0 *= t.s; x1 *= t.s; y1 *= t.s; }
			int32_t ix0 = std::max(0, (int32_t)x0), iy0 = std::max(0, (int32_t)y0), ix1 = std::min((int32_t)t.w, (int32_t)(x1 + 0.5f)), iy1 = std::min((int32_t)t.h, (int32_t)(y1 + 0.5f));
			sc = {{ix0, iy0}, {(uint32_t)std::max(0, ix1 - ix0), (uint32_t)std::max(0, iy1 - iy0)}};
		}
		if (full || memcmp(&sc, &S.sc, sizeof sc)) { vkCmdSetScissor(C, 0, 1, &sc); S.sc = sc; }
	}
	{
		uint32_t cull = rs[22] == 2 ? VK_CULL_MODE_FRONT_BIT : rs[22] == 3 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;   // D3DCULL_CW culls the front (clockwise) faces
		if (full || S.cull != cull) { pSetCullMode(C, cull); S.cull = cull; }
		uint32_t tp = topo(dc.prim);
		if (full || S.topo != tp) { pSetTopology(C, (VkPrimitiveTopology)tp); S.topo = tp; }
		uint32_t dt = rs[7] && hasDepth, dw = rs[14] && hasDepth, dcmp = cmpOp(rs[23]);
		if (full || S.dTest != dt) { pSetDepthTest(C, dt); S.dTest = dt; }
		if (full || S.dWrite != dw) { pSetDepthWrite(C, dw); S.dWrite = dw; }
		if (full || S.dCmp != dcmp) { pSetDepthCompare(C, (VkCompareOp)dcmp); S.dCmp = dcmp; }
		uint32_t stOn = rs[52] && pk.hasStencil;
		if (full || S.sTest != stOn) { pSetStencilTest(C, stOn); S.sTest = stOn; }
		uint32_t ops[4] = {(uint32_t)stOp(rs[53]), (uint32_t)stOp(rs[55]), (uint32_t)stOp(rs[54]), (uint32_t)cmpOp(rs[56])};
		if (full || memcmp(ops, S.sOps, sizeof ops)) { pSetStencilOp(C, VK_STENCIL_FACE_FRONT_AND_BACK, (VkStencilOp)ops[0], (VkStencilOp)ops[1], (VkStencilOp)ops[2], (VkCompareOp)ops[3]); memcpy(S.sOps, ops, sizeof ops); }
		uint32_t mr = rs[58] & 255, mw = rs[59] & 255, ref = rs[57] & 255;
		if (full || S.sMaskR != mr) { vkCmdSetStencilCompareMask(C, VK_STENCIL_FACE_FRONT_AND_BACK, mr); S.sMaskR = mr; }
		if (full || S.sMaskW != mw) { vkCmdSetStencilWriteMask(C, VK_STENCIL_FACE_FRONT_AND_BACK, mw); S.sMaskW = mw; }
		if (full || S.sRef != ref) { vkCmdSetStencilReference(C, VK_STENCIL_FACE_FRONT_AND_BACK, ref); S.sRef = ref; }
		float bias, slope;
		memcpy(&bias, &rs[195], 4); memcpy(&slope, &rs[175], 4);
		uint32_t bon = (bias != 0.f || slope != 0.f) && hasDepth;
		if (full || S.biasOn != bon) { pSetDepthBiasEnable(C, bon); S.biasOn = bon; }
		if (bon && (full || S.bias[0] != bias || S.bias[1] != slope)) { vkCmdSetDepthBias(C, bias * 16777216.f, 0.f, slope); S.bias[0] = bias; S.bias[1] = slope; }
		uint32_t bf = rs[193];
		float bc[4] = {((bf >> 16) & 255) / 255.f, ((bf >> 8) & 255) / 255.f, (bf & 255) / 255.f, ((bf >> 24) & 255) / 255.f};
		if (full || memcmp(bc, S.blendC, sizeof bc)) { vkCmdSetBlendConstants(C, bc); memcpy(S.blendC, bc, sizeof bc); }
	}

	PHASE(3);
	// constants
	for (int attempt = 0;; attempt++)
	{
		static uint8_t blk[shdr::kVkConstRange];
		VkDeviceSize off[2] = {0, 0}; size_t chunk[2] = {~(size_t)0, ~(size_t)0};
		uint32_t blkSize[2] = {0, 0};
		for (int stage = 0; stage < 2; stage++)
		{
			ShaderObj* sh = stage ? ps : vs;
			// (the layout searches the shader text: once per shader, not per draw)
			if (sh->vkCl[0] < 0) { shdr::VkConstLayout l = shdr::vkConstLayout(sh->info); sh->vkCl[0] = l.ints; sh->vkCl[1] = l.nc; sh->vkCl[2] = (int32_t)l.cOff; sh->vkCl[3] = (int32_t)l.size; }
			shdr::VkConstLayout cl; cl.ints = sh->vkCl[0] != 0; cl.nc = sh->vkCl[1]; cl.cOff = (uint32_t)sh->vkCl[2]; cl.size = (uint32_t)sh->vkCl[3];
			if (!cl.size) continue;
			uint32_t nreg = (uint32_t)cl.nc, size = cl.size;
			const float* src = stage ? dev.psF : dev.vsF;
			if (!stage && wreg >= 0 && !sh->info.relC)
			{
				// the same block as the last draw's (World rows excepted, zero there): compared in place, nothing built
				ConstCache& cc = gCC[0];
				uint32_t w3 = (uint32_t)wreg + 3;
				if (cc.chunk < F->chunks.size() && cc.data.size() == size && w3 <= nreg
					&& (!cl.ints || !memcmp(cc.data.data(), dev.vsI, 256))
					&& !memcmp(cc.data.data() + cl.cOff, src, 16u * wreg)
					&& !memcmp(cc.data.data() + cl.cOff + 16u * w3, src + 4 * w3, 16u * (nreg - w3)))
				{
					off[0] = cc.off; chunk[0] = cc.chunk; blkSize[0] = cl.size;
					continue;
				}
			}
			if (cl.ints) memcpy(blk, stage ? dev.psI : dev.vsI, 256);
			if (!stage && sh->info.relC)
			{
				// relative addressing reads the shader's own def'd constants from the registers too (particle tables);
				// only as far as the shader can reach
				if (!sh->info.relN)
				{
					int m = sh->info.numCDirect;
					for (auto& c : sh->info.ctab) if (c.regSet == 2) m = std::max(m, (int)(c.regIndex + std::max(1u, c.regCount)));
					for (auto& d : sh->info.defF) m = std::max(m, d.first + 1);
					sh->info.relN = std::max(1, std::min(256, m));
				}
				nreg = std::min<uint32_t>(nreg, sh->info.relN);
				size = cl.cOff + 16 * nreg;
				memcpy(blk + cl.cOff, src, 16 * nreg);
				for (auto& d : sh->info.defF) if (d.first >= 0 && (uint32_t)d.first < nreg) memcpy(blk + cl.cOff + 16 * d.first, d.second.data(), 16);
			}
			if (!stage && wreg >= 0)
			{
				// the World rows travel in push constants: zero here, so draws of other objects share the block
				memcpy(blk + cl.cOff, src, 16 * nreg);
				memset(blk + cl.cOff + 16 * wreg, 0, 48);
				if (!writeConsts(stage, blk, size, off[stage], chunk[stage])) SKIP();
			}
			else if (!stage && sh->info.relC) { if (!writeConsts(stage, blk, size, off[stage], chunk[stage])) SKIP(); }
			else if (!writeConsts2(stage, (const uint8_t*)(stage ? dev.psI : dev.vsI), cl.ints ? 256 : 0, (const uint8_t*)src, 16 * nreg, off[stage], chunk[stage])) SKIP();
			blkSize[stage] = cl.size;   // the shader's whole block (the range must cover what it declares)
		}
		// both blocks must come from one chunk (one descriptor set): rewrite the other one if they differ
		if (chunk[0] != ~(size_t)0 && chunk[1] != ~(size_t)0 && chunk[0] != chunk[1])
		{
			if (attempt >= 2) SKIP();
			gCC[0].chunk = gCC[1].chunk = ~(size_t)0;   // the ring moved to a new chunk: write both there
			continue;
		}
		size_t ch = chunk[0] != ~(size_t)0 ? chunk[0] : chunk[1] != ~(size_t)0 ? chunk[1] : F->chunk;
		if (ch >= F->chunks.size()) { RingPos rp; if (!ringAlloc(16, 16, rp)) SKIP(); ch = rp.chunk; }
		VkDescriptorSet cs = F->chunks[ch].constSet[constClass(blkSize[0]) | constClass(blkSize[1]) << 2];
		uint32_t o2[2] = {(uint32_t)off[0], (uint32_t)off[1]};
		if (S.constSet != cs || S.constOff[0] != o2[0] || S.constOff[1] != o2[1])
		{
			vkCmdBindDescriptorSets(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gLayout, 0, 1, &cs, 2, o2);
			S.constSet = cs; S.constOff[0] = o2[0]; S.constOff[1] = o2[1];
		}
		break;
	}
	{
		Push p{};
		p.ui[0] = axN; p.ui[1] = ayN; p.ui[2] = kUi;
		uint32_t vw = dev.vp[2] ? (uint32_t)lroundf(dev.vp[2] * t.s) : t.w, vh = dev.vp[3] ? (uint32_t)lroundf(dev.vp[3] * t.s) : t.h;
		p.hp[0] = vw ? 1.f / vw : 0.f; p.hp[1] = vh ? 1.f / vh : 0.f;
		p.bgra = 0;
		for (int i = 0; i < 16; i++) { if (dev.vsB[i]) p.vsb |= 1u << i; if (dev.psB[i]) p.psb |= 1u << i; }
		p.at[0] = rs[15] ? (float)rs[25] : 0.f; p.at[1] = (rs[24] & 255) / 255.f;
		if (wreg >= 0 && !batching) memcpy(p.w, dev.vsF + 4 * wreg, 48);
		if (!S.pushValid || memcmp(&p, &S.push, sizeof p)) { vkCmdPushConstants(C, gLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p); S.push = p; S.pushValid = true; }
	}
	PHASE(4);
	// textures
	if (mask)
	{
		bool same = S.texSet && S.texMask == mask;
		for (int i = 0; i < 16 && same; i++) if (mask >> i & 1) same = S.texViews[i] == views[i] && S.texSamp[i] == samps[i];
		uint64_t tkey = 0;
		if (!same)
		{
			tkey = mask;
			for (int i = 0; i < 16; i++) if (mask >> i & 1) { tkey = (tkey ^ (uint64_t)views[i]) * 0x9e3779b97f4a7c15ull; tkey = (tkey ^ (uint64_t)samps[i]) * 0xc2b2ae3d27d4eb4full; }
			auto it = F->texSets.find(tkey);
			if (it != F->texSets.end() && it->second.mask == mask)
			{
				bool eq = true;
				for (int i = 0; i < 16 && eq; i++) if (mask >> i & 1) eq = it->second.views[i] == views[i] && it->second.samps[i] == samps[i];
				if (eq)
				{
					VkDescriptorSet set = it->second.set;
					vkCmdBindDescriptorSets(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gLayout, 1, 1, &set, 0, nullptr);
					S.texSet = set; S.texMask = mask;
					memcpy(S.texViews, views, sizeof views); memcpy(S.texSamp, samps, sizeof samps);
					same = true;
				}
			}
		}
		if (!same)
		{
			VkDescriptorSet set = allocTexSet();
			if (!set) SKIP();
			VkDescriptorImageInfo ii[16]; VkWriteDescriptorSet w[16]; uint32_t nw = 0;
			for (int i = 0; i < 16; i++)
				if (mask >> i & 1)
				{
					ii[nw] = {samps[i], views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
					w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
					w[nw].dstSet = set; w[nw].dstBinding = i; w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[nw].pImageInfo = &ii[nw];
					nw++;
				}
			vkUpdateDescriptorSets(D, nw, w, 0, nullptr);
			gSt.descSets++;
			vkCmdBindDescriptorSets(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gLayout, 1, 1, &set, 0, nullptr);
			S.texSet = set; S.texMask = mask;
			memcpy(S.texViews, views, sizeof views); memcpy(S.texSamp, samps, sizeof samps);
			Frame::TexSetEntry e{set, mask, {}, {}};
			memcpy(e.views, views, sizeof views); memcpy(e.samps, samps, sizeof samps);
			F->texSets[tkey] = e;
		}
	}

	PHASE(5);
	// vertex and index data
	const uint32_t nv = (uint32_t)primVertices(dc.prim, dc.primCount);
	if (!nv) SKIP();
	int32_t vtxOff = dc.indexed ? dc.baseVertex : 0;
	if (dc.upVerts)
	{
		uint32_t nverts = dc.indexed ? dc.minIndex + dc.numVertices : nv;
		RingPos rp;
		if (convMask & 1)
		{
			if (!ringAlloc((VkDeviceSize)nverts * 16 * conv[0].n, 16, rp)) SKIP();
			convertVerts(conv[0], (const uint8_t*)dc.upVerts, dc.upStride, nverts, (float*)rp.ptr);
		}
		else
		{
			if (!ringAlloc((VkDeviceSize)nverts * dc.upStride, 16, rp)) SKIP();
			memcpy(rp.ptr, dc.upVerts, (size_t)nverts * dc.upStride);
		}
		VkDeviceSize o = rp.off;
		vkCmdBindVertexBuffers(C, 0, 1, &rp.buf, &o);
		vtxOff = 0;
	}
	else
	{
		// dynamic streams: the vertices this draw uses copied to the ring (the game rewrites them for the next draw)
		uint32_t useMin = dc.minIndex, useCount = dc.numVertices;
		bool anyRing = false;
		for (uint32_t si = 0; si < 15; si++)
			if ((streamsUsed >> si & 1) && (dev.streams[si].vb->usage & 0x200) && !(instanced && (dev.streams[si].freq & 0x80000000u))) anyRing = true;
		if (anyRing && dc.indexed && !dc.upIdx && dev.ib && dev.ib->data && (uint64_t)(dc.startIndex + nv) * (dev.ib->fmt == 102 ? 4 : 2) <= dev.ib->size)
		{
			const uint8_t* ip = (const uint8_t*)guest::host(dev.ib->data) + (uint64_t)dc.startIndex * (dev.ib->fmt == 102 ? 4 : 2);
			uint32_t lo = 0xffffffffu, hi = 0;
			if (dev.ib->fmt == 102) for (uint32_t i = 0; i < nv; i++) { uint32_t v; memcpy(&v, ip + 4 * i, 4); lo = std::min(lo, v); hi = std::max(hi, v); }
			else for (uint32_t i = 0; i < nv; i++) { uint16_t v; memcpy(&v, ip + 2 * i, 2); lo = std::min<uint32_t>(lo, v); hi = std::max<uint32_t>(hi, v); }
			useMin = lo; useCount = hi - lo + 1;
		}
		if (anyRing && dc.indexed) vtxOff = -(int32_t)useMin;
		for (uint32_t si = 0; si < 15; si++)
		{
			if (!(streamsUsed >> si & 1)) continue;
			Stream& st = dev.streams[si];
			bool perInst = instanced && (st.freq & 0x80000000u);
			VkBuffer b = VK_NULL_HANDLE; VkDeviceSize o = 0;
			if (!perInst && (st.vb->usage & 0x200) && st.vb->data && st.stride)
			{
				int64_t first = dc.indexed ? (int64_t)dc.baseVertex + useMin : dc.baseVertex;
				int64_t count = dc.indexed ? useCount : nv;
				int64_t avail = ((int64_t)st.vb->size - (int64_t)st.offset) / (int64_t)st.stride - first;
				if (count > avail) count = avail;
				RingPos rp;
				bool cv = convMask >> si & 1;
				if (first >= 0 && count > 0 && ringAlloc((VkDeviceSize)count * (cv ? 16 * conv[si].n : st.stride), 16, rp))
				{
					const uint8_t* src = (const uint8_t*)guest::host(st.vb->data) + st.offset + (uint64_t)first * st.stride;
					if (cv) convertVerts(conv[si], src, st.stride, (uint32_t)count, (float*)rp.ptr);
					else memcpy(rp.ptr, src, (size_t)count * st.stride);
					b = rp.buf; o = rp.off;
				}
			}
			if (!b && (convMask >> si & 1))
			{
				// a static buffer rewritten once per version (and per layout)
				// many terrain patches share one buffer at different offsets: one copy per buffer (and offset phase),
				// the offset becomes a vertex index into it
				if (!st.vb->data || !st.stride || st.offset >= st.vb->size) SKIP();
				uint32_t phase = st.offset % st.stride, first = st.offset / st.stride;
				ConvBuf& cb = gConv[{st.vb, phase}];
				uint64_t key = fnv(&conv[si], sizeof conv[si], st.stride * 1000003ull + phase);
				uint32_t outStride = 16 * conv[si].n;
				if (!cb.buf || cb.ver != st.vb->ver || cb.key != key)
				{
					uint32_t n = (st.vb->size - phase) / st.stride;
					VBuf* nb = new VBuf;
					VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
					bi.size = std::max<VkDeviceSize>(16, (VkDeviceSize)n * outStride); bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
					VmaAllocationCreateInfo ai{}; ai.usage = VMA_MEMORY_USAGE_AUTO; ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
					VmaAllocationInfo inf;
					if (!vkOk(vmaCreateBuffer(gA, &bi, &ai, &nb->buf, &nb->mem, &inf), "converted vertex buffer")) { delete nb; SKIP(); }
					nb->map = (uint8_t*)inf.pMappedData; nb->size = (uint32_t)bi.size;
					convertVerts(conv[si], (const uint8_t*)guest::host(st.vb->data) + phase, st.stride, n, (float*)nb->map);
					vmaFlushAllocation(gA, nb->mem, 0, VK_WHOLE_SIZE);
					if (cb.buf) destroyBuf(cb.buf);
					cb.buf = nb; cb.ver = st.vb->ver; cb.key = key;
					gSt.convRebuilds++;
					static int nl = 0;
					if (nl++ < 6) log("vulkan: vertex buffer of %u vertices rewritten as floats (%u elements)", n, conv[si].n);
				}
				st.vb->lastUse = glr::frameNo();
				b = cb.buf->buf;
				int64_t base = (int64_t)first + (perInst ? 0 : (dc.indexed ? (int64_t)dc.baseVertex - vtxOff : dc.baseVertex));
				if (base < 0) SKIP();
				o = (VkDeviceSize)base * outStride;
			}
			if (!b)
			{
				VBuf* vb = ensureBuf(st.vb, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
				if (!vb) SKIP();
				b = vb->buf;
				int64_t base = perInst ? 0 : (dc.indexed ? (int64_t)dc.baseVertex - vtxOff : dc.baseVertex);
				int64_t oo = (int64_t)st.offset + base * (int64_t)st.stride;
				if (oo < 0) SKIP();
				o = (VkDeviceSize)oo;
			}
			vkCmdBindVertexBuffers(C, si, 1, &b, &o);
		}
	}
	if (needZero) { VkDeviceSize zo = 0; vkCmdBindVertexBuffers(C, 15, 1, &gZeroVb, &zo); }
	if (batching) { VkDeviceSize io = instRp.off; vkCmdBindVertexBuffers(C, kInstBinding, 1, &instRp.buf, &io); }
	if (!dc.indexed) vkCmdDraw(C, nv, instCount, 0, 0);
	else if (dc.upIdx)
	{
		bool wide = dc.upIdxFmt == 102;
		RingPos rp;
		if (!ringAlloc((VkDeviceSize)nv * (wide ? 4 : 2), 16, rp)) SKIP();
		memcpy(rp.ptr, dc.upIdx, (size_t)nv * (wide ? 4 : 2));
		vkCmdBindIndexBuffer(C, rp.buf, rp.off, wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
		vkCmdDrawIndexed(C, nv, 1, 0, vtxOff, 0);
	}
	else if (dev.ib)
	{
		bool wide = dev.ib->fmt == 102;
		uint32_t isz = wide ? 4 : 2;
		VkIndexType it = wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
		RingPos rp;
		if ((dev.ib->usage & 0x200) && dev.ib->data && (uint64_t)(dc.startIndex + nv) * isz <= dev.ib->size && ringAlloc((VkDeviceSize)nv * isz, 16, rp))
		{
			memcpy(rp.ptr, (const uint8_t*)guest::host(dev.ib->data) + (uint64_t)dc.startIndex * isz, (size_t)nv * isz);
			vkCmdBindIndexBuffer(C, rp.buf, rp.off, it);
			vkCmdDrawIndexed(C, nv, instCount, 0, vtxOff, 0);
		}
		else
		{
			VBuf* ib = ensureBuf(dev.ib, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
			if (!ib) SKIP();
			vkCmdBindIndexBuffer(C, ib->buf, 0, it);
			if (batching)
			{
				gBat.rows = (float*)instRp.ptr; gBat.nv = nv; gBat.first = dc.startIndex; gBat.vtxOff = vtxOff;
				batchOpen(dc, wreg);
			}
			else vkCmdDrawIndexed(C, nv, instCount, dc.startIndex, vtxOff, 0);
		}
	}
	gDraws++; gDrawsTotal++; gPassDraws++;
	PHASE(6);
	if (dumping())
	{
		std::string de;
		for (uint32_t k = 0; k < nEls; k++) { char b2[24]; snprintf(b2, sizeof b2, " %u.%u:t%u", els[k].usage, els[k].index, els[k].type); de += b2; }
		log("vkdump pass %d draw: vs %016llx ps %016llx prim %u n %u idx %d rt %ux%u f%d depth %d | z %u zw %u zf %u cull %u blend %u %u/%u cw %x st %u f%u ref %u m%x/%x ops %u/%u/%u at %u/%u bias %x/%x vp %u,%u,%u,%u z%g..%g sc %u [%d,%d,%d,%d] tex %x |%s",
			gDumpPass, (unsigned long long)vs->hash, (unsigned long long)ps->hash, dc.prim, dc.primCount, (int)dc.indexed, t.w, t.h, t.color ? (int)t.color->fmt : -1, t.depth ? (int)t.depth->fmt : -1,
			rs[7], rs[14], rs[23], rs[22], rs[27], rs[19], rs[20], rs[168], rs[52], rs[56], rs[57], rs[58], rs[59], rs[53], rs[54], rs[55], rs[15], rs[24], rs[195], rs[175],
			dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3], (double)dev.vpZ[0], (double)dev.vpZ[1], rs[174], dev.scissor[0], dev.scissor[1], dev.scissor[2], dev.scissor[3], mask, de.c_str());
	}
	if (t.color) t.color->content++;
	if (t.depth) t.depth->content++;
}

void stretchRect(Obj* src, const int32_t* sr, Obj* dst, const int32_t* dr, uint32_t filter)
{
	std::lock_guard<std::recursive_mutex> l(gMu);
	if (!gOk) return;
	flushBatch();
	ensureBack();
	// (sizes of the images: a scaled target's rectangles scaled too)
	auto side = [&](Obj* o, VTex*& t, uint32_t& level, uint32_t& layer, uint32_t& w, uint32_t& h) {
		if (isBack(o)) { t = uiPhase() ? gBack : gBackLow; level = layer = 0; w = t ? t->w : backW; h = t ? t->h : backH; return; }
		Obj* ow = texOwner(o);
		t = ensureTex(o);
		level = o->iface == ISurface ? o->level : 0;
		layer = ow->iface == ICube && o->iface == ISurface ? o->face : 0;
		w = std::max(1u, (t ? t->w : ow->w) >> level); h = std::max(1u, (t ? t->h : ow->h) >> level);
	};
	VTex *s, *d; uint32_t sl, sa, sw, sh, dl, da, dw, dh;
	side(src, s, sl, sa, sw, sh);
	side(dst, d, dl, da, dw, dh);
	if (!s || !d || s == d) return;
	if (s->depth || d->depth) { static int n = 0; if (n++ < 4) log("vulkan: depth StretchRect not supported"); return; }
	int32_t a[4] = {0, 0, (int32_t)sw, (int32_t)sh}, b[4] = {0, 0, (int32_t)dw, (int32_t)dh};
	if (sr) { memcpy(a, sr, 16); if (s->ss != 1.f) for (int i = 0; i < 4; i++) a[i] = (int32_t)lroundf(a[i] * s->ss); }
	if (dr) { memcpy(b, dr, 16); if (d->ss != 1.f) for (int i = 0; i < 4; i++) b[i] = (int32_t)lroundf(b[i] * d->ss); }
	if (s->ss != d->ss) filter = 2;   // between the scaled 3D and full size: filtered
	if (sl == 0 && dl == 0 && sa == 0 && da == 0 && a[0] == 0 && a[1] == 0 && a[2] == (int32_t)sw && a[3] == (int32_t)sh && b[0] == 0 && b[1] == 0 && b[2] == (int32_t)dw && b[3] == (int32_t)dh
		&& swapCopy(s, d))
	{
		if (dumping()) { log("vkdump stretch (swapped) %ux%u f%d -> %ux%u f%d", sw, sh, (int)s->fmt, dw, dh, (int)d->fmt); dumpTarget(d, 0, 0, "copy"); }
		return;
	}
	if (blitTo(s, sl, a, d, dl, da, b, filter == 2))
	{
		if (dumping()) { log("vkdump stretch (draw) %ux%u f%d [%d,%d,%d,%d] -> %ux%u f%d [%d,%d,%d,%d]", sw, sh, (int)s->fmt, a[0], a[1], a[2], a[3], dw, dh, (int)d->fmt, b[0], b[1], b[2], b[3]); dumpTarget(d, dl, da, "copy"); }
		return;
	}
	endPass();
	beforeWrite(d, false);
	s = readOf(s);
	toLayout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	toLayout(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	VkImageBlit bl{};
	bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, sl, sa, 1}; bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dl, da, 1};
	bl.srcOffsets[0] = {a[0], a[1], 0}; bl.srcOffsets[1] = {a[2], a[3], 1};
	bl.dstOffsets[0] = {b[0], b[1], 0}; bl.dstOffsets[1] = {b[2], b[3], 1};
	vkCmdBlitImage(C, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filter == 2 && !s->noFilter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
	if (dumping()) { log("vkdump stretch %ux%u f%d [%d,%d,%d,%d] -> %ux%u f%d [%d,%d,%d,%d]", sw, sh, (int)s->fmt, a[0], a[1], a[2], a[3], dw, dh, (int)d->fmt, b[0], b[1], b[2], b[3]); d->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; dumpTarget(d, dl, da, "copy"); }
	s->useSerial = d->useSerial = gSerial;
	d->content++;
}

// the frame goes to the GPU (from the recording thread, after its commands); at most one frame waits there
void submitFrame(const VkCommandBuffer* cbs, uint32_t n, VkFence fence, VkSemaphore acq, int presentIdx)
{
	if (!cq::gOn) { vkb::submit(cbs, n, fence, acq, presentIdx); return; }
	sealStores(true);
	VkCommandBuffer c[2] = {cbs[0], n > 1 ? cbs[1] : VK_NULL_HANDLE};
	cq::q([c, n, fence, acq, presentIdx] { vkb::submit(c, n, fence, acq, presentIdx); });
	cq::frameDone(gSerial);
	cq::publish();
	cq::waitFrame(gSerial - 1);   // the frame before is on the GPU: the game runs at most one frame ahead of the recording
}

int recordTid() { return cq::gOn ? cq::tid.load() : -1; }

bool present(int sw, int sh)
{
	std::lock_guard<std::recursive_mutex> l(gMu);
	flushBatch();
	CpuTimer ct;
	struct PresentTimer { uint64_t t0 = nowNs(); ~PresentTimer() { gSt.presentNs += nowNs() - t0; } } pt;
	if (!gOk) return false;
	static bool everDrew = false;
	if (gDrawsTotal) everDrew = true;
	uint32_t frame = glr::frameNo();
	if (!everDrew)
	{
		// nothing of the game yet: the caller shows the start-up console; the recorded frame (uploads) goes out now
		endPass();
		vkEndCommandBuffer(C);
		VkCommandBuffer cbs[2]; uint32_t n = 0;
		if (F->upUsed) { vkEndCommandBuffer(F->up); cbs[n++] = F->up; }
		cbs[n++] = C;
		submitFrame(cbs, n, F->fence, VK_NULL_HANDLE, -1);
		gSerial++; gFi = (gFi + 1) % kFrames; beginFrame();
		return false;
	}
	ensureBack();
	endPass();
	uint32_t idx = 0; VkImage img = VK_NULL_HANDLE; VkExtent2D ext{}; VkFormat fmt = VK_FORMAT_UNDEFINED;
	uint32_t gen = 0;
	if (vkb::rebuildPending()) cq::waitIdle();   // the old swapchain's images may still be in queued commands
	enterUiPhase();   // (a frame without an interface: its 3D upscaled now)
	bool have = vkb::acquire(F->acq, idx, img, ext, fmt, gen);
	// pre-rotation: the screen image is the landscape picture turned; rectangles move by the Android guide's table
	const int rot = have ? vkb::rotation() : 0;
	const VkExtent2D pext = rot ? VkExtent2D{ext.height, ext.width} : ext;
	auto rotRect = [&](VkRect2D r) -> VkRect2D {
		if (rot == 1) return {{(int32_t)pext.width - (int32_t)r.extent.height - r.offset.y, r.offset.x}, {r.extent.height, r.extent.width}};
		if (rot == 3) return {{r.offset.y, (int32_t)pext.height - (int32_t)r.extent.width - r.offset.x}, {r.extent.height, r.extent.width}};
		return r;
	};
	auto rotVp = [&](VkViewport v) -> VkViewport {
		if (rot == 1) return {(float)pext.width - v.height - v.y, v.x, v.height, v.width, v.minDepth, v.maxDepth};
		if (rot == 3) return {v.y, (float)pext.height - v.width - v.x, v.height, v.width, v.minDepth, v.maxDepth};
		return v;
	};
	static uint32_t lastGen = 0;
	if (have && gen != lastGen)
	{
		// a new swapchain (the old images are gone, their handles may come back): new views
		cq::waitIdle();
		for (auto& kv : gSwapViews) vkDestroyImageView(D, kv.second, nullptr);
		gSwapViews.clear();
		lastGen = gen;
	}
	if (have)
	{
		// letterbox the back buffer (as the OpenGL renderer)
		sw = (int)ext.width; sh = (int)ext.height;
		double sa = (double)sw / sh, ba = (double)backW / backH;
		int vw = sw, vh = sh, vx = 0, vy = 0;
		if (sa > ba) { vw = (int)(sh * ba); vx = (sw - vw) / 2; } else { vh = (int)(sw / ba); vy = (sh - vh) / 2; }
		{
			int rl = 0, rr = 0;
			hud::reserves(sw, sh, rl, rr);
			if (vx < rl || vx + vw > sw - rr)
			{
				int aw = sw - rl - rr;
				vw = std::min(aw, (int)(sh * ba)); vh = (int)(vw / ba);
				vx = rl + (aw - vw) / 2; vy = (sh - vh) / 2;
			}
		}
		input::setView(vx, vy, vw, vh, (int)backW, (int)backH);
		// Menus are Flash movies laid out for 16:9: on a wider picture the parts parked off the stage come into view.
		// Outside a battle everything beyond the centred 16:9 area is covered: blurred (menus) or black (loading
		// screens, videos). The blur: the back buffer halved three times, its 16:9 stage zoomed to fill the screen
		// width, stretched into the bars (as the OpenGL renderer's blur shader)
		bool inGame, blur;
		sideBars(inGame, blur);
		int cw = vh * 16 / 9;
		bool bars = !inGame && vw > cw + 4;
		int cx = vx + (vw - cw) / 2;
		VTex* blurSrc = nullptr;
		if (bars && blur)
		{
			static VTex* chain[3] = {};
			Fmt f; f.vk = VK_FORMAT_B8G8R8A8_UNORM;
			VTex* prev = readOf(gBack);
			for (int k = 0; k < 3; k++)
			{
				uint32_t w = std::max(1u, backW >> (k + 1)), h = std::max(1u, backH >> (k + 1));
				if (chain[k] && (chain[k]->w != w || chain[k]->h != h)) { destroyTex(chain[k]); chain[k] = nullptr; }
				if (!chain[k]) chain[k] = createTex(w, h, 1, 1, 1, false, false, f, true, VkComponentMapping{});
				if (!chain[k]) { prev = nullptr; break; }
				int32_t sr[4] = {0, 0, (int32_t)prev->w, (int32_t)prev->h}, dr[4] = {0, 0, (int32_t)w, (int32_t)h};
				blitTo(prev, 0, sr, chain[k], 0, 0, dr, true);
				prev = chain[k];
			}
			if (prev) { toLayout(prev, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); blurSrc = prev; }
		}
		// the upscaler (upscale.h): SGSR in the screen pass; FSR's EASU first into a picture of the letterbox's size,
		// its RCAS in the screen pass
		int upKind = 0;
		VTex* upSrc = readOf(gBack);
		{
			static bool logged = false;
			int mode = gSS < 1.f ? up::kBilinear : rt::config.upscaler;   // (the 3D scaled: upscaled before the interface)
			if (!logged) { logged = true; log("vulkan: upscaler %s (%ux%u -> %dx%d)", up::name(mode), backW, backH, vw, vh); }
			if (mode == up::kSgsr) upKind = 1;
			else if (mode == up::kFsr && vw > 0 && vh > 0)
			{
				static VTex* easu = nullptr;
				if (easu && (easu->w != (uint32_t)vw || easu->h != (uint32_t)vh)) { destroyTex(easu); easu = nullptr; }
				if (!easu) { Fmt f; f.vk = VK_FORMAT_R8G8B8A8_UNORM; easu = createTex((uint32_t)vw, (uint32_t)vh, 1, 1, 1, false, false, f, true, VkComponentMapping{}); }
				if (easu)
				{
					int32_t sr[4] = {0, 0, (int32_t)upSrc->w, (int32_t)upSrc->h}, dr[4] = {0, 0, vw, vh};
					if (blitTo(upSrc, 0, sr, easu, 0, 0, dr, true, 2, (float)upSrc->w, (float)upSrc->h)) { upSrc = easu; upKind = 3; }
				}
			}
		}
		toLayout(readOf(gBack), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		toLayout(upSrc, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		// one pass on the screen image: cleared black, the back buffer drawn into the letterbox, the blurred bars,
		// the on-screen buttons
		barrier(C, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		VkImageView& view = gSwapViews[img];
		if (!view)
		{
			VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
			vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt; vi.subresourceRange = rng;
			vkCreateImageView(D, &vi, nullptr, &view);
		}
		rectPipeline(fmt);
		VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		ca.imageView = view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ca.clearValue.color = {{0.f, 0.f, 0.f, 1.f}};
		VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
		ri.renderArea = {{0, 0}, pext}; ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
		pBeginRendering(C, &ri);
		{
			const float full[4] = {0.f, 0.f, 1.f, 1.f};
			VkViewport v{(float)vx, (float)vy, (float)vw, (float)vh, 0.f, 1.f};
			VkRect2D sc{{std::max(0, vx), std::max(0, vy)}, {(uint32_t)std::min(vw, sw - std::max(0, vx)), (uint32_t)std::min(vh, sh - std::max(0, vy))}};
			blitInPass(upSrc, full, 0.f, true, rotVp(v), rotRect(sc), fmt, rot, upKind, (float)upSrc->w, (float)upSrc->h);
		}
		if (blurSrc)
		{
			float fz = std::min(1.f, (float)backH * 16.f / 9.f / backW), u0 = (1.f - fz) / 2.f;
			float vspan = std::min(1.f, (float)sh * cw / ((float)vh * sw)), v0 = 0.5f - 0.5f * vspan;
			auto bar = [&](int x0, int x1) {
				x0 = std::max(0, x0); x1 = std::min(sw, x1);
				if (x1 <= x0) return;
				float uv[4] = {u0 + fz * x0 / sw, v0, u0 + fz * x1 / sw, v0 + vspan};
				VkViewport v{(float)x0, 0.f, (float)(x1 - x0), (float)sh, 0.f, 1.f};
				VkRect2D sc{{x0, 0}, {(uint32_t)(x1 - x0), (uint32_t)sh}};
				blitInPass(blurSrc, uv, 0.f, true, rotVp(v), rotRect(sc), fmt, rot);
			};
			bar(0, cx); bar(cx + cw, sw);
		}
		else if (bars)
		{
			// black bars over the parts of the picture beyond the 16:9 stage
			VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
			a.clearValue.color = {{0.f, 0.f, 0.f, 1.f}};
			VkClearRect cr[2] = {{rotRect({{0, 0}, {(uint32_t)std::max(1, cx), (uint32_t)sh}}), 0, 1}, {rotRect({{std::min(cx + cw, sw - 1), 0}, {(uint32_t)std::max(1, sw - cx - cw), (uint32_t)sh}}), 0, 1}};
			vkCmdClearAttachments(C, 1, &a, 2, cr);
		}
		if (gRectPipe)
		{
			static std::vector<HudRect> rects;
			hudRects(sw, sh, rects);
			if (!rects.empty())
			{
				vkCmdBindPipeline(C, VK_PIPELINE_BIND_POINT_GRAPHICS, gRectPipe);
				VkViewport v{0.f, 0.f, (float)pext.width, (float)pext.height, 0.f, 1.f};
				VkRect2D sc{{0, 0}, pext};
				vkCmdSetViewport(C, 0, 1, &v); vkCmdSetScissor(C, 0, 1, &sc);
				for (const HudRect& q : rects)
				{
					// Vulkan clip space: y down
					float pc[8] = {2.f * q.x / sw - 1.f, 2.f * q.y / sh - 1.f, 2.f * (q.x + q.w) / sw - 1.f, 2.f * (q.y + q.h) / sh - 1.f, q.r, q.g, q.b, q.a};
					// turned with the screen image: clip (x, y) -> (-y, x) for 90 degrees, (y, -x) for 270
					if (rot == 1) { float x0 = pc[0], y0 = pc[1], x1 = pc[2], y1 = pc[3]; pc[0] = -y1; pc[1] = x0; pc[2] = -y0; pc[3] = x1; }
					else if (rot == 3) { float x0 = pc[0], y0 = pc[1], x1 = pc[2], y1 = pc[3]; pc[0] = y0; pc[1] = -x1; pc[2] = y1; pc[3] = -x0; }
					vkCmdPushConstants(C, gRectLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
					vkCmdDraw(C, 4, 1, 0, 0);
				}
				invalidateCmdState();
			}
		}
		pEndRendering(C);
		barrier(C, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}
	if (F->queries) { vkCmdWriteTimestamp(C, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, F->queries, 1); F->timed = true; }
	vkEndCommandBuffer(C);
	VkCommandBuffer cbs[2]; uint32_t n = 0;
	if (F->upUsed) { vkEndCommandBuffer(F->up); cbs[n++] = F->up; gSt.uploads++; }
	cbs[n++] = C;
	submitFrame(cbs, n, F->fence, F->acq, have ? (int)idx : -1);
	{
		uint64_t b = cq::busyNs.exchange(0);
		gSt.recNs += b;
	}
	{ static uint64_t lastCpu = 0; uint64_t c = gSt.cpuNs; if (c >= lastCpu && lastCpu) hud::setRenderNs(c - lastCpu); lastCpu = c; }
	gSt.frames++; gSt.draws += gDraws; gSt.passes += gPasses; gSt.clearPasses += gPassClears; gSt.barriers += gBarriers;
	gPasses = gPassClears = gBarriers = 0;
	if (gSt.frames >= 900)
	{
		double f = gSt.frames;
		log("vulkan perf: GPU %.2f ms per frame, renderer CPU %.2f ms per frame (present %.2f); per frame %.0f draws, %.1f passes (%.1f begun by a clear), %.1f barriers; frames with uploads %u; %zu pipelines (%u new)",
			gSt.gpuFrames ? gSt.gpuNs / 1e6 / gSt.gpuFrames : 0.0, gSt.cpuNs / 1e6 / f, gSt.presentNs / 1e6 / f, gSt.draws / f, gSt.passes / f, gSt.clearPasses / f, gSt.barriers / f, gSt.uploads, gPipes.size(), gSt.newPipes);
		log("vulkan perf: draw CPU ms per frame: setup %.2f, textures+pass %.2f, pipeline %.2f, state %.2f, constants %.2f, texture sets %.2f (%.0f), vertices+draw %.2f",
			gSt.phaseNs[0] / 1e6 / f, gSt.phaseNs[1] / 1e6 / f, gSt.phaseNs[2] / 1e6 / f, gSt.phaseNs[3] / 1e6 / f, gSt.phaseNs[4] / 1e6 / f, gSt.phaseNs[5] / 1e6 / f, gSt.descSets / f, gSt.phaseNs[6] / 1e6 / f);
		if (cq::gOn) log("vulkan perf: recording thread %.2f ms per frame", gSt.recNs / 1e6 / f);
		log("vulkan perf: attachments not written back: %.1f per frame in the frame, %.1f across frames (%u times read after all)", gSt.storesDropped / f, gSt.storesPredicted / f, gSt.storeMisses);
		log("vulkan perf: merged draws: %.0f per frame added to %.0f instanced draws", gSt.batched / f, gSt.batches / f);
		log("vulkan perf: clears done on their own %.1f per frame; copies avoided by swapping %.1f per frame (%.1f copied back later, %.1f never needed, %.1f redrawn whole)", gClearFlushes / f, gSt.swaps / f, gSt.swapResolves / f, gSt.swapFree / f, gSt.backSkips / f);
		gClearFlushes = 0;
		log("vulkan perf: per frame KB: ring %.0f, buffer copies %.0f, buffer renames %.1f (%.0f KB), texture uploads %.1f (%.0f KB), vertices converted %.0f (%u rebuilds)",
			gSt.ringBytes / 1024.0 / f, gSt.copyBytes / 1024.0 / f, gSt.renames / f, gSt.renameBytes / 1024.0 / f, gSt.texUploads / f, gSt.uploadBytes / 1024.0 / f, gSt.convVerts / f, gSt.convRebuilds);
		gSt = Stats();
	}
	gSerial++;
	gFi = (gFi + 1) % kFrames;
	beginFrame();
	gDraws = 0;
	if (frame % 600 == 0) reap(frame);
	if (gNewPipes && (frame == 300 || frame % 3600 == 0)) savePipeCache();
	return true;
}
}   // namespace vkr
}   // namespace d3d
#endif
