// texpack_repack.cpp on a PC: a pass cut off anywhere and gone on with must give the very file a single pass gives.
// Run by texpack_repack_test.sh.
#include <algorithm>
#include <functional>

#include <random>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

extern "C" int joey64_texpack_repack(const char *in, const char *out, int (*progress)(int));
extern "C" int joey64_texpack_repack_resume(const char *in, const char *out, const char *note, int64_t every,
                                            int (*progress)(int), int64_t *stats);

typedef std::vector<uint8_t> Bytes;
static std::string dir, src, out, note;
static int failed, checks;
static std::vector<std::string> notes; // every note put in place, in order
static bool collect;

// Every save point's note as it is put in place: the copy up to there is the finished file's start.
extern "C" int rename(const char *a, const char *b)
{
	if (collect)
	{
		FILE *f = fopen(a, "rb");
		char t[500];
		const size_t n = f ? fread(t, 1, sizeof(t), f) : 0;
		if (f)
			fclose(f);
		notes.push_back(std::string(t, n));
	}
	return int(syscall(SYS_renameat2, -100, a, -100, b, 0));
}

static void check(bool ok, const std::string &what)
{
	checks++;
	if (ok)
		return;
	if (failed++ < 20)
		printf("FAIL %s\n", what.c_str());
}
static Bytes read(const std::string &p)
{
	Bytes b;
	if (FILE *f = fopen(p.c_str(), "rb"))
	{
		fseek(f, 0, SEEK_END);
		b.resize(size_t(ftell(f)));
		fseek(f, 0, SEEK_SET);
		if (fread(b.data(), 1, b.size(), f) != b.size())
			b.clear();
		fclose(f);
	}
	return b;
}
static void write(const std::string &p, const void *d, size_t n)
{
	FILE *f = fopen(p.c_str(), "wb");
	if (!f || fwrite(d, 1, n, f) != n)
		abort();
	fclose(f);
}
static bool there(const std::string &p) { return access(p.c_str(), F_OK) == 0; }
template <class T> static void add(Bytes &b, T v)
{
	const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
	b.insert(b.end(), p, p + sizeof(v));
}

// A pack with every kind of entry: unpacked, zlib, zstd (one stored block), one that can't be made smaller, one written
// by the re-pack before, two keys on one entry, and index order that isn't file order.
static Bytes make(bool old, unsigned entries, unsigned seed)
{
	std::mt19937 r(seed);
	Bytes f;
	if (!old)
		add(f, int32_t(0x08000000));
	add(f, int32_t(0x1234));
	const size_t place = f.size();
	add(f, int64_t(-1));
	std::vector<std::pair<uint64_t, int64_t>> index;
	for (unsigned i = 0; i < entries; i++)
	{
		const unsigned w = 8u << (r() % 4), h = 8u << (r() % 4), kind = i % 5;
		Bytes raw(w * h * 4);
		for (size_t k = 0; k < raw.size(); k++)
			raw[k] = kind == 3 ? uint8_t(r()) : uint8_t((k / 16) * 7 + i + (r() % 11 == 0));
		Bytes d = raw;
		uint32_t format = 0x8058;
		if (kind == 1)
		{
			uLongf n = compressBound(raw.size());
			d.resize(n);
			compress(d.data(), &n, raw.data(), raw.size());
			d.resize(n);
			format |= 0x80000000u;
		}
		else if (kind == 2)
		{
			d.clear();
			add(d, uint32_t(0xFD2FB528));
			d.push_back(0xA0); // one segment, 4-byte size
			add(d, uint32_t(raw.size()));
			const uint32_t block = 1u | uint32_t(raw.size() << 3); // the last block, stored
			d.push_back(uint8_t(block));
			d.push_back(uint8_t(block >> 8));
			d.push_back(uint8_t(block >> 16));
			d.insert(d.end(), raw.begin(), raw.end());
			format |= 0x80000000u;
		}
		else if (kind == 4)
		{
			d.clear(); // "J64L", 5 bytes unpacked, an LZ4 block of 5 literals
			const char *t = "J64L";
			d.insert(d.end(), t, t + 4);
			add(d, uint32_t(5));
			d.push_back(0x50);
			for (int k = 0; k < 5; k++)
				d.push_back(uint8_t(i + k));
			format |= 0x80000000u;
		}
		const int64_t at = int64_t(f.size());
		add(f, uint32_t(w));
		add(f, uint32_t(h));
		add(f, format);
		add(f, uint16_t(0x1908));
		add(f, uint16_t(0x1401));
		f.push_back(1);
		const uint16_t fs = uint16_t(i % 7);
		if (!old)
			add(f, fs);
		add(f, uint32_t(d.size()));
		f.insert(f.end(), d.begin(), d.end());
		const int64_t v = old ? at : int64_t(uint64_t(at) | uint64_t(fs) << 48);
		index.push_back({(uint64_t(r()) << 32) | i, v});
		if (i % 37 == 0)
			index.push_back({(uint64_t(r()) << 32) | i, v});
	}
	std::shuffle(index.begin(), index.end(), r);
	const int64_t at = int64_t(f.size());
	add(f, int32_t(index.size()));
	for (auto &x : index)
	{
		add(f, x.first);
		add(f, x.second);
	}
	memcpy(&f[place], &at, 8);
	return f;
}

