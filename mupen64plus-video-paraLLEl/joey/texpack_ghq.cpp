// Joey64 texture packs on parallel-RDP: the GLideNHQ side (GLideN64's pack reader, GPLv2-or-later; Joey64 is
// GPL-3.0-or-later). Kept apart from rdp.cpp so GLideNHQ's headers stay out of it. Only the pack worker thread
// (rdp.cpp, TexPack) calls these: GLideNHQ is not thread-safe.
#include "texpack_ghq.h"
#include "../../GLideN64/src/GLideNHQ/TxFilterExport.h"
#include "../../GLideN64/src/GLideNHQ/TxHiResCache.h"
#include "../../GLideN64/src/GLideNHQ/TxUtil.h"
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include <stdlib.h>
#include <string>
#include <atomic>
#include <stdio.h>
#include <set>
#include <vector>
#include <zlib.h>
#include "zstd/zstd.h"
#include "lz4/lz4hc.h"
#include "fd_link.h"
#include <algorithm>

namespace
{
// GL values as GLideNHQ stores them in GHQTexInfo (texture_format, pixel_type).
enum : unsigned
{
	GL_RGB_ = 0x1907, GL_RGBA_ = 0x1908, GL_LUMINANCE_ = 0x1909, GL_LUMINANCE_ALPHA_ = 0x190A,
	GL_UNSIGNED_BYTE_ = 0x1401, GL_UNSIGNED_SHORT_4_4_4_4_ = 0x8033, GL_UNSIGNED_SHORT_5_5_5_1_ = 0x8034,
	GL_UNSIGNED_SHORT_5_6_5_ = 0x8363,
};
std::atomic<bool> inited{false}; // set on the index's thread, read by the emulation and render threads
// As GLideN64 with its defaults (hi-res packs on, full alpha channel, compressed cache) and file storage, so a .hts of
// any size is read entry by entry from disk instead of loaded whole. The app's conversion makes packs with the same.
const int PACK_OPTIONS = RICE_HIRESTEXTURES | FILE_HIRESTEXCACHE | DUMP_HIRESTEXCACHE | GZ_HIRESTEXCACHE | LET_TEXARTISTS_FLY;

std::wstring widen(const char *s)
{
	std::wstring w;
	for (; *s; s++)
		w += wchar_t((unsigned char)*s);
	return w;
}

inline uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
	return r | (g << 8) | (b << 16) | (a << 24);
}
inline unsigned x5(unsigned v) { return (v << 3) | (v >> 2); }
inline unsigned x6(unsigned v) { return (v << 2) | (v >> 4); }
inline unsigned x4(unsigned v) { return v * 17; }

