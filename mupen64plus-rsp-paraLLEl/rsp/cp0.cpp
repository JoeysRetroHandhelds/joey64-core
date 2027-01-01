#include "../state.hpp"
#include <string.h>
#include <stdlib.h>

#ifdef PARALLEL_INTEGRATION
#include "../rsp_1.1.h"
#include "m64p_plugin.h"
namespace RSP
{
extern RSP_INFO rsp;
extern short MFC0_count[32];
extern int SP_STATUS_TIMEOUT;
extern unsigned DMA_poll_count;
extern bool yield_halt;
} // namespace RSP
extern "C" int joey64_rsp_dma_yield; // rsp_core.c: the last yield was a DMA poll
// rdram.c: async parallel-RDP's DMA guard (NULL unless parallel-RDP set it). Release audit 0.2.14 (finding 2): the
// microcode's own DMA into RDRAM was the one write path the guard didn't see.
extern "C" void (*rdram_dma_guard)(uint32_t dram_addr, uint32_t length);
extern "C" int rdram_dma_guard_src;
// Dev (N64_AGUARD_READ, 2026-12-10): the microcode's DMA reads of RDRAM, and the end of each guarded DMA.
extern "C" void (*rdram_read_guard)(uint32_t dram_addr, uint32_t length);
extern "C" void (*rdram_dma_guard_end)(void);
// N64_WIDE (arMLEt, joey64_armlet.c): called after a single 64-byte copy into DMEM, the size of a matrix. NULL unless it is on.
extern "C" { void (*rsp_wide_dma)(uint32_t *words); }
// The same for a single copy of 512 bytes or more to the start of DMEM: a microcode's data.
extern "C" { void (*rsp_wide_data)(uint32_t source, uint32_t length); }
#endif
#include "../prsp_rdp_defer.h"

using namespace RSP;

#ifdef PRSP_NATIVE
#ifndef PARALLEL_INTEGRATION
#error PRSP_NATIVE needs PARALLEL_INTEGRATION
#endif
#include "../prsp_native.h"
#include <vector>
// Native-routine hook (prsp_native.h), from beebono's parallel-rsp fork (m64p-aarch64 3d0dc10) for arMLEt: recording of the
// effectful SP register writes, and the sandbox for its native runs. Both are off unless arMLEt (N64_RSP_NATIVE=1) turns them on.
namespace
{
const PrspNativeHost *nat_host;
bool nat_rec, nat_sandbox;
bool nat_hash; // the recorded DMA writes and command lists are hashed (the listener may take the bytes itself instead)
uint64_t nat_dma_hash;
uint32_t nat_dma_a, nat_dma_b, nat_dma_c;
struct NatUndo
{
	uint32_t addr;
	std::vector<uint8_t> old;
};
std::vector<NatUndo> nat_undo;

inline uint64_t nat_fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = static_cast<const uint8_t *>(p);
	for (size_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 0x100000001b3ull;
	return h;
}

inline void nat_emit(uint32_t kind, uint32_t a, uint32_t b, uint32_t c, uint64_t hash)
{
	if (nat_host && nat_host->event)
	{
		PrspNativeEvent ev = { kind, a, b, c, hash };
		nat_host->event(nat_host->user, &ev);
	}
}

// before / after an SP DMA row is copied to RDRAM (byte address, byte count)
inline void nat_dma_row_before(RSP::CPUState *rsp, uint32_t addr, uint32_t n)
{
	if (nat_sandbox)
	{
		NatUndo u;
		u.addr = addr;
		u.old.assign(reinterpret_cast<uint8_t *>(rsp->rdram) + addr, reinterpret_cast<uint8_t *>(rsp->rdram) + addr + n);
		nat_undo.push_back(std::move(u));
	}
}
inline void nat_dma_row_after(RSP::CPUState *rsp, uint32_t addr, uint32_t n)
{
	if (nat_rec && nat_hash)
	{
		nat_dma_hash = nat_fnv(nat_dma_hash, &addr, 4);
		nat_dma_hash = nat_fnv(nat_dma_hash, &n, 4);
		nat_dma_hash = nat_fnv(nat_dma_hash, reinterpret_cast<uint8_t *>(rsp->rdram) + addr, n);
	}
}
} // namespace
#define NAT_DMA_ROW_BEFORE(addr, n) nat_dma_row_before(rsp, addr, n)
#define NAT_DMA_ROW_AFTER(addr, n) nat_dma_row_after(rsp, addr, n)
#else
#define NAT_DMA_ROW_BEFORE(addr, n) ((void)0)
#define NAT_DMA_ROW_AFTER(addr, n) ((void)0)
#endif

