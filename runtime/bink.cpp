// binkw32.dll: a Bink 1 player on FFmpeg's bink demuxer and decoders (LGPL, built with only those enabled).
// The game drives playback itself: BinkWait (is the next frame due?), BinkDoFrame (decode), BinkCopyToBuffer
// (into its locked DirectDraw surface), BinkNextFrame. Audio goes to a host stream of the DirectSound mixer.
// HBINK starts with Width, Height, Frames, FrameNum (1-based), LastFrameNum, FrameRate, FrameRateDiv.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

#include "rt.h"

using namespace rt;
#define BINK "binkw32.dll"
#define FIRST(n, ...) do { static std::atomic<int> cnt_{0}; if (cnt_++ < (n)) log(__VA_ARGS__); } while (0)

namespace dsnd
{
int streamOpen(int rate);
void streamPush(int id, const float* stereo, int frames);
void streamReset(int id);
void streamSet(int id, float gain, bool paused);
void streamClose(int id);
}
namespace rt { int dupHandle(uint32_t h, int64_t* pos); }

namespace
{
using Clock = std::chrono::steady_clock;
enum { HB_W = 0, HB_H = 4, HB_FRAMES = 8, HB_FRAMENUM = 12, HB_LAST = 16, HB_RATE = 20, HB_DIV = 24, HB_SIZE = 0x400 };

struct Movie
{
	uint32_t addr = 0;
	int fd = -1;
	int64_t base = 0, size = 0, pos = 0;
	AVIOContext* io = nullptr;
	AVFormatContext* fmt = nullptr;
	AVCodecContext* vdec = nullptr;
	AVCodecContext* adec = nullptr;
	int vs = -1, as = -1;
	AVFrame* vframe = nullptr;   // the current decoded picture
	AVFrame* tmp = nullptr;
	AVPacket* pkt = nullptr;
	uint32_t frames = 0, decoded = 0;   // decoded = index of the picture in vframe (1-based), 0 = none
	double frameDur = 1 / 15.0;
	Clock::time_point due;
	bool paused = false;
	int audio = 0;
	float gain = 1.f;
	std::vector<float> abuf;
};

std::map<uint32_t, Movie*> movies;
std::string lastError = "no error";

Movie* find(uint32_t a) { auto it = movies.find(a); return it == movies.end() ? nullptr : it->second; }

int ioRead(void* op, uint8_t* buf, int n)
{
	Movie* m = (Movie*)op;
	int64_t left = m->size - m->pos;
	if (left <= 0) return AVERROR_EOF;
	ssize_t r = pread(m->fd, buf, (size_t)std::min<int64_t>(n, left), m->base + m->pos);
	if (r <= 0) return AVERROR_EOF;
	m->pos += r;
	return (int)r;
}

int64_t ioSeek(void* op, int64_t off, int whence)
{
	Movie* m = (Movie*)op;
	switch (whence & ~AVSEEK_FORCE)
	{
	case AVSEEK_SIZE: return m->size;
	case SEEK_SET: m->pos = off; break;
	case SEEK_CUR: m->pos += off; break;
	case SEEK_END: m->pos = m->size + off; break;
	default: return -1;
	}
	return m->pos;
}

void destroy(Movie* m)
{
	if (m->audio) dsnd::streamClose(m->audio);
	av_packet_free(&m->pkt);
	av_frame_free(&m->vframe);
	av_frame_free(&m->tmp);
	avcodec_free_context(&m->vdec);
	avcodec_free_context(&m->adec);
	if (m->fmt) avformat_close_input(&m->fmt);
	if (m->io) { av_freep(&m->io->buffer); avio_context_free(&m->io); }
	if (m->fd >= 0) close(m->fd);
	delete m;
}

AVCodecContext* openDecoder(AVStream* st)
{
	const AVCodec* c = avcodec_find_decoder(st->codecpar->codec_id);
	if (!c) return nullptr;
	AVCodecContext* d = avcodec_alloc_context3(c);
	if (avcodec_parameters_to_context(d, st->codecpar) < 0 || avcodec_open2(d, c, nullptr) < 0) { avcodec_free_context(&d); return nullptr; }
	return d;
}

void pushAudio(Movie* m, AVFrame* f)
{
	int n = f->nb_samples, ch = f->ch_layout.nb_channels;
	if (n <= 0 || ch <= 0) return;
	FIRST(3, "bink: audio %d Hz, %d channels, format %d, %d samples", f->sample_rate, ch, f->format, n);
	m->abuf.resize((size_t)n * 2);
	auto sample = [&](int c, int i) -> float {
		switch (f->format)
		{
		case AV_SAMPLE_FMT_FLTP: return ((const float*)f->extended_data[c])[i];
		case AV_SAMPLE_FMT_FLT: return ((const float*)f->extended_data[0])[i * ch + c];
		case AV_SAMPLE_FMT_S16P: return ((const int16_t*)f->extended_data[c])[i] / 32768.f;
		case AV_SAMPLE_FMT_S16: return ((const int16_t*)f->extended_data[0])[i * ch + c] / 32768.f;
		default: return 0.f;
		}
	};
	for (int i = 0; i < n; i++)
	{
		m->abuf[2 * i] = sample(0, i);
		m->abuf[2 * i + 1] = sample(ch > 1 ? 1 : 0, i);
	}
	dsnd::streamPush(m->audio, m->abuf.data(), n);
}

// Decodes until picture `want` (1-based) is in vframe; rewinds for a backward jump.
bool decodeTo(Movie* m, uint32_t want)
{
	if (want == m->decoded) return true;
	if (want < m->decoded)
	{
		if (av_seek_frame(m->fmt, m->vs, 0, AVSEEK_FLAG_BACKWARD) < 0) return false;
		avcodec_flush_buffers(m->vdec);
		if (m->adec) avcodec_flush_buffers(m->adec);
		m->decoded = 0;
	}
	if (want < m->decoded) return false;
	bool skipping = want > m->decoded + 1;
	while (m->decoded < want)
	{
		int r = av_read_frame(m->fmt, m->pkt);
		if (r < 0) return false;
		if (m->pkt->stream_index == m->vs)
		{
			if (avcodec_send_packet(m->vdec, m->pkt) >= 0)
				while (avcodec_receive_frame(m->vdec, m->tmp) >= 0)
				{
					av_frame_unref(m->vframe);
					av_frame_move_ref(m->vframe, m->tmp);
					m->decoded++;
				}
		}
		else if (m->pkt->stream_index == m->as && m->adec && !skipping)
		{
			if (avcodec_send_packet(m->adec, m->pkt) >= 0)
				while (avcodec_receive_frame(m->adec, m->tmp) >= 0) { pushAudio(m, m->tmp); av_frame_unref(m->tmp); }
		}
		av_packet_unref(m->pkt);
	}
	return true;
}

inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// Bink surface types (low 4 bits of the copy flags)
enum { S_32 = 3, S_32R = 4, S_32A = 5, S_32RA = 6, S_555 = 9, S_565 = 10 };

void copyOut(Movie* m, uint8_t* dst, uint32_t pitch, uint32_t dh, uint32_t dx, uint32_t dy, uint32_t type)
{
	AVFrame* f = m->vframe;
	if (!f->data[0]) return;
	bool full = f->color_range == AVCOL_RANGE_JPEG;
	int bpp = type == S_555 || type == S_565 ? 2 : 4;
	uint32_t w = (uint32_t)f->width, h = (uint32_t)f->height;
	if (dx * bpp >= pitch) return;
	w = std::min<uint32_t>(w, (pitch - dx * bpp) / bpp);
	for (uint32_t y = 0; y < h && dy + y < dh; y++)
	{
		const uint8_t* Y = f->data[0] + (size_t)y * f->linesize[0];
		const uint8_t* U = f->data[1] + (size_t)(y / 2) * f->linesize[1];
		const uint8_t* V = f->data[2] + (size_t)(y / 2) * f->linesize[2];
		uint8_t* out = dst + (size_t)(dy + y) * pitch + dx * bpp;
		for (uint32_t x = 0; x < w; x++)
		{
			int yy = Y[x], u = U[x / 2] - 128, v = V[x / 2] - 128, r, g, b;
			if (full) { r = yy + ((91881 * v) >> 16); g = yy - ((22554 * u + 46802 * v) >> 16); b = yy + ((116130 * u) >> 16); }
			else
			{
				int c = 76309 * (yy - 16);
				r = (c + 104597 * v) >> 16; g = (c - 25675 * u - 53279 * v) >> 16; b = (c + 132201 * u) >> 16;
			}
			uint8_t R = clamp8(r), G = clamp8(g), B = clamp8(b);
			switch (type)
			{
			case S_565: ((uint16_t*)out)[x] = (uint16_t)((R >> 3) << 11 | (G >> 2) << 5 | B >> 3); break;
			case S_555: ((uint16_t*)out)[x] = (uint16_t)((R >> 3) << 10 | (G >> 3) << 5 | B >> 3); break;
			case S_32R: case S_32RA: out[4 * x] = R; out[4 * x + 1] = G; out[4 * x + 2] = B; out[4 * x + 3] = 255; break;
			default: out[4 * x] = B; out[4 * x + 1] = G; out[4 * x + 2] = R; out[4 * x + 3] = 255; break;
			}
		}
	}
}

void syncGuest(Movie* m, uint32_t frameNum, uint32_t last)
{
	guest::store<uint32_t>(m->addr + HB_FRAMENUM, frameNum);
	guest::store<uint32_t>(m->addr + HB_LAST, last);
}
}