// Dev counters (N64_RDP_TEXPACK_FMTSTATS=1, order item 10): texels looked up, by the smallest GPU format that holds
// them exactly: 0 L8 (grey, opaque), 1 LA8 (grey), 2 RGB565 (opaque), 3 RGBA5551 (alpha 0 or 255), 4 RGBA4444, 5 RGBA8;
// a replacement counts as a whole in the smallest format all its texels fit. src16: stored as 16-bit in the pack.
std::atomic<uint64_t> fmt_texels[6], src16_texels, all_texels;
bool fmt_stats = false;
inline bool e5(unsigned v) { return x5(v >> 3) == v; }
inline bool e6(unsigned v) { return x6(v >> 2) == v; }
inline bool e4(unsigned v) { return x4(v >> 4) == v; }
void count_formats(const std::vector<uint32_t> &px)
{
	bool l8 = true, la8 = true, c565 = true, c5551 = true, c4444 = true;
	for (uint32_t c : px)
	{
		const unsigned r = c & 0xff, g = (c >> 8) & 0xff, b = (c >> 16) & 0xff, a = c >> 24;
		const bool grey = r == g && g == b;
		l8 = l8 && grey && a == 255;
		la8 = la8 && grey;
		c565 = c565 && a == 255 && e5(r) && e6(g) && e5(b);
		c5551 = c5551 && (a == 0 || a == 255) && e5(r) && e5(g) && e5(b);
		c4444 = c4444 && e4(r) && e4(g) && e4(b) && e4(a);
		if (!la8 && !c5551 && !c4444 && !c565)
			break;
	}
	const int k = l8 ? 0 : la8 ? 1 : c565 ? 2 : c5551 ? 3 : c4444 ? 4 : 5;
	fmt_texels[k] += px.size();
	all_texels += px.size();
}
// Fully transparent texels keep whatever colour the pack stored, usually black. Bilinear filtering blends that colour
// into the visible texel beside it, so every soft edge gets a dark fringe: Paper Mario's HUD star-power bar is one small
// piece stamped every 1-2 pixels, and with the 4.03 pack each stamp left a dark line over the one before (report 431,
// 2026-12-06; the pieces are 160x160 squares in black, fully transparent surroundings). Give each fully transparent
// texel that touches a visible one the average colour of its visible neighbours (alpha stays 0), as GLideNHQ does for
// PNG packs (TxHiResLoader, "Remove black, white, etc borders along the alpha edges"). One texel deep: what a bilinear
// read at the visible edge can reach. The worker does the same to each mip level (mip_down), else every level's
// transparent texels are black again: the bar's 160x160 pieces are drawn about 5x minified at 4x, so from mips.
void bleed_transparent(std::vector<uint32_t> &px, unsigned w, unsigned h)
{
	bool any = false;
	for (uint32_t c : px)
		if ((c >> 24) == 0)
		{
			any = true;
			break;
		}
	if (!any)
		return;
	// In place, no copy (audit 0.2.13 M13: a 4096x4096 replacement took 64 MB more): only fully transparent texels are
	// written and they keep alpha 0, while only visible texels are read as neighbours, so no write is ever read back.
	const std::vector<uint32_t> &src = px;
	for (unsigned y = 0; y < h; y++)
	{
		for (unsigned x = 0; x < w; x++)
		{
			if ((src[size_t(y) * w + x] >> 24) != 0)
				continue;
			unsigned r = 0, g = 0, b = 0, n = 0;
			for (int dy = -1; dy <= 1; dy++)
			{
				const int yy = int(y) + dy;
				if (yy < 0 || yy >= int(h))
					continue;
				for (int dx = -1; dx <= 1; dx++)
				{
					const int xx = int(x) + dx;
					if (xx < 0 || xx >= int(w) || (dx == 0 && dy == 0))
						continue;
					const uint32_t c = src[size_t(yy) * w + xx];
					if ((c >> 24) == 0)
						continue;
					r += c & 0xff;
					g += (c >> 8) & 0xff;
					b += (c >> 16) & 0xff;
					n++;
				}
			}
			if (n)
				px[size_t(y) * w + x] = rgba(r / n, g / n, b / n, 0);
		}
	}
}
}

void texpack_ghq_bleed(std::vector<uint32_t> &px, unsigned w, unsigned h) { bleed_transparent(px, w, h); }
void texpack_ghq_fmtstats(bool on) { fmt_stats = on; }
void texpack_ghq_fmtstats_line(char *buf, size_t len)
{
	const uint64_t n = all_texels.load();
	const double mb = 1.0 / (1 << 20);
	const uint64_t now = n * 4;
	const uint64_t small = fmt_texels[0] + fmt_texels[1] * 2 + (fmt_texels[2] + fmt_texels[3] + fmt_texels[4]) * 2 +
	                       fmt_texels[5] * 4;
	snprintf(buf, len, "%.1f MB as RGBA8, %.1f MB in the smallest exact formats (%.0f%%); texels L8 %.1f%%, LA8 %.1f%%, "
	         "565 %.1f%%, 5551 %.1f%%, 4444 %.1f%%, RGBA8 %.1f%%; stored 16-bit in the pack %.1f%%",
	         now * mb, small * mb, n ? 100.0 * small / now : 0.0,
	         n ? 100.0 * fmt_texels[0] / n : 0.0, n ? 100.0 * fmt_texels[1] / n : 0.0, n ? 100.0 * fmt_texels[2] / n : 0.0,
	         n ? 100.0 * fmt_texels[3] / n : 0.0, n ? 100.0 * fmt_texels[4] / n : 0.0, n ? 100.0 * fmt_texels[5] / n : 0.0,
	         n ? 100.0 * src16_texels.load() / n : 0.0);
}

static std::atomic<bool> shown{true};
void texpack_ghq_show(bool on) { shown.store(on, std::memory_order_relaxed); }

bool texpack_ghq_init(const char *dir, const char *romname)
{
	if (inited)
		return true;
	const std::wstring wdir = widen(dir), wrom = widen(romname);
	inited = txfilter_init(4096, 4096, 32, PACK_OPTIONS, 0, wdir.c_str(), wdir.c_str(), wdir.c_str(), wrom.c_str(),
	                       nullptr) != 0;
	return inited;
}

