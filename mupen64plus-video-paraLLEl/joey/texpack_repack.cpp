// Joey64 texture packs: a .hts written again with LZ4 entries, by the app's background conversion (GPL-3.0-or-later).
// On its own (no GLideNHQ, no game), so tests/texpack_repack_test.cpp builds it on a PC.
#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>
#include "zstd/zstd.h"
#define XXH_STATIC_LINKING_ONLY // its state struct, for one on the stack
#include "zstd/common/xxhash.h"
#include "lz4/lz4hc.h"

#define JOEY64_EXPORT extern "C" __attribute__((visibility("default")))

namespace
{
const int32_t FORMAT_VERSION = 0x08000000; // TXCACHE_FORMAT_VERSION (UNDEFINED_1)
const uint32_t GZ = 0x80000000u;
const uint64_t MASK48 = (uint64_t(1) << 48) - 1;
const uint64_t MAX_RAW = 512ull << 20;
// The bytes this code writes for a given source. A resume only goes on with a copy of the same: raise it when the order,
// the layout or the compression level changes (LZ4's own version is in the note as well).
const int WRITER = 1;
const int LEVEL = 9;
// Output between two save points when the caller gives none.
const int64_t SAVE_EVERY = 32 << 20;

struct Entry
{
	uint32_t width = 0, height = 0, format = 0;
	uint16_t texture_format = 0, pixel_type = 0;
	uint8_t is_hires = 0;
	uint16_t formatsize = 0;
	uint32_t size = 0;
};

struct Source
{
	FILE *f = nullptr;
	bool old = false;
	int32_t config = 0, count = 0;
	std::vector<std::pair<uint64_t, int64_t>> index;
	std::vector<size_t> order;
	int64_t size = 0, mtime = 0;
	uint64_t index_hash = 0;
	~Source() { if (f) fclose(f); }

	int64_t where(size_t i) const { return old ? index[i].second : int64_t(uint64_t(index[i].second) & MASK48); }

	bool open(const char *path)
	{
		f = fopen(path, "rb");
		if (!f)
			return false;
		int32_t first = 0;
		int64_t pos = -1;
		if (fread(&first, 4, 1, f) != 1)
			return false;
		old = first != FORMAT_VERSION;
		if (old)
			config = first;
		else if (fread(&config, 4, 1, f) != 1)
			return false;
		if (fread(&pos, 8, 1, f) != 1 || pos <= 0 || fseeko(f, pos, SEEK_SET) != 0 || fread(&count, 4, 1, f) != 1 ||
		    count <= 0 || count >= 50000000)
			return false;
		index.resize(size_t(count));
		for (auto &x : index)
			if (fread(&x.first, 8, 1, f) != 1 || fread(&x.second, 8, 1, f) != 1)
				return false;
		order.resize(index.size());
		for (size_t i = 0; i < order.size(); i++)
			order[i] = i;
		// As the entries lie in the file; two keys on one entry by their place in the index, so the order is always the same.
		std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
			return where(a) != where(b) ? where(a) < where(b) : a < b;
		});
		return true;
	}

	// What a note is checked against: the file's size and time, and all of its index.
	void identify()
	{
		struct stat st = {};
		if (fstat(fileno(f), &st) == 0)
		{
			size = int64_t(st.st_size);
			mtime = int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
		}
		XXH64_state_t h;
		XXH64_reset(&h, 0);
		XXH64_update(&h, &config, 4);
		XXH64_update(&h, &count, 4);
		for (const auto &x : index)
		{
			XXH64_update(&h, &x.first, 8);
			XXH64_update(&h, &x.second, 8);
		}
		index_hash = XXH64_digest(&h);
	}
};

size_t pack_head(const Entry &e, bool old, uint8_t *b)
{
	uint8_t *p = b;
	auto put = [&](const void *v, size_t n) { memcpy(p, v, n); p += n; };
	put(&e.width, 4);
	put(&e.height, 4);
	put(&e.format, 4);
	put(&e.texture_format, 2);
	put(&e.pixel_type, 2);
	put(&e.is_hires, 1);
	if (!old)
		put(&e.formatsize, 2);
	put(&e.size, 4);
	return size_t(p - b);
}