IMP_ID(BINK, "_BinkOpen@8", BinkOpen, 8)
{
	Movie* m = new Movie;
	std::string what;
	if (ARG(1) & 0x800000) { m->fd = dupHandle(ARG(0), &m->base); what = "file handle"; }
	else { what = gstr(ARG(0)); m->fd = open(hostPath(what).c_str(), O_RDONLY); }
	uint8_t hdr[36] = {};
	if (m->fd < 0 || pread(m->fd, hdr, sizeof hdr, m->base) != (ssize_t)sizeof hdr || hdr[0] != 'B' || hdr[1] != 'I' || hdr[2] != 'K')
	{
		lastError = "not a Bink file";
		FIRST(20, "BinkOpen(%s): %s", what.c_str(), lastError.c_str());
		destroy(m); SET(0); return;
	}
	uint32_t fileSize; memcpy(&fileSize, hdr + 4, 4);
	m->size = (int64_t)fileSize + 8;
	const int bufSize = 64 * 1024;
	m->io = avio_alloc_context((uint8_t*)av_malloc(bufSize), bufSize, 0, m, ioRead, nullptr, ioSeek);
	m->fmt = avformat_alloc_context();
	m->fmt->pb = m->io;
	if (avformat_open_input(&m->fmt, nullptr, av_find_input_format("bink"), nullptr) < 0 || avformat_find_stream_info(m->fmt, nullptr) < 0)
	{
		m->fmt = nullptr;   // freed by avformat_open_input on failure
		lastError = "cannot open the movie";
		FIRST(20, "BinkOpen(%s): %s", what.c_str(), lastError.c_str());
		destroy(m); SET(0); return;
	}
	for (unsigned i = 0; i < m->fmt->nb_streams; i++)
	{
		AVStream* st = m->fmt->streams[i];
		if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && m->vs < 0) m->vs = (int)i;
		else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && m->as < 0) m->as = (int)i;
		else st->discard = AVDISCARD_ALL;
	}
	if (m->vs < 0 || !(m->vdec = openDecoder(m->fmt->streams[m->vs])))
	{
		lastError = "no video stream";
		destroy(m); SET(0); return;
	}
	static const bool noAudio = getenv("RA2_NOBINKAUDIO") != nullptr;
	if (m->as >= 0 && !noAudio && (m->adec = openDecoder(m->fmt->streams[m->as])))
		m->audio = dsnd::streamOpen(m->adec->sample_rate);
	m->vframe = av_frame_alloc();
	m->tmp = av_frame_alloc();
	m->pkt = av_packet_alloc();

	uint32_t w, h, frames, rate, div;
	memcpy(&frames, hdr + 8, 4); memcpy(&w, hdr + 20, 4); memcpy(&h, hdr + 24, 4); memcpy(&rate, hdr + 28, 4); memcpy(&div, hdr + 32, 4);
	if (!rate) rate = 15;
	if (!div) div = 1;
	m->frames = frames ? frames : 1;
	m->frameDur = (double)div / rate;
	m->due = Clock::now();
	m->addr = gmalloc(HB_SIZE);
	memset(guest::host(m->addr), 0, HB_SIZE);
	const uint32_t v[7] = {w, h, m->frames, 1, 1, rate, div};
	for (int i = 0; i < 7; i++) guest::store<uint32_t>(m->addr + 4 * i, v[i]);
	movies[m->addr] = m;
	FIRST(60, "BinkOpen(%s): %ux%u, %u frames at %.2f fps%s", what.c_str(), w, h, m->frames, 1 / m->frameDur, m->adec ? ", with sound" : "");
	SET(m->addr);
}