// For arMLEt's N64_WIDE 2D: a pack's rectangles keep their filtering.
extern "C" int joey64_rdp_pack(void)
{
	return inited && shown.load(std::memory_order_relaxed);
}

// The app's background conversion (2026-11-15, mockup texpacks4: PNG packs are made into a .hts outside
// play). GLideN64 calls its info callback once per texture it adds ("[%d] total mem..."), with the count so far; that
// count goes to the app's progress callback, which may also hold this thread (the app waits there while a game runs).
namespace
{
int (*build_progress)(int);
int build_count;

void build_info(const wchar_t *format, ...)
{
	if (!build_progress || wcsncmp(format, L"[%d]", 4) != 0)
		return;
	va_list ap;
	va_start(ap, format);
	const int n = va_arg(ap, int);
	va_end(ap);
	build_count = n;
	build_progress(n);
}
}

// Makes <dir>/<romname>_HIRESTEXTURES.hts from the PNG pack in <dir>/<romname>/, as a game would at its start, but with
// its own GLideNHQ loader (not the txfilter one a game uses), so it can run with no game loaded. Returns the number of
// textures in it (0: nothing made). The app only calls it in its conversion process, one at a time.
extern "C" __attribute__((visibility("default"))) int joey64_texpack_build(const char *dir, const char *romname,
                                                                           int (*progress)(int))
{
	const std::wstring wdir = widen(dir), wrom = widen(romname);
	build_progress = progress;
	build_count = 0;
	int n = 0;
	{
		TxHiResCache cache(4096, 4096, 32, PACK_OPTIONS, wdir.c_str(), wdir.c_str(), wrom.c_str(), build_info);
		n = cache.empty() ? 0 : (build_count > 0 ? build_count : 1); // 1: loaded whole from an earlier build
	}
	build_progress = nullptr;
	return n;
}

// A .htc read as a stream: gzip (GLideN64 before 88ee70ba), or zstd frames (GLideN64 since 2026-01-07 and RMG: their
// zlib wrapper's gzwrite writes zstd with no gzip header). Told apart by zstd's frame magic at the start.
struct HtcIn
{
	gzFile gz = nullptr;
	FILE *f = nullptr;
	ZSTD_DStream *ds = nullptr;
	std::vector<uint8_t> buf;
	ZSTD_inBuffer in = {};
	bool end = false, bad = false;

	bool open(const char *path)
	{
		FILE *t = joey_fopen_read(path);
		if (!t)
			return false;
		uint8_t m[4] = {};
		const bool zstd = fread(m, 1, 4, t) == 4 && m[0] == 0x28 && m[1] == 0xB5 && m[2] == 0x2F && m[3] == 0xFD;
		if (zstd)
		{
			f = t;
			fseeko(f, 0, SEEK_SET);
			ds = ZSTD_createDStream();
			buf.resize(1 << 20);
			in = {buf.data(), 0, 0};
			return ds != nullptr;
		}
		const int d = dup(fileno(t));
		fclose(t);
		if (d < 0)
			return false;
		lseek(d, 0, SEEK_SET);
		gz = gzdopen(d, "rb");
		if (!gz)
			close(d);
		if (gz)
			gzbuffer(gz, 1 << 20);
		return gz != nullptr;
	}
	// Bytes read into p, fewer than n at the end or on damage.
	int read(void *p, unsigned n)
	{
		if (gz)
			return gzread(gz, p, n);
		ZSTD_outBuffer out = {p, n, 0};
		while (out.pos < n && !bad)
		{
			const size_t before = out.pos;
			if (ZSTD_isError(ZSTD_decompressStream(ds, &out, &in)))
			{
				bad = true;
				break;
			}
			if (out.pos < n && out.pos == before && in.pos == in.size)
			{
				const size_t got = fread(buf.data(), 1, buf.size(), f);
				if (got == 0)
				{
					end = true;
					break;
				}
				in = {buf.data(), got, 0};
			}
		}
		return int(out.pos);
	}
	bool eof() const { return gz ? gzeof(gz) != 0 : end && !bad; }
	int64_t offset() const { return gz ? int64_t(gzoffset(gz)) : int64_t(ftello(f)); }
	~HtcIn()
	{
		if (gz)
			gzclose(gz);
		if (f)
			fclose(f);
		if (ds)
			ZSTD_freeDStream(ds);
	}
};