bool read_head(FILE *f, bool old, Entry &e)
{
	uint8_t b[32];
	const size_t n = old ? 21 : 23;
	if (fread(b, 1, n, f) != n)
		return false;
	const uint8_t *p = b;
	auto get = [&](void *v, size_t s) { memcpy(v, p, s); p += s; };
	get(&e.width, 4);
	get(&e.height, 4);
	get(&e.format, 4);
	get(&e.texture_format, 2);
	get(&e.pixel_type, 2);
	get(&e.is_hires, 1);
	if (!old)
		get(&e.formatsize, 2);
	get(&e.size, 4);
	return e.size != 0 && e.size <= (256u << 20) && e.width != 0 && e.height != 0 && e.width <= 16384 && e.height <= 16384;
}

struct Buffers
{
	std::vector<uint8_t> data, raw, lz;
};

// The source entry [e] with its bytes in [b.data], as it is written: [e]'s format and size changed to match; null when
// it is damaged.
const uint8_t *convert(Entry &e, Buffers &b)
{
	if (e.size >= 8 && memcmp(b.data.data(), "J64L", 4) == 0)
		return b.data.data();
	const uint8_t *src = b.data.data();
	size_t raw_size = e.size;
	if (e.format & GZ)
	{
		if (e.size >= 4 && src[0] == 0x28 && src[1] == 0xB5 && src[2] == 0x2F && src[3] == 0xFD)
		{
			const unsigned long long want = ZSTD_getFrameContentSize(src, e.size);
			if (want == ZSTD_CONTENTSIZE_ERROR || want == ZSTD_CONTENTSIZE_UNKNOWN || want > MAX_RAW)
				return nullptr;
			b.raw.resize(size_t(want));
			const size_t got = ZSTD_decompress(b.raw.data(), b.raw.size(), src, e.size);
			if (ZSTD_isError(got) || got != want)
				return nullptr;
			raw_size = got;
		}
		else
		{
			uLongf len = uLongf(e.width) * e.height * 4; // RGBA8, the largest a texture is stored as
			b.raw.resize(len);
			if (uncompress(b.raw.data(), &len, src, e.size) != Z_OK)
				return nullptr;
			raw_size = len;
		}
		src = b.raw.data();
	}
	const int bound = LZ4_compressBound(int(raw_size));
	b.lz.resize(size_t(bound) + 8);
	const int c = LZ4_compress_HC(reinterpret_cast<const char *>(src), reinterpret_cast<char *>(b.lz.data()) + 8,
	                              int(raw_size), bound, LEVEL);
	if (c > 0 && size_t(c) + 8 < raw_size)
	{
		const uint32_t r = uint32_t(raw_size);
		memcpy(b.lz.data(), "J64L", 4);
		memcpy(b.lz.data() + 4, &r, 4);
		e.size = uint32_t(c) + 8;
		e.format |= GZ;
		return b.lz.data();
	}
	e.size = uint32_t(raw_size);
	e.format &= ~GZ;
	return src;
}

// The progress note beside a part-written copy: "J64R <writer> <LZ4> <source size> <source time> <index hash> <entries>
// <bytes> <hash of the entries' bytes> <hash of the line up to here>". <bytes> is the copy's length at the save point, its
// header included. Joey64's app reads <bytes> (TexRepack.kt), nothing else.
struct Note
{
	long long entries = 0, bytes = 0;
	uint64_t body = 0;
};

std::string note_start(const Source &s)
{
	char b[160];
	snprintf(b, sizeof(b), "J64R %d %d %lld %lld %016llx ", WRITER, LZ4_versionNumber(), (long long)s.size,
	         (long long)s.mtime, (unsigned long long)s.index_hash);
	return b;
}

// Only a note for this very source, whole, written by the same code.
bool read_note(const char *path, const Source &s, Note &n)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	char b[400];
	const size_t len = fread(b, 1, sizeof(b) - 1, f);
	fclose(f);
	const std::string t(b, len), start = note_start(s);
	if (len < start.size() + 18 || t.back() != '\n' || t.compare(0, start.size(), start) != 0)
		return false;
	const size_t at = len - 17;
	char sum[20];
	snprintf(sum, sizeof(sum), "%016llx", (unsigned long long)XXH64(t.data(), at, 0));
	unsigned long long body = 0;
	if (t.compare(at, 16, sum) != 0 || sscanf(t.c_str() + start.size(), "%lld %lld %llx", &n.entries, &n.bytes, &body) != 3)
		return false;
	n.body = body;
	return n.entries > 0 && n.entries <= s.count && n.bytes > 0;
}

