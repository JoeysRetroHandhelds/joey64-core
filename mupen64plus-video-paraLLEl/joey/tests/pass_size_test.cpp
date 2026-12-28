// Joey64: pass_size.h's rule on a PC. sh pass_size_test.sh
#include "../pass_size.h"
#include <initializer_list>
#include <stdio.h>

static int failed;

static void is(const char *what, const RDP::PassSize &r, unsigned prims, unsigned idle, bool lean)
{
	if (r.prims == prims && r.idle == idle && r.lean == lean)
		return;
	printf("FAILED: %s: %u/%u/%d, should be %u/%u/%d\n", what, r.prims, r.idle, int(r.lean), prims, idle, int(lean));
	failed++;
}

static RDP::PassSize at(const char *lean_at, const char *max_prims, unsigned x, unsigned y, bool can = true)
{
	return RDP::joey_pass_size(lean_at, max_prims, nullptr, nullptr, nullptr, x, y, 992, can);
}

int main()
{
	// "all" is every scale, half steps too; nothing else is a word.
	for (unsigned x = 1; x <= 9; x++)
	{
		is("all, whole step", at("all", "512", x, x), 992, 256, true);
		is("all, half step", at("all", "512", x, x + 1), 992, 256, true);
		is("a list, half step", at("1_2_3_4_5_6_8_9", "512", x, x + 1), 512, 0, false);
		for (const char *l : { "ALL", "all_", "al", "all2", "2_all", "any" })
			is(l, at(l, "512", x, x), 512, 0, false);
	}
	// The measured scales.
	is("4 at 4x", at("4", "512", 4, 4), 992, 256, true);
	is("2_4 at 2x", at("2_4", "512", 2, 2), 992, 256, true);
	is("2_4 at 4x", at("2_4", "512", 4, 4), 992, 256, true);
	is("1 at 1x", at("1", "512", 1, 1), 992, 256, true);
	// The steps in between: 3.5x is 3 across and 4 down, 1.5x 1 and 2, 2.5x 2 and 3.
	is("4 at 3.5x", at("4", "512", 3, 4), 512, 0, false);
	is("2_4 at 1.5x", at("2_4", "512", 1, 2), 512, 0, false);
	is("2_4 at 2.5x", at("2_4", "512", 2, 3), 512, 0, false);
	// A half step by both its factors: only that step, beside whole ones, and never turned round.
	is("2_1x2_2x3 at 1.5x", at("2_1x2_2x3", "512", 1, 2), 992, 256, true);
	is("2_1x2_2x3 at 2.5x", at("2_1x2_2x3", "512", 2, 3), 992, 256, true);
	is("2_1x2_2x3 at 2x", at("2_1x2_2x3", "512", 2, 2), 992, 256, true);
	is("2_1x2_2x3 at 1x", at("2_1x2_2x3", "512", 1, 1), 512, 0, false);
	is("2_1x2_2x3 at 3x", at("2_1x2_2x3", "512", 3, 3), 512, 0, false);
	is("2_1x2_2x3 at 3.5x", at("2_1x2_2x3", "512", 3, 4), 512, 0, false);
	is("1x2 at 2x1", at("1x2", "512", 2, 1), 512, 0, false);
	for (const char *l : { "1x", "x2", "1x2x3", "1x2_", "1xx2", "1X2", "1x 2", "1x222" })
		is(l, at(l, "512", 1, 2), 512, 0, false);
	// Every other scale, also one changed to while running: the size that was set.
	const unsigned others[] = { 1, 2, 3, 5, 6, 8, 9 };
	for (unsigned s : others)
	{
		is("4 elsewhere", at("4", "512", s, s), 512, 0, false);
		is("4 elsewhere, 256 set", at("4", "256", s, s), 256, 0, false);
	}
	is("14 isn't 4", at("14", "512", 4, 4), 512, 0, false);
	// Off, or can't.
	is("0 at 4x", at("0", "512", 4, 4), 512, 0, false);
	is("no lean programs", at("4", "512", 4, 4, false), 512, 0, false);
	is("a build of 512", RDP::joey_pass_size("4", "512", nullptr, nullptr, nullptr, 4, 4, 512, true), 512, 0, false);
	// A list with anything but whole factors and "_" in it is refused whole, also where a factor before or after it would fit.
	const char *const malformed[] = { "x4", "4invalid", "4x", "4_", "_4", "4__2", "2_4x", "2x_4", "4_x", "2,4", "2 4", " 4", "4 ", "+4", "-4", "4.0",
	                                  "0x4", "4_100", "4294967300", "18446744073709551620", "_", "x" };
	for (const char *m : malformed)
	{
		is(m, at(m, "512", 4, 4), 512, 0, false);
		is(m, at(m, "256", 2, 2), 256, 0, false);
	}
	is("three factors", at("1_2_4", "512", 2, 2), 992, 256, true);
	is("another order", at("4_2", "512", 2, 2), 992, 256, true);
	// Without a list the single switches count at every scale; with one they don't.
	is("nothing set", at(nullptr, nullptr, 4, 4), 256, 0, false);
	is("empty list", at("", "992", 1, 1), 992, 0, false);
	is("single switches", RDP::joey_pass_size(nullptr, "992", "2", "256", nullptr, 3, 4, 992, true), 992, 256, true);
	is("single switches beside a list", RDP::joey_pass_size("4", "512", "2", "256", nullptr, 8, 8, 992, true), 512, 0, false);
	is("a size that isn't one", at(nullptr, "500", 1, 1), 256, 0, false);
	is("a size past the build", at(nullptr, "1024", 1, 1), 256, 0, false);
	// The early end while the GPU is idle: beside a list only a plain "0" takes it away, and only where it is lean.
	const struct { const char *what, *list, *idle; unsigned scale; bool can; unsigned prims, want; bool lean; } early[] = {
		{ "early end off at 1x", "1", "0", 1, true, 992, 0, true }, { "early end off, 2_4 at 2x", "2_4", "0", 2, true, 992, 0, true },
		{ "early end off, 2_4 at 4x", "2_4", "0", 4, true, 992, 0, true }, { "early end not set", "1", nullptr, 1, true, 992, 256, true },
		{ "early end empty", "1", "", 1, true, 992, 256, true }, { "early end 128", "1", "128", 1, true, 992, 256, true },
		{ "early end 00", "1", "00", 1, true, 992, 256, true }, { "early end 0x", "1", "0x", 1, true, 992, 256, true },
		{ "early end off, scale not listed", "4", "0", 1, true, 512, 0, false }, { "early end 256, scale not listed", "4", "256", 1, true, 512, 0, false },
		{ "early end off, malformed list", "1x", "0", 1, true, 512, 0, false }, { "early end off, no lean programs", "1", "0", 1, false, 512, 0, false },
		{ "early end off without a list", nullptr, "0", 1, true, 512, 0, false }, { "early end 128 without a list", nullptr, "128", 1, true, 512, 128, false },
	};
	for (const auto &c : early)
		is(c.what, RDP::joey_pass_size(c.list, "512", nullptr, c.idle, nullptr, c.scale, c.scale, 992, c.can), c.prims, c.want, c.lean);
	// The tight spacing: with a list only where it is lean, without one everywhere.
	const struct { const char *what, *list, *tight; unsigned scale; bool can, want; } spacing[] = {
		{ "tight at 4x", "4", "1", 4, true, true }, { "tight at 2x", "4", "1", 2, true, false },
		{ "tight at 8x", "4", "1", 8, true, false }, { "tight, list off", "0", "1", 4, true, false },
		{ "tight, malformed list", "4x", "1", 4, true, false }, { "tight, no lean programs", "4", "1", 4, false, false },
		{ "tight not set", "4", nullptr, 4, true, false }, { "tight 0", "4", "0", 4, true, false },
		{ "tight without a list", nullptr, "1", 8, true, true },
	};
	for (const auto &c : spacing)
	{
		if (RDP::joey_pass_size(c.list, "512", nullptr, nullptr, c.tight, c.scale, c.scale, 992, c.can).tight == c.want)
			continue;
		printf("FAILED: %s\n", c.what);
		failed++;
	}
	if (!failed)
		printf("pass size: all fine\n");
	return failed != 0;
}