static int64_t st[5];
static int resume(int64_t every) { return joey64_texpack_repack_resume(src.c_str(), out.c_str(), note.c_str(), every, nullptr, st); }
static long long field(const std::string &n, int i)
{
	size_t p = 0;
	while (i--)
		p = n.find(' ', p) + 1;
	return atoll(n.c_str() + p);
}

static void suite(bool old, unsigned entries, int64_t every, bool quick)
{
	const std::string tag = std::string(old ? "old layout" : "new layout") + ", " + std::to_string(entries) + " entries: ";
	const Bytes source = make(old, entries, 7 + entries);
	write(src, source.data(), source.size());
	const std::string ref_path = dir + "/ref";
	const int count = joey64_texpack_repack(src.c_str(), ref_path.c_str(), nullptr);
	const Bytes ref = read(ref_path);
	check(count > int(entries) && !ref.empty(), tag + "a single pass");

	remove(out.c_str());
	remove(note.c_str());
	notes.clear();
	collect = true;
	check(resume(every) == count && read(out) == ref && st[0] == 0, tag + "a pass with save points gives the same file");
	collect = false;
	const std::vector<std::string> saved = notes;
	check(int64_t(saved.size()) == st[3] && saved.size() >= 3, tag + "save points made");
	check(there(note), tag + "the note is left for the caller");

	// The copy as an interrupted pass leaves it: its header not whole yet.
	Bytes part = ref;
	const int64_t not_whole = -1;
	memcpy(&part[old ? 4 : 8], &not_whole, 8);
	auto lay = [&](const Bytes &b, size_t len, const std::string &n) {
		write(out, b.data(), len);
		write(note, n.data(), n.size());
	};
	// <from> 1: must go on from the save point, 0: must start over
	auto same = [&](const std::string &n, int from, const std::string &what) {
		const int got = resume(every);
		check(got == count && read(out) == ref, tag + what + ": the finished file");
		check(from ? st[0] == field(n, 6) && st[1] == field(n, 7) : st[0] == 0 && st[1] == 0,
		      tag + what + (from ? ": went on" : ": started over") + " (" + std::to_string(st[0]) + " entries kept)");
	};

	// Cut at a save point and at every place in the bytes after it (the next entries' headers and data), then further on.
	std::mt19937 r(1);
	const size_t step = std::max<size_t>(1, saved.size() / (quick ? 3 : 8));
	for (size_t k = 0; k < saved.size(); k += step)
	{
		const size_t b = size_t(field(saved[k], 7));
		std::vector<size_t> cuts;
		for (size_t c = 0; c < (quick ? 30u : 90u); c++)
			cuts.push_back(b + c);
		for (int c = 0; c < (quick ? 3 : 12); c++)
			cuts.push_back(b + r() % (part.size() - b));
		cuts.push_back(part.size());
		for (size_t c : cuts)
		{
			lay(part, std::min(c, part.size()), saved[k]);
			same(saved[k], 1, "cut " + std::to_string(c - b) + " bytes past save point " + std::to_string(k));
		}
		// Before the save point: the storage lost what the note names.
		for (size_t c : {size_t(0), size_t(3), size_t(old ? 12 : 16), size_t(40), b / 2, b - 1})
		{
			lay(part, c, saved[k]);
			same(saved[k], 0, "cut to " + std::to_string(c) + ", before save point " + std::to_string(k));
		}
		// Damage after the save point is thrown away; anywhere before it, the pass starts over.
		Bytes d = part;
		for (size_t i = b; i < d.size(); i++)
			d[i] = uint8_t(r());
		lay(d, d.size(), saved[k]);
		same(saved[k], 1, "a damaged tail after the save point");
		const size_t s0 = old ? 12 : 16;
		for (int c = 0; c < (quick ? 12 : 120); c++)
		{
			d = part;
			const size_t i = c < 30 ? s0 + size_t(c) : c < 40 ? b - 1 - size_t(c - 30) : s0 + r() % (b - s0);
			d[i] ^= uint8_t(1u << (r() % 8));
			lay(d, b, saved[k]);
			same(saved[k], 0, "one bit wrong at " + std::to_string(i));
		}
		d = part;
		std::fill(d.begin() + long(b - std::min<size_t>(b - s0, 4096)), d.begin() + long(b), 0);
		lay(d, b, saved[k]);
		same(saved[k], 0, "the last 4 KB before the save point zeroed");
		d = part;
		std::fill(d.begin(), d.begin() + long(s0), 0xEE);
		lay(d, b, saved[k]);
		same(saved[k], 1, "a wrong header is written again");
	}

	// Notes that say nothing usable.
	const std::string &mid = saved[saved.size() / 2];
	for (size_t c = 0; c < mid.size(); c += quick ? 9 : 1)
	{
		lay(part, part.size(), mid.substr(0, c));
		same(mid, 0, "a note cut to " + std::to_string(c) + " bytes");
		std::string w = mid;
		w[c] ^= 1;
		lay(part, part.size(), w);
		same(mid, 0, "a note with byte " + std::to_string(c) + " wrong");
	}
	lay(part, part.size(), "");
	remove(note.c_str());
	same(mid, 0, "no note");
	remove(out.c_str());
	write(note, mid.data(), mid.size());
	same(mid, 0, "a note and no copy");

	// Another source under the same name: its time, its size, its index.
	struct stat was;
	stat(src.c_str(), &was);
	auto times = [&](long ns) {
		struct timespec t[2] = {was.st_atim, was.st_mtim};
		t[1].tv_nsec += ns;
		utimensat(AT_FDCWD, src.c_str(), t, 0);
	};
	times(was.st_mtim.tv_nsec > 5000 ? -1000 : 1000);
	lay(part, part.size(), mid);
	same(mid, 0, "the source's time changed");
	times(0);
	lay(part, part.size(), mid);
	same(mid, 1, "the source's time put back");
	Bytes other = source;
	other.push_back(0);
	write(src, other.data(), other.size());
	times(0);
	lay(part, part.size(), mid);
	same(mid, 0, "the source's size changed");
	other = source;
	other[other.size() - 16] ^= 1; // the last key
	write(src, other.data(), other.size());
	times(0);
	lay(part, part.size(), mid);
	joey64_texpack_repack(src.c_str(), ref_path.c_str(), nullptr);
	check(resume(every) == count && st[0] == 0 && read(out) == read(ref_path), tag + "the source's index changed");

	// A damaged source makes nothing and leaves nothing.
	other = source;
	other[(old ? 12 : 16) + 3] = 0xFF;
	write(src, other.data(), other.size());
	check(resume(every) == 0 && !there(out) && !there(note), tag + "a damaged source");
	remove(note.c_str());
}