IMP_ID(BINK, "_BinkClose@4", BinkClose, 4)
{
	if (Movie* m = find(ARG(0))) { movies.erase(m->addr); gfree(m->addr); destroy(m); }
}

IMP_ID(BINK, "_BinkDoFrame@4", BinkDoFrame, 4)
{
	Movie* m = find(ARG(0));
	if (!m) { SET(0); return; }
	uint32_t want = guest::load<uint32_t>(m->addr + HB_FRAMENUM);
	if (want < 1 || want > m->frames) want = 1;
	if (!decodeTo(m, want)) FIRST(10, "bink: decoding frame %u failed", want);
	SET(0);
}

IMP_ID(BINK, "_BinkNextFrame@4", BinkNextFrame, 4)
{
	Movie* m = find(ARG(0));
	if (!m) return;
	uint32_t cur = guest::load<uint32_t>(m->addr + HB_FRAMENUM);
	uint32_t next = cur >= m->frames ? 1 : cur + 1;
	if (next == 1 && m->audio) dsnd::streamReset(m->audio);
	syncGuest(m, next, cur);
	auto now = Clock::now();
	m->due += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(m->frameDur));
	if (now - m->due > std::chrono::milliseconds(250)) m->due = now;   // fell behind: do not rush to catch up
}