// .htc packs (queue 5ab, 2026-11-28): GLideN64's zlib cache, which it loads whole into RAM.
// The app converts one once into a .hts, entry by entry, so play reads it from disk like any other pack. Each entry's
// bytes go over unchanged (still zlib'd as GL_TEXFMT_GZ); only the layout around them is the .hts one (TxFileStorage
// in TxCache.cpp): a header, the entries, then the index (count, then checksum and offset per entry), with the index's
// place written last, so a file cut short reads -1 there and the app's htsWhole says no. A cache from before
// TXCACHE_FORMAT_VERSION has no N64 format/size per entry; its .hts keeps that old layout, so the reader matches by
// checksum alone (_isOldVersion), as GLideN64 does with the .htc. Returns the textures written, 0 for nothing made
// (unreadable, damaged, or no textures); <out> is removed then. progress gets the KB of <htc> read so far.
extern "C" __attribute__((visibility("default"))) int joey64_texpack_htc(const char *htc, const char *out,
                                                                         int (*progress)(int))
{
	const int32_t FORMAT_VERSION = 0x08000000; // TXCACHE_FORMAT_VERSION (UNDEFINED_1)
	HtcIn in;
	if (!in.open(htc))
		return 0;
	FILE *o = fopen(out, "wb");
	if (!o)
		return 0;
	auto rd = [&](void *p, unsigned n) { return in.read(p, n) == int(n); };
	int32_t first = 0, config = 0;
	bool ok = rd(&first, 4);
	const bool old = first != FORMAT_VERSION;
	if (old)
		config = first;
	else
		ok = ok && rd(&config, 4);
	const int64_t not_whole = -1;
	if (ok)
	{
		if (!old)
			fwrite(&FORMAT_VERSION, 4, 1, o);
		fwrite(&config, 4, 1, o);
		fwrite(&not_whole, 8, 1, o);
	}
	std::vector<std::pair<uint64_t, int64_t>> index;
	std::set<std::pair<uint64_t, uint16_t>> seen; // checksum, format/size (0 in an old cache)
	std::vector<uint8_t> data;
	bool damaged = false;
	int last_kb = -1;
	while (ok)
	{
		uint64_t crc;
		const int got = in.read(&crc, 8);
		if (got == 0 && in.eof())
			break; // the end, between entries
		struct
		{
			uint32_t width, height, format;
			uint16_t texture_format, pixel_type;
			uint8_t is_hires;
			uint16_t formatsize;
			int32_t size;
		} e = {};
		if (got != 8 || !rd(&e.width, 4) || !rd(&e.height, 4) || !rd(&e.format, 4) || !rd(&e.texture_format, 2) ||
		    !rd(&e.pixel_type, 2) || !rd(&e.is_hires, 1) || (!old && !rd(&e.formatsize, 2)) || !rd(&e.size, 4) ||
		    e.size <= 0 || e.size > (256 << 20) || e.width == 0 || e.height == 0 || e.width > 16384 || e.height > 16384)
		{
			damaged = true;
			break;
		}
		data.resize(size_t(e.size));
		if (!rd(data.data(), unsigned(e.size)))
		{
			damaged = true;
			break;
		}
		// GLideN64's own load adds an entry only when no earlier one has its key (TxMemoryCache::add).
		if (seen.insert(std::make_pair(crc, uint16_t(old ? 0 : e.formatsize))).second)
		{
			const int64_t at = ftello(o);
			fwrite(&e.width, 4, 1, o);
			fwrite(&e.height, 4, 1, o);
			fwrite(&e.format, 4, 1, o);
			fwrite(&e.texture_format, 2, 1, o);
			fwrite(&e.pixel_type, 2, 1, o);
			fwrite(&e.is_hires, 1, 1, o);
			if (!old)
				fwrite(&e.formatsize, 2, 1, o);
			const uint32_t size = uint32_t(e.size);
			fwrite(&size, 4, 1, o);
			fwrite(data.data(), 1, data.size(), o);
			index.emplace_back(crc, old ? at : int64_t(uint64_t(at) | (uint64_t(e.formatsize) << 48)));
		}
		const int kb = int(in.offset() >> 10);
		if (progress && kb / 1024 != last_kb / 1024)
		{
			last_kb = kb;
			progress(kb);
		}
		if (ferror(o))
			break;
	}
	bool written = !damaged && !index.empty() && !ferror(o);
	if (written)
	{
		const int64_t pos = ftello(o);
		const int32_t count = int32_t(index.size());
		fwrite(&count, 4, 1, o);
		for (const auto &x : index)
		{
			fwrite(&x.first, 8, 1, o);
			fwrite(&x.second, 8, 1, o);
		}
		fflush(o);
		fseeko(o, old ? 4 : 8, SEEK_SET);
		fwrite(&pos, 8, 1, o);
		written = fflush(o) == 0 && !ferror(o);
	}
	written = fclose(o) == 0 && written;
	if (!written)
	{
		remove(out);
		return 0;
	}
	return int(index.size());
}