// The converter killed for real, again and again, until a try gets to the end.
static void killed(int rounds)
{
	const Bytes source = make(false, 3000, 99);
	write(src, source.data(), source.size());
	const std::string ref_path = dir + "/ref";
	const int count = joey64_texpack_repack(src.c_str(), ref_path.c_str(), nullptr);
	const Bytes ref = read(ref_path);
	std::mt19937 r(5);
	int kills = 0, went_on = 0;
	for (int i = 0; i < rounds; i++)
	{
		remove(out.c_str());
		remove(note.c_str());
		for (int t = 0;; t++)
		{
			fflush(stdout);
			const pid_t p = fork();
			if (p == 0)
			{
				const int n = resume(100000);
				_exit(n != count ? 2 : st[0] > 0 ? 1 : 0);
			}
			usleep(t > 300 ? 60000000 : 1000 + r() % 25000);
			kill(p, SIGKILL);
			int how = 0;
			waitpid(p, &how, 0);
			if (WIFSIGNALED(how)) { kills++; continue; }
			check(WEXITSTATUS(how) < 2, "a killed pass ends");
			went_on += WEXITSTATUS(how) == 1;
			break;
		}
		check(read(out) == ref, "killed passes give the same file");
	}
	printf("killed %d times over %d files, %d finished from a save point\n", kills, rounds, went_on);
	check(kills > rounds && went_on > 0, "the kills landed inside passes");
}

