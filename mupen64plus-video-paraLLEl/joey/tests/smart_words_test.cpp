// smart_words_test.cpp: every CPU access that reads a drawn byte must count as touching the drawing, with RDRAM word-swapped
// as the core keeps it. Run by smart_words_test.sh.
#include "../smart_words.h"
#include <stdio.h>
#include <string.h>

static int bad = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { if (bad++ < 10) printf("line %d: %s (width %u rows %u at %x, %u bytes at %x)\n", __LINE__, #c, width, rows, start, bytes, at); } } while (0)

static bool overlap(uint32_t a, uint32_t b, uint32_t start, uint32_t end) { return a < end && b > start; }
static bool words(uint32_t at, uint32_t bytes, uint32_t start, uint32_t end)
{
	return overlap(RDP::smart_word_start(at), RDP::smart_word_end(at + bytes), start, end);
}

int main()
{
	const uint32_t widths[] = { 1, 2, 31, 32, 33, 63, 64, 65 }, rows_of[] = { 1, 3, 8 };
	static uint8_t drawn[4096];
	unsigned old_missed = 0;
	for (uint32_t width : widths)
		for (uint32_t rows : rows_of)
			for (uint32_t size = 1; size <= 2; size++)
				for (uint32_t start = 0x400; start < 0x410; start += 8)
				{
					// What the GPU writes: pixel by pixel, 8- or 16-bit, in word-swapped memory.
					const uint32_t end = start + width * rows * size;
					memset(drawn, 0, sizeof(drawn));
					for (uint32_t a = start; a < end; a++)
						drawn[a ^ 3] = 1;
					for (uint32_t bytes = 1; bytes <= 8; bytes *= 2)
						for (uint32_t at = start - 16; at < end + 16; at++)
						{
							bool reads = false;
							for (uint32_t i = 0; i < bytes; i++)
								reads |= drawn[at + i] != 0;
							const bool own = words(at, bytes, start, end), wide = words(at, 8, start, end);
							CHECK(!reads || own);
							CHECK(!own || wide);
							old_missed += reads && !overlap(at, at + bytes, start, end);
							// Whole words beside the drawing stay out of its way.
							if (at + bytes <= RDP::smart_word_start(start) || at >= RDP::smart_word_end(end))
								CHECK(!own);
						}
				}
	uint32_t width = 0, rows = 0, start = 0, bytes = 0, at = 0;
	CHECK(old_missed > 0); // the byte ranges alone miss some: this test can fail
	// Conker's word in front of its depth buffer: not in it, but the 8-byte look still sees the buffer.
	CHECK(!words(0x0e9d7c, 4, 0x0e9d80, 0x0fc980) && words(0x0e9d7c, 8, 0x0e9d80, 0x0fc980));
	printf("smart words: %d checks, %d failed (%u reads missed by byte ranges)\n", checks, bad, old_missed);
	return bad != 0;
}