extern "C"
{

#ifdef INTENSE_DEBUG
	void log_rsp_mem_parallel(void);
#endif

	int RSP_MFC0(RSP::CPUState *rsp, unsigned rt, unsigned rd)
	{
		rd &= 15;
		uint32_t res = *rsp->cp0.cr[rd];
		if (rt)
			rsp->sr[rt] = res;

#ifdef PARALLEL_INTEGRATION
		if (rd == CP0_REGISTER_SP_STATUS)
		{
			// Might be waiting for the CPU to set a signal bit on the STATUS register. Increment timeout
			RSP::MFC0_count[rt] += 1;
			if (RSP::MFC0_count[rt] >= RSP::SP_STATUS_TIMEOUT)
			{
				*RSP::rsp.SP_STATUS_REG |= SP_STATUS_HALT;
				RSP::yield_halt = true; // a yield to the CPU, not the task halting (parallel.cpp)
				joey64_rsp_dma_yield = 0;
				return MODE_CHECK_FLAGS;
			}
		}
#endif

#if 0 // FIXME: this is broken with upstream mupen64plus-core
		if (rd == CP0_REGISTER_SP_SEMAPHORE)
		{
			if (*rsp->cp0.cr[CP0_REGISTER_SP_SEMAPHORE])
			{
#ifdef PARALLEL_INTEGRATION
				RSP::MFC0_count[rt] += 8; // Almost certainly waiting on the CPU. Timeout faster.
				if (RSP::MFC0_count[rt] >= RSP::SP_STATUS_TIMEOUT)
				{
					*RSP::rsp.SP_STATUS_REG |= SP_STATUS_HALT;
					return MODE_CHECK_FLAGS;
				}
#endif
			}
			else
				*rsp->cp0.cr[CP0_REGISTER_SP_SEMAPHORE] = 1;
		}
#endif

		//if (rd == 4) // SP_STATUS_REG
		//   fprintf(stderr, "READING STATUS REG!\n");

		return MODE_CONTINUE;
	}

#define RSP_HANDLE_STATUS_WRITE(flag) \
	switch (rt & (SP_SET_##flag | SP_CLR_##flag)) \
	{ \
		case SP_SET_##flag: status |= SP_STATUS_##flag; break; \
		case SP_CLR_##flag: status &= ~SP_STATUS_##flag; break; \
		default: break; \
	}

	static inline int rsp_status_write(RSP::CPUState *rsp, uint32_t rt)
	{
		//fprintf(stderr, "Writing 0x%x to status reg!\n", rt);

		uint32_t status = *rsp->cp0.cr[CP0_REGISTER_SP_STATUS];

		RSP_HANDLE_STATUS_WRITE(HALT)
		RSP_HANDLE_STATUS_WRITE(SSTEP)
		RSP_HANDLE_STATUS_WRITE(INTR_BREAK)
		RSP_HANDLE_STATUS_WRITE(SIG0)
		RSP_HANDLE_STATUS_WRITE(SIG1)
		RSP_HANDLE_STATUS_WRITE(SIG2)
		RSP_HANDLE_STATUS_WRITE(SIG3)
		RSP_HANDLE_STATUS_WRITE(SIG4)
		RSP_HANDLE_STATUS_WRITE(SIG5)
		RSP_HANDLE_STATUS_WRITE(SIG6)
		RSP_HANDLE_STATUS_WRITE(SIG7)

		switch (rt & (SP_SET_INTR | SP_CLR_INTR))
		{
			case SP_SET_INTR: *rsp->cp0.irq |= 1; break;
			case SP_CLR_INTR: *rsp->cp0.irq &= ~1; break;
			default: break;
		}

		if (rt & SP_CLR_BROKE)
			status &= ~SP_STATUS_BROKE;

		*rsp->cp0.cr[CP0_REGISTER_SP_STATUS] = status;
		return ((*rsp->cp0.irq & 1) || (status & SP_STATUS_HALT)) ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}

#ifdef PARALLEL_INTEGRATION
	// From beebono's parallel-rsp fork (Joey64: N64_RSP_BJIT=1 only, CPUState::fast_dma). The only way the RSP itself can
	// modify IMEM is an SP DMA read (stores address DMEM only). Copies `bytes` (a multiple of 4) from `src` to IMEM at byte
	// offset `off` (off + bytes <= 0x1000) and marks the code blocks dirty. With imem_skip_identical a block is marked
	// (together with its predecessor, because a compiled region starting there can extend into it) only when the copy
	// actually changes one of its bytes: microcode that is reloaded unchanged (the boot ucode copies the same text to IMEM
	// for every task) then keeps its compiled blocks. Returns whether any byte changed (Joey64's DMA poll stop).
	static inline bool copy_to_imem(RSP::CPUState *rsp, unsigned off, const uint32_t *src, unsigned bytes)
	{
		bool changed = false;
		if (!bytes)
			return false;
		const unsigned end = off + bytes;
		for (unsigned block = off / CODE_BLOCK_SIZE; block <= (end - 1) / CODE_BLOCK_SIZE; block++)
		{
			const unsigned b0 = block * CODE_BLOCK_SIZE > off ? block * CODE_BLOCK_SIZE : off;
			const unsigned b1 = (block + 1) * CODE_BLOCK_SIZE < end ? (block + 1) * CODE_BLOCK_SIZE : end;
			uint32_t *dst = rsp->imem + (b0 >> 2);
			const uint32_t *from = src + ((b0 - off) >> 2);
			const bool differs = memcmp(dst, from, b1 - b0) != 0;
			changed |= differs;
			if (rsp->imem_skip_identical && !differs)
				continue;
			rsp->dirty_blocks |= (0x3 << block) >> 1;
			memcpy(dst, from, b1 - b0);
		}
		return changed;
	}

	// An SP DMA stays in the 4 KB it starts in: the address wraps from the end of DMEM to its start (IMEM likewise), also
	// from row to row. It ran on from DMEM into IMEM, so libdragon's depth clear (one DMA of 40 rows of 3840 bytes from a
	// filled DMEM) put microcode into every second 4 KB of the depth buffer: fog coloured stripes in Half-Life 64.
	static inline uint32_t sp_dma_add(uint32_t addr, uint32_t n)
	{
		return (addr & 0x1000) | ((addr + n) & 0xfff);
	}

	static int rsp_dma_read(RSP::CPUState *rsp)
	{
		uint32_t length_reg = *rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH];
		uint32_t length = (length_reg & 0xFFF) + 1;
		uint32_t skip = (length_reg >> 20) & 0xFFF;
		unsigned count = (length_reg >> 12) & 0xFF;

		// Force alignment.
		length = (length + 0x7) & ~0x7;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] &= ~0x7; // SP memory address in 8-byte units (hardware; parallel-rsp PR 14)
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] &= ~0x7;

		// Check length.
		if (((*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] & 0xFFF) + length) > 0x1000)
			length = 0x1000 - (*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] & 0xFFF);

		unsigned i = 0;
		uint32_t source = *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM];
		uint32_t dest = *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE];