static double secs()
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IOLBF, 0);
	dir = argv[1];
	src = dir + "/a.hts";
	out = dir + "/a.lz4tmp";
	note = dir + "/a.lz4note";
	const bool quick = argc > 2 && std::string(argv[2]) == "quick";
	if (argc > 2 && !quick)
	{
		// Times a real pack: a single pass, then save points every <MB> given (0: the core's own), each resumed halfway.
		src = argv[2];
		const std::string ref_path = dir + "/ref";
		auto same_file = [&]() { return system(("cmp -s '" + out + "' '" + ref_path + "'").c_str()) == 0 ? "same file" : "DIFFERENT"; };
		for (int i = 3; i < std::max(argc, 4); i++)
		{
			const int64_t every = i < argc ? atoll(argv[i]) << 20 : 0;
			remove(ref_path.c_str());
			double t = secs();
			const int n = joey64_texpack_repack(src.c_str(), ref_path.c_str(), nullptr);
			printf("single pass: %d entries, %.2f s\n", n, secs() - t);
			remove(out.c_str());
			remove(note.c_str());
			notes.clear();
			collect = true;
			t = secs();
			resume(every);
			collect = false;
			printf("every %lld MB: %.2f s, %lld points, %lld ms on them; %s\n", (long long)(every >> 20), secs() - t, (long long)st[3],
			       (long long)st[4], same_file());
			if (notes.empty())
				continue;
			const std::string mid = notes[notes.size() / 2];
			write(note, mid.data(), mid.size());
			t = secs();
			resume(every);
			printf("  from %lld entries: %.2f s, %lld ms checking %lld MB; %s\n", (long long)st[0], secs() - t, (long long)st[2],
			       (long long)(st[1] >> 20), same_file());
		}
		return 0;
	}
	suite(false, quick ? 60 : 160, 20000, quick);
	suite(true, quick ? 60 : 160, 20000, quick);
	suite(false, 45, 1, true); // a save point after every entry
	killed(quick ? 3 : 25);
	printf("%d checks, %d failed\n", checks, failed);
	return failed ? 1 : 0;
}
