#ifndef JOEY_UPSCALE_PAGES_H_
#define JOEY_UPSCALE_PAGES_H_

// Joey64 (2026-12-13): upscaled RDRAM in 16 KB pages (rdp_renderer.cpp joey_upscale_map).
// The upscaled colour buffer starts with a 4 KB header: word 0 = pool capacity in pages, word 1 + p = the slot
// holding RDRAM page p (0 = a never-written page, which reads the scratch slot 0). Each sample has its own plane of
// capacity pages after the header (sample-major, so consecutive slots are contiguous in a plane). The hidden buffer
// has the same layout at half the bytes (one entry a 16-bit half-word, its header unused padding), so a colour
// half-word's position is also its hidden entry's.
// The including shader defines RDRAM_SIZE, JOEY_UP_WORD(i), which reads word i of the upscaled colour buffer, and the
// constant bool JOEY_UP_FLAT: the renderer's flat layout (Renderer::joey_up_flat): no header and no scratch slot, each
// sample's plane is plain RDRAM (sample s's byte b at s * RDRAM_SIZE + b), so a 4x colour buffer is exactly 128 MB and
// fits a 128 MB maxStorageBufferRange (Adreno 6xx/7xx), and an address is arithmetic on constants. The page lookups
// cost Adreno 6xx 10-13% at 2x (RP5 650, Duo Lite 610), so the renderer pages only where memory is short or the flat
// buffers don't fit the range. The super-sampled write masks are a buffer of their own (memory_interfacing.h).

const uint JOEY_PAGE_SHIFT = 14u;
const uint JOEY_PAGE_BYTES = 1u << JOEY_PAGE_SHIFT;
const uint JOEY_HEADER_BYTES = 4096u;

// The header never changes during a dispatch, but the shaders store into the same buffer, so the compiler must reload
// it after every store. Each invocation keeps the capacity and its last two pages' slots instead (a pixel's colour and
// depth pages): New Tetris 4x on the Odin 3 Portal lost 2.5% to the reloads.
uint joey_cap_cached = 0xffffffffu;
uint joey_page0 = 0xffffffffu, joey_slot0 = 0u, joey_page1 = 0xffffffffu, joey_slot1 = 0u;

uint joey_cap()
{
	if (JOEY_UP_FLAT)
		return uint(RDRAM_SIZE) / JOEY_PAGE_BYTES;
	if (joey_cap_cached == 0xffffffffu)
		joey_cap_cached = JOEY_UP_WORD(0u);
	return joey_cap_cached;
}

uint joey_slot_of(uint page)
{
	if (page == joey_page0)
		return joey_slot0;
	if (page == joey_page1)
		return joey_slot1;
	uint slot = JOEY_UP_WORD(1u + page);
	joey_page1 = joey_page0;
	joey_slot1 = joey_slot0;
	joey_page0 = page;
	joey_slot0 = slot;
	return slot;
}

// Element e of size 1 << k (bytes) in sample `slice` -> its element index in the upscaled buffer.
uint joey_paged(uint e, uint k, uint slice)
{
	uint b = (e << k) & (uint(RDRAM_SIZE) - 1u);
#if SAMPLE_MAJOR
	// One plane a sample, for sm8250.hpp's GPUs: the layout of sample_major.inc's modules.
	if (JOEY_UP_FLAT)
		return (slice * uint(RDRAM_SIZE) + b) >> k;
	uint slot = joey_slot_of(b >> JOEY_PAGE_SHIFT);
	return (JOEY_HEADER_BYTES + (slice * joey_cap() + slot) * JOEY_PAGE_BYTES + (b & (JOEY_PAGE_BYTES - 1u))) >> k;
#else
	uint header = 0u;
    if (!JOEY_UP_FLAT) {
        uint slot = joey_slot_of(b >> JOEY_PAGE_SHIFT);
        b = slot * JOEY_PAGE_BYTES + (b & (JOEY_PAGE_BYTES - 1u));
        header = JOEY_HEADER_BYTES;
    }
    return (header + (b & ~3u) * JOEY_LAYOUT_SAMPLES + slice * 4u + (b & 3u)) >> k;
#endif
}

#endif