#ifdef PARALLEL_INTEGRATION
		const uint32_t dest_first = dest;
#endif
		// Joey64 (2026-11-13): an RSP program that never halts and waits for the CPU by reading the same RDRAM again
		// and again (Thornmarked's microcode) held the emulation thread for good: the core runs a task until it halts,
		// and only an SP_STATUS polling loop gave the CPU its turn (MFC0_count).
		// DMAs that bring nothing new, 256 in a row (whatever their addresses: it may read a few places in turn), are
		// that loop: stop here as the SP_STATUS timeout does, and the core carries the task on after the CPU has run
		// (rsp_task_locked, SP_INT).
		bool changed = false;

#ifdef INTENSE_DEBUG
		fprintf(stderr, "DMA READ: (0x%x <- 0x%x) len %u, count %u, skip %u\n", dest & 0x1ffc, source & 0x7ffffc,
		        length, count + 1, skip);
#endif
#ifdef PARALLEL_INTEGRATION
		// N64_AGUARD_READ (async parallel-RDP): drawn bytes still to land wait for their stamp before the copy.
		if (rdram_read_guard)
		{
			rdram_dma_guard_src = 1;
			if (source < 0x800000)
				rdram_read_guard(source, (count + 1) * (length + skip));
			rdram_dma_guard_src = 0;
		}