bool texpack_ghq_has(uint64_t crc, unsigned fmt, unsigned siz)
{
	if (!inited || !crc)
		return false;
	return txfilter_hirestex_has(Checksum(crc), N64FormatSize(uint16(fmt), uint16(siz))) != 0;
}

bool texpack_ghq_has_exact(uint64_t crc, unsigned fmt, unsigned siz)
{
	if (!inited || !crc)
		return false;
	return txfilter_hirestex_has_exact(Checksum(crc), N64FormatSize(uint16(fmt), uint16(siz))) != 0;
}

void texpack_ghq_shutdown()
{
	if (inited)
		txfilter_shutdown();
	inited = false;
}

uint64_t texpack_ghq_strong(const uint8_t *src, int width, int height, int size, int rowStride, const uint8_t *palette)
{
	return TxUtil::checksum64strong(const_cast<uint8 *>(src), width, height, size, rowStride, const_cast<uint8 *>(palette));
}

bool texpack_ghq_lookup(uint64_t crc, unsigned fmt, unsigned siz, const uint16_t *palette, std::vector<uint32_t> &out,
                        unsigned &width, unsigned &height)
{
	if (!inited)
		return false;
	GHQTexInfo info;
	if (!txfilter_hirestex(0, Checksum(crc), const_cast<uint16 *>(palette), N64FormatSize(uint16(fmt), uint16(siz)),
	                       &info) || !info.data || info.width == 0 || info.height == 0)
		return false;
	width = info.width;
	height = info.height;
	const size_t n = size_t(width) * height;
	out.resize(n);
	const uint8_t *src = info.data;
	const uint16_t *src16 = reinterpret_cast<const uint16_t *>(info.data);
	switch (info.pixel_type)
	{
	case GL_UNSIGNED_BYTE_:
		if (info.texture_format == GL_RGBA_)
			memcpy(out.data(), src, n * 4);
		else if (info.texture_format == GL_RGB_)
			for (size_t i = 0; i < n; i++)
				out[i] = rgba(src[3 * i], src[3 * i + 1], src[3 * i + 2], 255);
		else if (info.texture_format == GL_LUMINANCE_ALPHA_)
			for (size_t i = 0; i < n; i++)
				out[i] = rgba(src[2 * i], src[2 * i], src[2 * i], src[2 * i + 1]);
		else if (info.texture_format == GL_LUMINANCE_)
			for (size_t i = 0; i < n; i++)
				out[i] = rgba(src[i], src[i], src[i], 255);
		else
			return false;
		break;
	case GL_UNSIGNED_SHORT_5_5_5_1_:
		for (size_t i = 0; i < n; i++)
		{
			unsigned v = src16[i];
			out[i] = rgba(x5(v >> 11), x5((v >> 6) & 31), x5((v >> 1) & 31), (v & 1) ? 255 : 0);
		}
		break;
	case GL_UNSIGNED_SHORT_4_4_4_4_:
		for (size_t i = 0; i < n; i++)
		{
			unsigned v = src16[i];
			out[i] = rgba(x4(v >> 12), x4((v >> 8) & 15), x4((v >> 4) & 15), x4(v & 15));
		}
		break;
	case GL_UNSIGNED_SHORT_5_6_5_:
		for (size_t i = 0; i < n; i++)
		{
			unsigned v = src16[i];
			out[i] = rgba(x5(v >> 11), x6((v >> 5) & 63), x5(v & 31), 255);
		}
		break;
	default:
		return false;
	}
	bleed_transparent(out, width, height);
	if (fmt_stats)
	{
		if (info.pixel_type != GL_UNSIGNED_BYTE_)
			src16_texels += n;
		count_formats(out);
	}
	return true;
}