// A save point: the copy's bytes reach the storage first, then the note that names them (whole, by a rename).
bool save(FILE *o, const char *path, const Source &s, const Note &n)
{
	if (fflush(o) != 0 || fdatasync(fileno(o)) != 0)
		return false;
	char b[80];
	snprintf(b, sizeof(b), "%lld %lld %016llx ", n.entries, n.bytes, (unsigned long long)n.body);
	std::string t = note_start(s) + b;
	snprintf(b, sizeof(b), "%016llx\n", (unsigned long long)XXH64(t.data(), t.size(), 0));
	t += b;
	const std::string part = std::string(path) + ".part";
	FILE *f = fopen(part.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(t.data(), 1, t.size(), f) == t.size() && fflush(f) == 0 && fdatasync(fileno(f)) == 0;
	ok = fclose(f) == 0 && ok;
	ok = ok && rename(part.c_str(), path) == 0;
	if (!ok)
		remove(part.c_str());
	return ok;
}

bool write_start(FILE *o, const Source &s)
{
	const int64_t not_whole = -1;
	if (!s.old)
		fwrite(&FORMAT_VERSION, 4, 1, o);
	fwrite(&s.config, 4, 1, o);
	fwrite(&not_whole, 8, 1, o);
	return !ferror(o);
}

int64_t ms_now()
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return int64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

// stats, when there: entries and bytes gone on with, ms spent checking them, save points made, ms spent on those.
int repack(const char *in, const char *out, const char *note, int64_t every, int (*progress)(int), int64_t *stats)
{
	Source s;
	if (!s.open(in))
		return 0;
	int64_t none[5];
	if (!stats)
		stats = none;
	std::fill(stats, stats + 5, 0);
	if (every <= 0)
		every = SAVE_EVERY;

	Buffers b;
	std::vector<std::pair<uint64_t, int64_t>> written(s.index.size());
	const int64_t start = s.old ? 12 : 16;
	int64_t at = start;
	size_t n = 0;
	XXH64_state_t body;
	XXH64_reset(&body, 0);
	int last_mb = -1;
	auto report = [&]() {
		const int mb = int(ftello(s.f) >> 20);
		if (progress && mb != last_mb)
		{
			last_mb = mb;
			progress(mb << 10);
		}
	};
	auto placed = [&](size_t i) {
		const auto &x = s.index[i];
		written[i] = std::make_pair(x.first, s.old ? at : int64_t(uint64_t(at) | (uint64_t(x.second) & ~MASK48)));
	};
	uint8_t head[32];

	// What an earlier pass left, up to its last save point: every entry read again and held against the source's own, and
	// all of it against the note's hash. One thing wrong and the pass starts from nothing.
	FILE *o = nullptr;
	Note kept;
	if (note)
	{
		s.identify();
		const int64_t t0 = ms_now();
		if (read_note(note, s, kept) && (o = fopen(out, "r+b")))
		{
			bool good = fseeko(o, 0, SEEK_END) == 0 && ftello(o) >= kept.bytes && fseeko(o, start, SEEK_SET) == 0;
			for (; good && n < size_t(kept.entries); n++)
			{
				Entry a, e;
				good = fseeko(s.f, s.where(s.order[n]), SEEK_SET) == 0 && read_head(s.f, s.old, a) && read_head(o, s.old, e) &&
				       a.width == e.width && a.height == e.height && ((a.format ^ e.format) & ~GZ) == 0 &&
				       a.texture_format == e.texture_format && a.pixel_type == e.pixel_type && a.is_hires == e.is_hires &&
				       a.formatsize == e.formatsize;
				const size_t h = good ? pack_head(e, s.old, head) : 0;
				good = good && at + int64_t(h) + e.size <= kept.bytes;
				if (!good)
					break;
				b.data.resize(e.size);
				good = fread(b.data.data(), 1, e.size, o) == e.size;
				if (good && (e.format & GZ))
				{
					uint32_t r = 0;
					good = e.size >= 8 && memcmp(b.data.data(), "J64L", 4) == 0;
					if (good)
						memcpy(&r, b.data.data() + 4, 4);
					good = good && r > 0 && r <= MAX_RAW;
					if (good)
					{
						b.raw.resize(r);
						good = LZ4_decompress_safe(reinterpret_cast<const char *>(b.data.data()) + 8,
						                           reinterpret_cast<char *>(b.raw.data()), int(e.size - 8), int(r)) == int(r);
					}
				}
				if (!good)
					break;
				XXH64_update(&body, head, h);
				XXH64_update(&body, b.data.data(), e.size);
				placed(s.order[n]);
				at += int64_t(h) + e.size;
				report();
			}
			good = good && at == kept.bytes && XXH64_digest(&body) == kept.body;
			// Its start again too: a pass stopped at its very end had written the index's place there.
			good = good && fseeko(o, 0, SEEK_SET) == 0 && write_start(o, s) && fflush(o) == 0 &&
			       ftruncate(fileno(o), at) == 0 && fseeko(o, at, SEEK_SET) == 0;
			if (good)
			{
				stats[0] = int64_t(n);
				stats[1] = at;
			}
			else
			{
				fclose(o);
				o = nullptr;
				n = 0;
				at = start;
				XXH64_reset(&body, 0);
			}
		}
		stats[2] = ms_now() - t0;
		if (!o)
			remove(note);
	}
	if (!o)
	{
		o = fopen(out, "wb");
		if (!o)
			return 0;
		write_start(o, s);
	}

	bool ok = !ferror(o);
	int64_t saved = at;
	for (; n < s.order.size() && ok; n++)
	{
		Entry e;
		if (fseeko(s.f, s.where(s.order[n]), SEEK_SET) != 0 || !read_head(s.f, s.old, e))
		{
			ok = false;
			break;
		}
		b.data.resize(e.size);
		const uint8_t *put = fread(b.data.data(), 1, e.size, s.f) == e.size ? convert(e, b) : nullptr;
		if (!put)
		{
			ok = false;
			break;
		}
		const size_t h = pack_head(e, s.old, head);
		ok = fwrite(head, 1, h, o) == h && fwrite(put, 1, e.size, o) == e.size;
		placed(s.order[n]);
		at += int64_t(h) + e.size;
		if (note && ok)
		{
			XXH64_update(&body, head, h);
			XXH64_update(&body, put, e.size);
			if (at - saved >= every)
			{
				const int64_t t0 = ms_now();
				Note p;
				p.entries = (long long)(n + 1);
				p.bytes = at;
				p.body = XXH64_digest(&body);
				ok = save(o, note, s, p);
				saved = at;
				stats[3]++;
				stats[4] += ms_now() - t0;
			}
		}
		report();
	}
	if (ok)
	{
		fwrite(&s.count, 4, 1, o);
		for (const auto &x : written)
		{
			fwrite(&x.first, 8, 1, o);
			fwrite(&x.second, 8, 1, o);
		}
		// The index's place last, once the rest is in the storage, so a file that names it is whole.
		if (note)
			ok = fflush(o) == 0 && fdatasync(fileno(o)) == 0;
		fflush(o);
		fseeko(o, s.old ? 4 : 8, SEEK_SET);
		fwrite(&at, 8, 1, o);
		ok = fflush(o) == 0 && !ferror(o) && ok;
		if (note)
			ok = ok && fdatasync(fileno(o)) == 0;
	}
	ok = fclose(o) == 0 && ok;
	if (!ok)
	{
		remove(out);
		if (note)
			remove(note);
		return 0;
	}
	return s.count;
}
}