IMP_ID(BINK, "_BinkWait@4", BinkWait, 4)
{
	Movie* m = find(ARG(0));
	SET(!m || m->paused || Clock::now() < m->due ? 1 : 0);
}

IMP_ID(BINK, "_BinkGoto@12", BinkGoto, 12)
{
	if (Movie* m = find(ARG(0)))
	{
		uint32_t f = std::max<uint32_t>(1, std::min(ARG(1), m->frames));
		if (m->audio) dsnd::streamReset(m->audio);
		syncGuest(m, f, guest::load<uint32_t>(m->addr + HB_FRAMENUM));
		decodeTo(m, f);
		m->due = Clock::now();
	}
}

IMP_ID(BINK, "_BinkPause@8", BinkPause, 8)
{
	Movie* m = find(ARG(0));
	if (!m) { SET(0); return; }
	bool p = ARG(1) != 0;
	if (m->paused && !p) m->due = Clock::now();
	m->paused = p;
	if (m->audio) dsnd::streamSet(m->audio, m->gain, p);
	SET(p);
}

IMP_ID(BINK, "_BinkSetVolume@8", BinkSetVolume, 8)
{
	// 0..32768 (0x8000 = normal); in newer SDKs (bink, track, volume): the game passes two arguments
	if (Movie* m = find(ARG(0)))
	{
		m->gain = std::min(2.f, ARG(1) / 32768.f);
		if (m->audio) dsnd::streamSet(m->audio, m->gain, m->paused);
	}
}

IMP_ID(BINK, "_BinkCopyToBuffer@28", BinkCopyToBuffer, 28)
{
	// (bink, dest, destPitch, destHeight, destX, destY, flags)
	Movie* m = find(ARG(0));
	if (m && ARG(1) && ARG(2)) copyOut(m, (uint8_t*)guest::host(ARG(1)), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6) & 15);
	SET(0);
}

// Our DirectDraw surfaces are RGB565.
IMP_ID(BINK, "_BinkDDSurfaceType@4", BinkDDSurfaceType, 4) { SET(S_565); }
IMP_ID(BINK, "_BinkGetError@0", BinkGetError, 0)
{
	static uint32_t s = 0;
	if (!s) s = gmalloc(256);
	strncpy((char*)guest::host(s), lastError.c_str(), 255);
	SET(s);
}
IMP_ID(BINK, "_BinkSetSoundSystem@8", BinkSetSoundSystem, 8) { SET(1); }
IMP_ID(BINK, "_BinkOpenDirectSound@4", BinkOpenDirectSound, 4) { SET(0); }