#endif

		do
		{
			const uint32_t dest_start = dest & 0x1FFC;
			const uint32_t source_start = source & 0xFFFFFC;
			if (rsp->fast_dma && (dest_start & 0xfff) + length <= 0x1000 && source_start + length <= 0x800000)
			{
				// The row neither wraps in RDRAM nor straddles DMEM / IMEM: plain copy.
				const uint32_t *from = rsp->rdram + (source_start >> 2);
				if (dest_start & 0x1000)
					changed |= copy_to_imem(rsp, dest_start & 0xfff, from, length);
				else
				{
					uint32_t *to = rsp->dmem + (dest_start >> 2);
					if (memcmp(to, from, length))
					{
						changed = true;
						memcpy(to, from, length);
					}
				}
				source += length + skip;
				dest = sp_dma_add(dest, length);
				continue;
			}

			unsigned j = 0;
			do
			{
				uint32_t source_addr = (source + j) & 0xFFFFFC;
				uint32_t dest_addr = sp_dma_add(dest, j) & 0x1FFC;
				// Past the 8 MB of RDRAM: zeros (it wrapped to the start of memory; parallel-n64 0a7bf964).
				uint32_t word = source_addr < 0x800000 ? rsp->rdram[source_addr >> 2] : 0;

				if ((dest_addr & 0x1000) && rsp->fast_dma)
					changed |= copy_to_imem(rsp, dest_addr & 0xfff, &word, 4); // a row that wraps (N64_RSP_BJIT=1)
				else if (dest_addr & 0x1000)
				{
					// Invalidate IMEM.
					unsigned block = (dest_addr & 0xfff) / CODE_BLOCK_SIZE;
					rsp->dirty_blocks |= (0x3 << block) >> 1;
					//rsp->dirty_blocks = ~0u;
					changed |= rsp->imem[(dest_addr & 0xfff) >> 2] != word;
					rsp->imem[(dest_addr & 0xfff) >> 2] = word;
				}
				else
				{
					changed |= rsp->dmem[dest_addr >> 2] != word;
					rsp->dmem[dest_addr >> 2] = word;
				}

				j += 4;
			} while (j < length);

			source += length + skip;
			dest = sp_dma_add(dest, length);
		} while (++i <= count);