// LZ4 re-pack (research idea 2, 2026-12-07): <in> (a .hts the app made or copied in) written as <out> with every entry
// LZ4HC: "J64L", the unpacked size (u32), then the LZ4 block, flagged GL_TEXFMT_GZ as GLideNHQ's compressed entries are
// (ghq_uncompress tells them apart). Entries already re-packed go over as they are; one LZ4 can't make smaller is stored
// unpacked (flag cleared). Same header, keys and order as <in>, so a game finds the same textures. Phones unpack LZ4HC
// 4.9x (Odin 3 Portal) and 5.7x (RP5) faster than the packs' zlib, at about zlib's size. Returns the entries written, 0
// for nothing made (unreadable, damaged, a write failed); <out> is removed then. progress gets the KB of <in> read.
JOEY64_EXPORT int joey64_texpack_repack(const char *in, const char *out, int (*progress)(int))
{
	return repack(in, out, nullptr, 0, progress, nullptr);
}

// The same, going on where a pass that was cut short left <out>. <note> is that pass's progress note (none: from the
// start), written at a save point every <every> bytes of <out> (0: the core's own). The finished file is byte for byte
// the one a single pass writes. <note> is left for the caller to remove once it has put <out> in place.
// stats (5, may be null): entries and bytes gone on with, ms checking them, save points, ms making those.
JOEY64_EXPORT int joey64_texpack_repack_resume(const char *in, const char *out, const char *note, int64_t every,
                                              int (*progress)(int), int64_t *stats)
{
	return repack(in, out, note, every, progress, stats);
}
