#ifdef DEBUG_JIT
#include "debug_rsp.hpp"
#else
#include "rsp_jit.hpp"
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "m64p_plugin.h"
#include "m64p_types.h"
#include "rsp_1.1.h"
#include "prsp_rdp_defer.h"
#ifdef PRSP_NATIVE
#include "prsp_native.h"
#endif

#define RSP_PARALLEL_VERSION 0x0101
#define RSP_PLUGIN_API_VERSION 0x020000

namespace RSP
{
RSP_INFO rsp;
#ifdef DEBUG_JIT
RSP::CPU cpu;
#else
RSP::JIT::CPU cpu;
#endif
short MFC0_count[32];
int SP_STATUS_TIMEOUT;
unsigned DMA_poll_count; // the same DMA bringing nothing new, in a row (rsp/cp0.cpp)
bool yield_halt; // HALT was set by a poll yield (rsp/cp0.cpp), not by the task: see parallelRSPDoRspCycles
} // namespace RSP

extern "C"
{
	// HLE audio with LLE graphics (on by default; dev env N64_HLE_AUDIO=0 turns it off): audio tasks with a ucode the HLE plugin
	// knows run there, everything else on this RSP.
	void hleInitiateRSP(RSP_INFO Rsp_Info, unsigned int *CycleCount);
	int hleTryAudioTask(uint16_t *v31);
	extern m64p_rom_header ROM_HEADER; // the game's own header, zeroed when it closes (mupen64plus-core main/rom.c)
	void DebugMessage(int level, const char *message, ...);
	static bool hle_audio;

	// Gauntlet Legends (NGX, Japan NGD) keeps its audio tasks on this RSP: mixed by the HLE plugin its RDRAM differs from
	// cxd4's from the first task. Read when a game starts, so it never carries over to the next one. N64_HLE_AUDIO=1 or 0 wins.
	static bool game_keeps_lle_audio(void)
	{
		const unsigned char *code = (const unsigned char *)&ROM_HEADER + 0x3b;
		return memcmp(code, "NGX", 3) == 0 || memcmp(code, "NGD", 3) == 0;
	}

#ifdef PRSP_NATIVE
	// Joey64 switch N64_RSP_NATIVE=1 (with N64_RSP_BJIT=1; the app sets both on every GPU): beebono's arMLEt task-level native graphics path
	// (mupen64plus-rsp-armlet/src/joey64_armlet.c). Off, none of it runs and nothing below changes.
	extern int joey64_armlet_active;
	int joey64_armlet_pre_init(RSP_INFO *info);
	void joey64_armlet_post_init(void);
	unsigned int joey64_armlet_do_rsp_cycles(unsigned int cycles);
	void joey64_armlet_rom_closed(void);
	unsigned int prsp_jit_task(unsigned int cycles);
#endif

	// Joey64 (run-ahead): what this RSP keeps from one call to the next, outside the core's state (its registers,
	// vector unit and delay slot; the PC goes through SP_PC_REG). Kept with a run-ahead state so one can be taken
	// while a task is still running, and so the extra frames' register changes don't stay after the load.
	struct parallel_rsp_saved
	{
		uint32_t sr[33];
		RSP::CP2 cp2;
		uint32_t pc, has_delay_slot, branch_target;
	};
	size_t parallel_rsp_state_size(void)
	{
		return sizeof(parallel_rsp_saved);
	}
	void parallel_rsp_state_save(void *out)
	{
		auto &s = RSP::cpu.get_state();
		auto *o = static_cast<parallel_rsp_saved *>(out);
		memcpy(o->sr, s.sr, sizeof(o->sr));
		o->cp2 = s.cp2;
		o->pc = s.pc;
		o->has_delay_slot = s.has_delay_slot;
		o->branch_target = s.branch_target;
	}
	void parallel_rsp_state_load(const void *in)
	{
		auto &s = RSP::cpu.get_state();
		auto *i = static_cast<const parallel_rsp_saved *>(in);
		memcpy(s.sr, i->sr, sizeof(i->sr));
		s.cp2 = i->cp2;
		s.pc = i->pc;
		s.has_delay_slot = i->has_delay_slot;
		s.branch_target = i->branch_target;
	}

	// Hack entry point to use when loading savestates when we're tracing.
	void rsp_clear_registers()
	{
		memset(RSP::cpu.get_state().sr, 0, sizeof(uint32_t) * 32);
		memset(&RSP::cpu.get_state().cp2, 0, sizeof(RSP::cpu.get_state().cp2));
	}

#ifdef INTENSE_DEBUG
	// Need super-fast hash here.
	static uint64_t hash_imem(const uint8_t *data, size_t size)
	{
		uint64_t h = 0xcbf29ce484222325ull;
		size_t i;
		for (i = 0; i < size; i++)
			h = (h * 0x100000001b3ull) ^ data[i];
		return h;
	}

	void log_rsp_mem_parallel(void)
	{
		fprintf(stderr, "IMEM HASH: 0x%016llx\n", hash_imem(RSP::rsp.IMEM, 0x1000));
		fprintf(stderr, "DMEM HASH: 0x%016llx\n", hash_imem(RSP::rsp.DMEM, 0x1000));
	}
#endif

	extern "C" uint32_t joey64_rsp_instr; // rsp_core.c
	static unsigned int run_jit_task(unsigned int cycles);

	EXPORT unsigned int CALL parallelRSPDoRspCycles(unsigned int cycles)
	{
		/* Joey64 (2026-11-16): only HALT keeps the RSP from running, as on the hardware, where BROKE is just the flag a
		 * BREAK left. A task the CPU starts by clearing HALT alone (old libdragon's ugfx: SP_STATUS = 0x101, no
		 * CLR_BROKE) was skipped while the last task's BROKE stood, yet reported done: ZZ Gunner drew one frame and
		 * then waited forever for an RDP list that never came. The stale flag is cleared as the task starts, so the
		 * BROKE check after the run means this task's own BREAK. */
		joey64_rsp_instr = 0; // HLE audio below counts nothing: do_SP_Task keeps its fixed time; a HALT return too (audit 0.2.11)
		if (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT)
			return 0;
		*RSP::rsp.SP_STATUS_REG &= ~SP_STATUS_BROKE;

		// Only at a task's start: a task this RSP was already running continues here.
		if (hle_audio && (*RSP::rsp.SP_PC_REG & 0xfff) == 0 && hleTryAudioTask(RSP::cpu.get_state().cp2.regs[31].e))
			return cycles;

#ifdef PRSP_NATIVE
		// arMLEt: a graphics task it can run goes native; every other task comes back to prsp_jit_task() (the JIT,
		// below), with arMLEt's wrapping around it (validator capture, RDP coalescing when asked for).
		if (joey64_armlet_active)
			return joey64_armlet_do_rsp_cycles(cycles);
#endif
		return run_jit_task(cycles);
	}

#ifdef PRSP_NATIVE
	// The JIT's run of one call, for arMLEt (its parallelRSPDoRspCycles, prsp_bridge.h): no audio hook, no arMLEt.
	unsigned int prsp_jit_task(unsigned int cycles)
	{
		if (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT)
			return 0;
		*RSP::rsp.SP_STATUS_REG &= ~SP_STATUS_BROKE;
		return run_jit_task(cycles);
	}
#endif

	static unsigned int run_jit_task(unsigned int cycles)
	{
		// We don't know if Mupen from the outside invalidated our IMEM.
		RSP::cpu.invalidate_imem();

		// Run CPU until we either break or we need to fire an IRQ.
		RSP::cpu.get_state().pc = *RSP::rsp.SP_PC_REG & 0xfff;

#ifdef INTENSE_DEBUG
		fprintf(stderr, "RUN TASK: %u\n", RSP::cpu.get_state().pc);
		log_rsp_mem_parallel();
#endif

		for (auto &count : RSP::MFC0_count)
			count = 0;
		RSP::DMA_poll_count = 0;
		RSP::yield_halt = false;

		while (!(*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
		{
			auto mode = RSP::cpu.run();
			if (mode == RSP::MODE_CHECK_FLAGS && (*RSP::cpu.get_state().cp0.irq & 1))
				break;
		}

		PRSP_RDP_DEFER_FLUSH(PRSP_RDP_FLUSH_RUN_END);
		*RSP::rsp.SP_PC_REG = 0x04001000 | (RSP::cpu.get_state().pc & 0xffc);
		joey64_rsp_instr = RSP::cpu.get_state().joey_instr_count; // N64_RSP_TIME (Batch 13a): read by do_SP_Task
		RSP::cpu.get_state().joey_instr_count = 0;

		// From CXD4.
		if (*RSP::rsp.SP_STATUS_REG & SP_STATUS_BROKE)
			return cycles;
		else if (*RSP::cpu.get_state().cp0.irq & 1)
			RSP::rsp.CheckInterrupts();
		/* Joey64 (2026-11-16): only a HALT the task set itself ends it here (upstream be05ef71, "RSP hang when setting
		 * HALT but not BREAK"). The poll yields set HALT too, to leave the loop when the task waits on the CPU (SP_STATUS
		 * polled 16/0x7fff times, or the same DMA 256 times); since be05ef71 that return also caught them, so a task that
		 * waits on the CPU was dropped, never resumed: Pokemon Stadium's GB Tower froze when its Game Boy game started,
		 * and Thornmarked's RSP sat at pc 0x04c. A yield falls through to the HALT clear below as before be05ef71 (cxd4's
		 * rule), and the core resumes the task from its SP event (rsp_core.c rsp_interrupt_event). */
		else if ((*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT) && !RSP::yield_halt)
			return cycles;
		else if (*RSP::rsp.SP_SEMAPHORE_REG != 0) // Semaphore lock fixes.
		{
		}
		else
		{
			// Dev (GB Tower test, 2026-11-16): N64_RSP_POLL=<n> keeps n polls per slice instead of 16.
			static int poll = -1;
			if (poll < 0)
			{
				const char *e = getenv("N64_RSP_POLL");
				poll = e && atoi(e) > 0 ? atoi(e) : 16;
			}
			RSP::SP_STATUS_TIMEOUT = poll; // From now on, wait 16 times, not 0x7fff
		}

		// CPU restarts with the correct SIGs.
		*RSP::rsp.SP_STATUS_REG &= ~SP_STATUS_HALT;

		return cycles;
	}

	EXPORT m64p_error CALL parallelRSPPluginGetVersion(m64p_plugin_type *PluginType, int *PluginVersion,
	                                                   int *APIVersion, const char **PluginNamePtr, int *Capabilities)
	{
		/* set version info */
		if (PluginType != NULL)
			*PluginType = M64PLUGIN_RSP;

		if (PluginVersion != NULL)
			*PluginVersion = RSP_PARALLEL_VERSION;

		if (APIVersion != NULL)
			*APIVersion = RSP_PLUGIN_API_VERSION;

		if (Capabilities != NULL)
			*Capabilities = 0;

		return M64ERR_SUCCESS;
	}

	EXPORT void CALL parallelRSPRomClosed(void)
	{
#ifdef PRSP_NATIVE
		if (joey64_armlet_active)
			joey64_armlet_rom_closed(); // (stops and joins arMLEt's validator thread)
#endif
		*RSP::rsp.SP_PC_REG = 0x00000000;
	}

	EXPORT void CALL parallelRSPInitiateRSP(RSP_INFO Rsp_Info, unsigned int *CycleCount)
	{
		if (CycleCount)
			*CycleCount = 0;

		if (Rsp_Info.DMEM == Rsp_Info.IMEM) /* usually dummy RSP data for testing */
			return; /* DMA is not executed just because plugin initiates. */

#ifdef PRSP_NATIVE
		// arMLEt (N64_RSP_NATIVE=1): reads its settings; with RDP coalescing asked for it puts its callback in ProcessRdpList.
		joey64_armlet_pre_init(&Rsp_Info);
#endif
		RSP::rsp = Rsp_Info;
		const char *env = getenv("N64_HLE_AUDIO");
		const bool lle_game = game_keeps_lle_audio();
		hle_audio = env && *env ? *env != '0' : !lle_game;
		if (lle_game || !hle_audio)
			DebugMessage(M64MSG_INFO, "parallel-RSP: %s audio%s", hle_audio ? "HLE" : "LLE", lle_game ? " (Gauntlet Legends)" : "");
		if (hle_audio)
			hleInitiateRSP(Rsp_Info, nullptr);
		*RSP::rsp.SP_PC_REG = 0x04001000 & 0x00000FFF; /* task init bug on Mupen64 */

		auto **cr = RSP::cpu.get_state().cp0.cr;
		cr[0x0] = RSP::rsp.SP_MEM_ADDR_REG;
		cr[0x1] = RSP::rsp.SP_DRAM_ADDR_REG;
		cr[0x2] = RSP::rsp.SP_RD_LEN_REG;
		cr[0x3] = RSP::rsp.SP_WR_LEN_REG;
		cr[0x4] = RSP::rsp.SP_STATUS_REG;
		cr[0x5] = RSP::rsp.SP_DMA_FULL_REG;
		cr[0x6] = RSP::rsp.SP_DMA_BUSY_REG;
		cr[0x7] = RSP::rsp.SP_SEMAPHORE_REG;
		cr[0x8] = RSP::rsp.DPC_START_REG;
		cr[0x9] = RSP::rsp.DPC_END_REG;
		cr[0xA] = RSP::rsp.DPC_CURRENT_REG;
		cr[0xB] = RSP::rsp.DPC_STATUS_REG;
		cr[0xC] = RSP::rsp.DPC_CLOCK_REG;
		cr[0xD] = RSP::rsp.DPC_BUFBUSY_REG;
		cr[0xE] = RSP::rsp.DPC_PIPEBUSY_REG;
		cr[0xF] = RSP::rsp.DPC_TMEM_REG;

		*cr[RSP::CP0_REGISTER_SP_STATUS] = SP_STATUS_HALT;
		RSP::cpu.get_state().cp0.irq = RSP::rsp.MI_INTR_REG;

		// From CXD4.
		RSP::SP_STATUS_TIMEOUT = 0x7fff;

		RSP::cpu.set_dmem(reinterpret_cast<uint32_t *>(Rsp_Info.DMEM));
		RSP::cpu.set_imem(reinterpret_cast<uint32_t *>(Rsp_Info.IMEM));
		RSP::cpu.set_rdram(reinterpret_cast<uint32_t *>(Rsp_Info.RDRAM));
#ifndef DEBUG_JIT
		// Joey64 dev switch N64_RSP_BJIT=1: beebono's aarch64 JIT work (rsp_jit.cpp), read here rather than at load.
		RSP::cpu.update_bjit_from_env();
#endif
#ifdef PRSP_NATIVE
		if (joey64_armlet_active)
			joey64_armlet_post_init(); // (after the CPU state: the native hook needs it)
#endif
	}
}

#ifdef PRSP_NATIVE
// ---- native-routine hook (prsp_native.h), from beebono's parallel-rsp fork (m64p-aarch64 3d0dc10) for arMLEt ----
extern "C" int joey64_rsp_dma_yield; // rsp_core.c: the last yield was a DMA poll
extern "C"
{
	int RSP_MTC0(RSP::CPUState *rsp, unsigned rd, unsigned rt);
	int RSP_MFC0(RSP::CPUState *rsp, unsigned rt, unsigned rd);
	void prsp_native_cp0_host(const PrspNativeHost *host);

	void prsp_native_install(const PrspNativeHost *host)
	{
		prsp_native_cp0_host(host);
		RSP::cpu.native_install(host);
	}

	void prsp_native_set_pcs(const uint16_t *entries, unsigned n_entries, const uint16_t *splits, unsigned n_splits)
	{
		RSP::cpu.native_set_pcs(entries, n_entries, splits, n_splits);
	}

	void prsp_native_view(PrspNativeView *v)
	{
		RSP::CPUState &s = RSP::cpu.get_state();
		v->sr = s.sr;
		v->vr = reinterpret_cast<uint16_t(*)[8]>(&s.cp2.regs[0]);
		v->acc = s.cp2.acc.e;
		v->flags = reinterpret_cast<uint16_t(*)[16]>(&s.cp2.flags[0]);
		v->div_out = &s.cp2.div_out;
		v->div_in = &s.cp2.div_in;
		v->dp_flag = &s.cp2.dp_flag;
		v->dmem = s.dmem;
		v->imem = s.imem;
		v->rdram = s.rdram;
		for (int i = 0; i < 16; i++)
			v->cr[i] = s.cp0.cr[i];
		v->irq = s.cp0.irq;
		v->mfc0_count = RSP::MFC0_count;
		v->pc = &s.pc;
		v->has_delay_slot = &s.has_delay_slot;
		v->branch_target = &s.branch_target;
		v->dirty_blocks = &s.dirty_blocks;
	}

	void prsp_native_save(PrspNativeSnap *o)
	{
		RSP::CPUState &s = RSP::cpu.get_state();
		o->magic = PRSP_NATIVE_SNAP_MAGIC;
		o->size = sizeof(*o);
		o->pc = s.pc;
		o->has_delay_slot = s.has_delay_slot;
		o->branch_target = s.branch_target;
		o->irq = *s.cp0.irq;
		o->dirty_blocks = s.dirty_blocks;
		o->sp_status_timeout = RSP::SP_STATUS_TIMEOUT;
		memcpy(o->mfc0_count, RSP::MFC0_count, sizeof(o->mfc0_count));
		for (int i = 0; i < 16; i++)
			o->cr[i] = *s.cp0.cr[i];
		memcpy(o->sr, s.sr, sizeof(o->sr));
		for (int i = 0; i < 32; i++)
			memcpy(o->vr[i], s.cp2.regs[i].e, 16);
		for (int i = 0; i < 3; i++)
			memcpy(o->flags[i], s.cp2.flags[i].e, 32);
		memcpy(o->acc, s.cp2.acc.e, 48);
		o->div_out = s.cp2.div_out;
		o->div_in = s.cp2.div_in;
		o->dp_flag = s.cp2.dp_flag;
		o->pad_[0] = o->pad_[1] = o->pad_[2] = 0;
		memcpy(o->dmem, s.dmem, 4096);
		memcpy(o->imem, s.imem, 4096);
	}

	void prsp_native_load(const PrspNativeSnap *o)
	{
		RSP::CPUState &s = RSP::cpu.get_state();
		s.pc = o->pc;
		s.has_delay_slot = o->has_delay_slot;
		s.branch_target = o->branch_target;
		*s.cp0.irq = o->irq;
		s.dirty_blocks = o->dirty_blocks;
		RSP::SP_STATUS_TIMEOUT = o->sp_status_timeout;
		memcpy(RSP::MFC0_count, o->mfc0_count, sizeof(o->mfc0_count));
		for (int i = 0; i < 16; i++)
			*s.cp0.cr[i] = o->cr[i];
		memcpy(s.sr, o->sr, sizeof(o->sr));
		for (int i = 0; i < 32; i++)
			memcpy(s.cp2.regs[i].e, o->vr[i], 16);
		for (int i = 0; i < 3; i++)
			memcpy(s.cp2.flags[i].e, o->flags[i], 32);
		memcpy(s.cp2.acc.e, o->acc, 48);
		s.cp2.div_out = o->div_out;
		s.cp2.div_in = o->div_in;
		s.cp2.dp_flag = o->dp_flag;
		memcpy(s.dmem, o->dmem, 4096);
		memcpy(s.imem, o->imem, 4096);
	}

	void prsp_native_resync(void)
	{
		RSP::cpu.native_resync();
	}

	int prsp_native_oracle(unsigned entry_pc, unsigned stop_pc)
	{
		return RSP::cpu.native_oracle(entry_pc, stop_pc);
	}

	int prsp_native_mtc0(unsigned rd, uint32_t value)
	{
		RSP::CPUState &s = RSP::cpu.get_state();
		const uint32_t keep = s.sr[32];
		s.sr[32] = value;
		const int mode = RSP_MTC0(&s, rd, 32);
		s.sr[32] = keep;
		return mode;
	}

	uint32_t prsp_native_mfc0(unsigned rd, unsigned rt, int *mode)
	{
		RSP::CPUState &s = RSP::cpu.get_state();
		const int m = RSP_MFC0(&s, rt, rd);
		if (mode)
			*mode = m;
		return *s.cp0.cr[rd & 15];
	}

	// The fork's PRSP_POLL_IDLE policy is not in Joey64's core (Joey64 has its own poll yields, see run_jit_task): the limit is 0, so
	// arMLEt never offers a call that continues a task and never sees a cut. What a native run can change of Joey64's bookkeeping is
	// reset at its start and put back with the tracker state when the run is undone.
	void prsp_poll_task_begin(unsigned pc)
	{
		(void)pc;
		RSP::DMA_poll_count = 0;
		RSP::yield_halt = false;
	}

	int prsp_poll_idle_limit(void)
	{
		return 0;
	}

	int prsp_poll_idle_cut(void)
	{
		return 0;
	}

	int prsp_poll_yielded(void)
	{
		return RSP::yield_halt;
	}

	void prsp_poll_save(PrspPollState *s)
	{
		memset(s, 0, sizeof(*s));
		s->dma_poll_count = RSP::DMA_poll_count;
		s->yield_halt = RSP::yield_halt;
		s->dma_yield = joey64_rsp_dma_yield;
	}

	void prsp_poll_load(const PrspPollState *s)
	{
		RSP::DMA_poll_count = s->dma_poll_count;
		RSP::yield_halt = s->yield_halt != 0;
		joey64_rsp_dma_yield = s->dma_yield;
	}

	void prsp_poll_idle_mark(const uint32_t *sr)
	{
		(void)sr;
	}
}
#endif