#ifdef PARALLEL_INTEGRATION
		if (rsp_wide_dma && (length == 64 || length == 72) && count == 0 && !(dest_first & 0x1000) && (dest_first & 0xfff) <= 0xfc0)
			rsp_wide_dma(rsp->dmem + ((dest_first & 0xfff) >> 2)); // (72: F3DEX 0.96 and 1.00 give the length as 64, not 63)
		else if (rsp_wide_data && length >= 0x200 && count == 0 && (dest_first & 0x1fff) < 0x100)
			rsp_wide_data(source - length - skip, length);
#endif

		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = source;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = dest;
		*rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH] = 0xff8;
#ifdef PARALLEL_INTEGRATION
		if (rdram_dma_guard_end)
			rdram_dma_guard_end();
#endif

#ifdef INTENSE_DEBUG
		log_rsp_mem_parallel();
#endif
		if (!changed)
		{
			if (++RSP::DMA_poll_count >= 256)
			{
				RSP::DMA_poll_count = 0;
				*RSP::rsp.SP_STATUS_REG |= SP_STATUS_HALT;
				RSP::yield_halt = true; // a yield to the CPU, not the task halting (parallel.cpp)
				joey64_rsp_dma_yield = 1;
				return MODE_CHECK_FLAGS;
			}
		}
		else
			RSP::DMA_poll_count = 0;
		return rsp->dirty_blocks ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}

	static void rsp_dma_write(RSP::CPUState *rsp)
	{
		uint32_t length_reg = *rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH];
		uint32_t length = (length_reg & 0xFFF) + 1;
		uint32_t skip = (length_reg >> 20) & 0xFFF;
		unsigned count = (length_reg >> 12) & 0xFF;

		// Force alignment.
		length = (length + 0x7) & ~0x7;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] &= ~0x7; // SP memory address in 8-byte units (hardware; parallel-rsp PR 14)
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] &= ~0x7;

		// Check length.
		if (((*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] & 0xFFF) + length) > 0x1000)
			length = 0x1000 - (*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] & 0xFFF);

		uint32_t dest = *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM];
		uint32_t source = *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE];
#ifdef PRSP_NATIVE
		if (!nat_sandbox)
#endif
			PRSP_RDP_DEFER_DMA_WRITE(dest, length, skip, count);

#ifdef INTENSE_DEBUG
		fprintf(stderr, "DMA WRITE: (0x%x <- 0x%x) len %u, count %u, skip %u\n", dest & 0x7ffffc, source & 0x1ffc,
		        length, count + 1, skip);
#endif

		// Async parallel-RDP: wait for RDP writes still to come to these pages before writing over them.
		// Dev (low-end, 2026-12-08): N64_RDP_ASYNC_GUARD_RSP=0 leaves the microcode's DMA out of the guard (as before the
		// 0.2.14 release audit), to measure what this hook costs async Mali (Banjo / OoT 26-57% slower than 0.2.13).
		static const int rsp_guard = !(getenv("N64_RDP_ASYNC_GUARD_RSP") && getenv("N64_RDP_ASYNC_GUARD_RSP")[0] == '0');
		if (rdram_dma_guard && rsp_guard && dest < 0x800000)
		{
			// 1: one run of bytes, all written; 2: the range holds skip gaps the DMA doesn't write (N64_AGUARD_FORWARD
			// forwards only whole runs: a gap may hold drawn bytes still to come back).
			rdram_dma_guard_src = skip == 0 && dest + (count + 1) * length <= 0x800000 ? 1 : 2;
			rdram_dma_guard(dest, (count + 1) * (length + skip));
			rdram_dma_guard_src = 0;
		}

		unsigned i = 0;
		do
		{
			const uint32_t source_start = source & 0x1FFC;
			const uint32_t dest_start = dest & 0xFFFFFC;
			if (rsp->fast_dma && (source_start & 0xfff) + length <= 0x1000 && dest_start + length <= 0x800000)
			{
				// From beebono's fork (N64_RSP_BJIT=1 only): one memcpy per row.
				const uint32_t *src = (source_start & 0x1000) ? rsp->imem + ((source_start & 0xfff) >> 2)
				                                              : rsp->dmem + (source_start >> 2);
				NAT_DMA_ROW_BEFORE(dest_start, length);
				memcpy(rsp->rdram + (dest_start >> 2), src, length);
				NAT_DMA_ROW_AFTER(dest_start, length);
				source = sp_dma_add(source, length);
				dest += length + skip;
				continue;
			}

			unsigned j = 0;

			do
			{
				uint32_t source_addr = sp_dma_add(source, j) & 0x1FFC;
				uint32_t dest_addr = (dest + j) & 0xFFFFFC;

				j += 4;
				if (dest_addr >= 0x800000)
					continue; // past RDRAM: nothing is written
				NAT_DMA_ROW_BEFORE(dest_addr, 4);
				rsp->rdram[dest_addr >> 2] =
				    (source_addr & 0x1000) ? rsp->imem[(source_addr & 0xfff) >> 2] : rsp->dmem[source_addr >> 2];
				NAT_DMA_ROW_AFTER(dest_addr, 4);
			} while (j < length);

			source = sp_dma_add(source, length);
			dest += length + skip;
		} while (++i <= count);

		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = source;
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = dest;
		*rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH] = 0xff8;
		if (rdram_dma_guard_end)
			rdram_dma_guard_end();
#ifdef INTENSE_DEBUG
		log_rsp_mem_parallel();
#endif
	}
#endif

	int RSP_MTC0(RSP::CPUState *rsp, unsigned rd, unsigned rt)
	{
		uint32_t val = rsp->sr[rt];

		switch (static_cast<CP0Registers>(rd & 15))
		{
		case CP0_REGISTER_DMA_CACHE:
			*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = val & 0x1fff;
			break;

		case CP0_REGISTER_DMA_DRAM:
			*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = val & 0xffffff;
			break;

		case CP0_REGISTER_DMA_READ_LENGTH:
			*rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH] = val;
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_DMA_RD, *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE], *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM], val, 0);
#endif
#ifdef PARALLEL_INTEGRATION
			return rsp_dma_read(rsp);
#else
			return MODE_DMA_READ;
#endif

		case CP0_REGISTER_DMA_WRITE_LENGTH:
			*rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH] = val;
#ifdef PRSP_NATIVE
			nat_dma_hash = 0xcbf29ce484222325ull;
			nat_dma_a = *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE];
			nat_dma_b = *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM];
			nat_dma_c = val;
#endif
#ifdef PARALLEL_INTEGRATION
			rsp_dma_write(rsp);
#endif
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_DMA_WR, nat_dma_a, nat_dma_b, nat_dma_c, nat_dma_hash);
#endif
			break;

		case CP0_REGISTER_SP_STATUS:
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_STATUS, val, 0, 0, 0);
#endif
			return rsp_status_write(rsp, val);

		case CP0_REGISTER_SP_SEMAPHORE:
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_SEMAPHORE, val, 0, 0, 0);
#endif
			// Any write to the semaphore register, regardless of value, sets it to 0 for the next read
			*rsp->cp0.cr[CP0_REGISTER_SP_SEMAPHORE] = 0;
			break;

		case CP0_REGISTER_CMD_START:
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_CMD_START, val & 0xfffffff8u, 0, 0, 0);
			if (!nat_sandbox)
#endif
				PRSP_RDP_DEFER_FLUSH(PRSP_RDP_FLUSH_START);
#ifdef INTENSE_DEBUG
			fprintf(stderr, "CMD_START 0x%x\n", val & 0xfffffff8u);
#endif
			*rsp->cp0.cr[CP0_REGISTER_CMD_START] = *rsp->cp0.cr[CP0_REGISTER_CMD_CURRENT] =
			    *rsp->cp0.cr[CP0_REGISTER_CMD_END] = val & 0x00fffff8u; // Joey64 (queue 5y, Alien Sun): the RDP command addresses are 24 bits
			break;

		case CP0_REGISTER_CMD_END:
#ifdef INTENSE_DEBUG
			fprintf(stderr, "CMD_END 0x%x\n", val & 0xfffffff8u);
#endif
#ifdef PRSP_NATIVE
			if (nat_rec)
			{
				const uint32_t cur = *rsp->cp0.cr[CP0_REGISTER_CMD_CURRENT], end = val & 0x00fffff8u;
				const uint32_t st = *rsp->cp0.cr[CP0_REGISTER_CMD_STATUS];
				uint64_t h = 0xcbf29ce484222325ull;
				if (nat_hash && end > cur && end - cur <= (1u << 20))
					for (uint32_t a = cur; a < end; a += 4)
					{
						const uint32_t w = (st & 1) ? rsp->dmem[(a & 0xfff) >> 2] : rsp->rdram[(a & 0x7ffffc) >> 2];
						h = nat_fnv(h, &w, 4);
					}
				nat_emit(PRSP_EV_CMD_END, cur, end, st, h);
			}
#endif
			*rsp->cp0.cr[CP0_REGISTER_CMD_END] = val & 0x00fffff8u; // Joey64 (queue 5y, Alien Sun): the RDP command addresses are 24 bits

#ifdef PARALLEL_INTEGRATION
#ifdef PRSP_NATIVE
			if (!nat_sandbox)
#endif
				RSP::rsp.ProcessRdpList();
#endif
			break;

		case CP0_REGISTER_CMD_CLOCK:
			*rsp->cp0.cr[CP0_REGISTER_CMD_CLOCK] = val;
			break;

		case CP0_REGISTER_CMD_STATUS:
#ifdef PRSP_NATIVE
			if (nat_rec)
				nat_emit(PRSP_EV_CMD_STATUS, val, 0, 0, 0);
			if (!nat_sandbox)
#endif
				PRSP_RDP_DEFER_FLUSH(PRSP_RDP_FLUSH_STATUS);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x1) << 0);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x2) << 0);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x4) << 1);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x8) << 1);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x10) << 2);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x20) << 2);
			*rsp->cp0.cr[CP0_REGISTER_CMD_TMEM_BUSY] &= !(val & 0x40) * -1;
			*rsp->cp0.cr[CP0_REGISTER_CMD_CLOCK] &= !(val & 0x200) * -1;
			break;

		case CP0_REGISTER_CMD_CURRENT:
		case CP0_REGISTER_CMD_BUSY:
		case CP0_REGISTER_CMD_PIPE_BUSY:
		case CP0_REGISTER_CMD_TMEM_BUSY:
			break;

		default:
			*rsp->cp0.cr[rd & 15] = val;
			break;
		}

		return MODE_CONTINUE;
	}
}

#ifdef PRSP_NATIVE
extern "C"
{
	void prsp_native_cp0_host(const PrspNativeHost *host)
	{
		nat_host = host;
		nat_rec = nat_sandbox = false;
		nat_undo.clear();
	}

	void prsp_native_record(int on)
	{
		nat_rec = on != 0;
		nat_hash = on != PRSP_RECORD_PLAIN;
	}

	void prsp_native_sandbox(int on)
	{
		if (!on && nat_sandbox)
		{
			for (size_t i = nat_undo.size(); i-- > 0;)
				memcpy(reinterpret_cast<uint8_t *>(RSP::rsp.RDRAM) + nat_undo[i].addr, nat_undo[i].old.data(), nat_undo[i].old.size());
			nat_undo.clear();
		}
		nat_sandbox = on != 0;
	}

	// Joey64 (arMLEt streaming, 2026-12-10): the sandbox off with its writes kept (the native run's commit when it already wrote RDRAM for good)
	void prsp_native_sandbox_commit(void)
	{
		nat_undo.clear();
		nat_sandbox = false;
	}
}
#endif
