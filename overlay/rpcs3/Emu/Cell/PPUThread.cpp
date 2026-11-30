#include "stdafx.h"
#include "Utilities/ppu_patch.h"
#include "Utilities/JIT.h"
#include "Utilities/StrUtil.h"
#include "util/serialization.hpp"
#include "Crypto/sha1.h"
#include "Crypto/unself.h"
#include "Loader/ELF.h"
#include "Loader/mself.hpp"
#include "Emu/localized_string.h"
#include "Emu/perf_meter.hpp"
#include "Emu/Memory/vm_reservation.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/Memory/vm_snapshot.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"
#include "Emu/VFS.h"
#include "Emu/system_progress.hpp"
#include "Emu/system_utils.hpp"
#include "Emu/System.h"
#include "PPUThread.h"
#include "PPUInterpreter.h"
#include "PPUAnalyser.h"
#include "PPUModule.h"
#include "PPUDisAsm.h"
#include "Common.h"
#include "SPURecompiler.h"
#include "timers.hpp"
#include "lv2/sys_sync.h"
#include "lv2/sys_prx.h"
#include "lv2/sys_overlay.h"
#include "lv2/sys_process.h"
#include "lv2/sys_spu.h"

#ifdef LLVM_AVAILABLE
#include <llvm-c/Core.h>
#ifdef _MSC_VER
#pragma warning(push, 0)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#endif
#include <llvm/IR/Verifier.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

#include "PPUTranslator.h"
#endif

#include <atomic>
#include <cfenv>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <optional>
#include <charconv>

#include "util/asm.hpp"
#include "util/vm.hpp"
#include "util/v128.hpp"
#include "util/simd.hpp"
#include "util/sysinfo.hpp"
#include "util/fnv_hash.hpp"
#include "util/cctype.hpp"

#include "Utilities/sema.h"

#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

extern atomic_t<u64> g_watchdog_hold_ctr;

namespace vm
{
	bool range_touches_executable_mapping(u32 addr, u32 size, const writer_lock&);
}

// Should be of the same type
using spu_rdata_t = decltype(ppu_thread::rdata);

extern void mov_rdata(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern void mov_rdata_nt(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern bool cmp_rdata(const spu_rdata_t& _lhs, const spu_rdata_t& _rhs);

// Verify AVX availability for TSX transactions
static const bool s_tsx_avx = utils::has_avx();

template <>
void fmt_class_string<ppu_join_status>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](ppu_join_status js)
	{
		switch (js)
		{
		case ppu_join_status::joinable: return "none";
		case ppu_join_status::detached: return "detached";
		case ppu_join_status::zombie: return "zombie";
		case ppu_join_status::exited: return "exited";
		case ppu_join_status::max: break;
		}

		return unknown;
	});
}

template <>
void fmt_class_string<ppu_thread_status>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](ppu_thread_status s)
	{
		switch (s)
		{
		case PPU_THREAD_STATUS_IDLE: return "IDLE";
		case PPU_THREAD_STATUS_RUNNABLE: return "RUN";
		case PPU_THREAD_STATUS_ONPROC: return "ONPROC";
		case PPU_THREAD_STATUS_SLEEP: return "SLEEP";
		case PPU_THREAD_STATUS_STOP: return "STOP";
		case PPU_THREAD_STATUS_ZOMBIE: return "Zombie";
		case PPU_THREAD_STATUS_DELETED: return "Deleted";
		case PPU_THREAD_STATUS_UNKNOWN: break;
		}

		return unknown;
	});
}

template <>
void fmt_class_string<typename ppu_thread::call_history_t>::format(std::string& out, u64 arg)
{
	const auto& history = get_object(arg);

	PPUDisAsm dis_asm(cpu_disasm_mode::normal, vm::g_sudo_addr);

	for (u64 count = 0, idx = history.index - 1; idx != umax && count < history.data.size(); count++, idx--)
	{
		const u32 pc = history.data[idx % history.data.size()];
		dis_asm.disasm(pc);
		fmt::append(out, "\n(%u) 0x%08x: %s", count, pc, dis_asm.last_opcode);
	}
}

template <>
void fmt_class_string<typename ppu_thread::syscall_history_t>::format(std::string& out, u64 arg)
{
	const auto& history = get_object(arg);

	for (u64 count = 0, idx = history.index - 1; idx != umax && count < history.data.size(); count++, idx--)
	{
		const auto& entry = history.data[idx % history.data.size()];
		fmt::append(out, "\n(%u) 0x%08x: %s, 0x%x, r3=0x%x, r4=0x%x, r5=0x%x, r6=0x%x", count, entry.cia, entry.func_name, entry.error, entry.args[0], entry.args[1], entry.args[2], entry.args[3]);
	}
}

extern const ppu_decoder<ppu_itype> g_ppu_itype{};
extern const ppu_decoder<ppu_iname> g_ppu_iname{};

template <>
bool serialize<ppu_thread::cr_bits>(utils::serial& ar, typename ppu_thread::cr_bits& o)
{
	if (ar.is_writing())
	{
		ar(o.pack());
	}
	else
	{
		o.unpack(ar.pop<u32>());
	}

	return true;
}

extern void ppu_initialize();
extern void ppu_finalize(const ppu_module<lv2_obj>& info, bool force_mem_release = false);
extern bool ppu_initialize(const ppu_module<lv2_obj>& info, bool check_only = false, u64 file_size = 0);
struct ppu_private_compile_image;
struct ppu_live_refresh;
std::shared_ptr<const ppu_private_compile_image> ppu_analyse_private_image(const ppu_module<lv2_obj>& source, u32 entry, u32 code_end,
	u32 lib_toc = 0, const std::vector<u32>& exports = {});
static bool ppu_initialize_image(const ppu_module<lv2_obj>& source, bool check_only, u64 file_size, bool loader_private, const ppu_private_compile_image* analysed_image = nullptr, ppu_live_refresh* refresh = nullptr);
static bool ppu_initialize2(class jit_compiler& jit, const ppu_module<lv2_obj>& module_part, const std::string& cache_path, const std::string& obj_name, bool recoverable);
extern bool ppu_load_exec(const ppu_exec_object&, bool virtual_load, const std::string&, utils::serial* = nullptr);
extern std::pair<shared_ptr<lv2_overlay>, CellError> ppu_load_overlay(const ppu_exec_object&, bool virtual_load, const std::string& path, s64 file_offset, utils::serial* = nullptr);
extern void ppu_unload_prx(const lv2_prx&);
extern shared_ptr<lv2_prx> ppu_load_prx(const ppu_prx_object&, bool virtual_load, const std::string&, s64 file_offset, utils::serial* = nullptr);
extern shared_ptr<lv2_prx> ppu_load_prx(const ppu_prx_object&, bool virtual_load, const std::string&, s64 file_offset,
	utils::serial*, std::shared_ptr<const ppu_private_compile_image>*);
extern void ppu_execute_syscall(ppu_thread& ppu, u64 code);
static void ppu_break(ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*);

extern void do_cell_atomic_128_store(u32 addr, const void* to_write, bool lock_rsx = true);

template <bool leased>
static void emit_ppu_gateway(native_asm& c, native_args& args)
{
	// Gateway for PPU, converts from native to GHC calling convention, also saves RSP value for escape
	using namespace asmjit;

#if defined(ARCH_X64)
#ifdef _WIN32
	c.push(x86::r15);
	c.push(x86::r14);
	c.push(x86::r13);
	c.push(x86::r12);
	c.push(x86::rsi);
	c.push(x86::rdi);
	c.push(x86::rbp);
	c.push(x86::rbx);
	c.sub(x86::rsp, 0xc8);
	c.movaps(x86::oword_ptr(x86::rsp, 0xb0), x86::xmm15);
	c.movaps(x86::oword_ptr(x86::rsp, 0xa0), x86::xmm14);
	c.movaps(x86::oword_ptr(x86::rsp, 0x90), x86::xmm13);
	c.movaps(x86::oword_ptr(x86::rsp, 0x80), x86::xmm12);
	c.movaps(x86::oword_ptr(x86::rsp, 0x70), x86::xmm11);
	c.movaps(x86::oword_ptr(x86::rsp, 0x60), x86::xmm10);
	c.movaps(x86::oword_ptr(x86::rsp, 0x50), x86::xmm9);
	c.movaps(x86::oword_ptr(x86::rsp, 0x40), x86::xmm8);
	c.movaps(x86::oword_ptr(x86::rsp, 0x30), x86::xmm7);
	c.movaps(x86::oword_ptr(x86::rsp, 0x20), x86::xmm6);
#else
	c.push(x86::rbp);
	c.push(x86::r15);
	c.push(x86::r14);
	c.push(x86::r13);
	c.push(x86::r12);
	c.push(x86::rbx);
	c.push(x86::rax);
#endif

	// Save native stack pointer for longjmp emulation
	c.mov(x86::qword_ptr(args[0], ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs)), x86::rsp);

	// Initialize args
	c.movabs(x86::r13, reinterpret_cast<u64>(&vm::g_exec_addr));
	c.mov(x86::r13, x86::qword_ptr(x86::r13));
	c.mov(x86::rbp, args[0]);
	if constexpr (leased)
	{
		c.mov(x86::rax, args[1]);
		c.mov(x86::r12d, args[2].r32());
	}
	else
	{
		c.mov(x86::edx, x86::dword_ptr(x86::rbp, ::offset32(&ppu_thread::cia))); // Load PC
		c.mov(x86::rax, x86::qword_ptr(x86::r13, x86::rdx, 1, 0)); // Load call target
		c.movabs(x86::r12, vm::g_exec_addr_seg_offset);
		c.add(x86::r12, x86::r13);
		c.shr(x86::edx, 1);
		c.mov(x86::edx, x86::word_ptr(x86::r12, x86::edx)); // Load relocation base
		c.shl(x86::edx, 13);
		c.mov(x86::r12d, x86::edx); // Set relocation base
	}

	c.movabs(x86::rbx, reinterpret_cast<u64>(&vm::g_base_addr));
	c.mov(x86::rbx, x86::qword_ptr(x86::rbx));
	c.mov(x86::r14, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 0))); // Load some registers
	c.mov(x86::rsi, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 1)));
	c.mov(x86::rdi, x86::qword_ptr(x86::rbp, ::offset32(&ppu_thread::gpr, 2)));

	if (utils::has_avx())
	{
		c.vzeroupper();
	}

	c.call(x86::rax);

	if (utils::has_avx())
	{
		c.vzeroupper();
	}

#ifdef _WIN32
	c.movaps(x86::xmm6, x86::oword_ptr(x86::rsp, 0x20));
	c.movaps(x86::xmm7, x86::oword_ptr(x86::rsp, 0x30));
	c.movaps(x86::xmm8, x86::oword_ptr(x86::rsp, 0x40));
	c.movaps(x86::xmm9, x86::oword_ptr(x86::rsp, 0x50));
	c.movaps(x86::xmm10, x86::oword_ptr(x86::rsp, 0x60));
	c.movaps(x86::xmm11, x86::oword_ptr(x86::rsp, 0x70));
	c.movaps(x86::xmm12, x86::oword_ptr(x86::rsp, 0x80));
	c.movaps(x86::xmm13, x86::oword_ptr(x86::rsp, 0x90));
	c.movaps(x86::xmm14, x86::oword_ptr(x86::rsp, 0xa0));
	c.movaps(x86::xmm15, x86::oword_ptr(x86::rsp, 0xb0));
	c.add(x86::rsp, 0xc8);
	c.pop(x86::rbx);
	c.pop(x86::rbp);
	c.pop(x86::rdi);
	c.pop(x86::rsi);
	c.pop(x86::r12);
	c.pop(x86::r13);
	c.pop(x86::r14);
	c.pop(x86::r15);
#else
	c.add(x86::rsp, +8);
	c.pop(x86::rbx);
	c.pop(x86::r12);
	c.pop(x86::r13);
	c.pop(x86::r14);
	c.pop(x86::r15);
	c.pop(x86::rbp);
#endif

	c.ret();
#else
	// See https://github.com/ghc/ghc/blob/master/rts/include/stg/MachRegs.h
	// for GHC calling convention definitions on Aarch64
	// and https://developer.arm.com/documentation/den0024/a/The-ABI-for-ARM-64-bit-Architecture/Register-use-in-the-AArch64-Procedure-Call-Standard/Parameters-in-general-purpose-registers
	// for AArch64 calling convention

	// PPU function argument layout:
	// x19 = m_exec
	// x20 = m_thread,
	// x21 = seg0
	// x22 = m_base
	// x23 - x25 = gpr[0] - gpr[3]

	// Push callee saved registers to the hv context
	// Assume our LLVM compiled code is unsafe and can clobber our stack. GHC on aarch64 treats stack as scratch.
	// We also want to store the register context at a fixed place so we can read the hypervisor state from any lcoation.
	// We need to save x18-x30 = 13 x 8B each + 8 bytes for 16B alignment = 112B

	// Pre-context save
	// Layout:
	// pc, sp
	// x18, x19...x30
	// NOTE: Do not touch x19..x30 before saving the registers!
	const u64 hv_register_array_offset = ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
	Label hv_ctx_pc = c.newLabel(); // Used to hold the far jump return address

	// Sanity
	ensure(hv_register_array_offset < 4096); // Imm10

	c.mov(a64::x15, args[0]);
	c.add(a64::x14, a64::x15, Imm(hv_register_array_offset));  // Per-thread context save

	c.adr(a64::x15, hv_ctx_pc); // x15 = pc
	c.mov(a64::x13, a64::sp);   // x16 = sp

	c.stp(a64::x15, a64::x13, arm::Mem(a64::x14));
	c.stp(a64::x18, a64::x19, arm::Mem(a64::x14, 16));
	c.stp(a64::x20, a64::x21, arm::Mem(a64::x14, 32));
	c.stp(a64::x22, a64::x23, arm::Mem(a64::x14, 48));
	c.stp(a64::x24, a64::x25, arm::Mem(a64::x14, 64));
	c.stp(a64::x26, a64::x27, arm::Mem(a64::x14, 80));
	c.stp(a64::x28, a64::x29, arm::Mem(a64::x14, 96));
	c.str(a64::x30, arm::Mem(a64::x14, 112));

	// Load REG_Base - use absolute jump target to bypass rel jmp range limits
	c.mov(a64::x19, Imm(reinterpret_cast<u64>(&vm::g_exec_addr)));
	c.ldr(a64::x19, arm::Mem(a64::x19));
	// Load PPUThread struct base -> REG_Sp
	const arm::GpX ppu_t_base = a64::x20;
	c.mov(ppu_t_base, args[0]);
	const arm::GpX call_target = a64::x13;
	const arm::GpX reg_hp = a64::x21;
	if constexpr (leased)
	{
		c.mov(call_target, args[1]);
		c.mov(reg_hp.w(), args[2].w());
	}
	else
	{
		const arm::GpX pc = a64::x15;
		const arm::GpX cia_addr_reg = a64::x11;
		c.mov(cia_addr_reg, Imm(static_cast<u64>(::offset32(&ppu_thread::cia))));
		c.ldr(pc.w(), arm::Mem(ppu_t_base, cia_addr_reg));
		c.add(pc, pc, pc);
		c.ldr(call_target, arm::Mem(a64::x19, pc));
		c.mov(reg_hp, Imm(vm::g_exec_addr_seg_offset));
		c.add(reg_hp, reg_hp, pc, arm::Shift(arm::ShiftOp::kLSR, 2));
		c.ldrh(reg_hp.w(), arm::Mem(a64::x19, reg_hp));
		c.lsl(reg_hp.w(), reg_hp.w(), 13);
	}

	// Load registers
	c.mov(a64::x22, Imm(reinterpret_cast<u64>(&vm::g_base_addr)));
	c.ldr(a64::x22, arm::Mem(a64::x22));

	const arm::GpX gpr_addr_reg = a64::x9;
	c.mov(gpr_addr_reg, Imm(static_cast<u64>(::offset32(&ppu_thread::gpr))));
	c.add(gpr_addr_reg, gpr_addr_reg, ppu_t_base);
	c.ldr(a64::x23, arm::Mem(gpr_addr_reg));
	c.ldr(a64::x24, arm::Mem(gpr_addr_reg, 8));
	c.ldr(a64::x25, arm::Mem(gpr_addr_reg, 16));

	// Thread context save. This is needed for PPU because different functions can switch between x19 and x20 for the base register.
	// We need a different solution to ensure that no matter which version, we get the right vaue on far return.
	c.mov(a64::x26, ppu_t_base);

	// Save thread pointer to stack. SP is the only register preserved across GHC calls.
	c.sub(a64::sp, a64::sp, Imm(16));
	c.str(a64::x20, arm::Mem(a64::sp));

	// GHC scratchpad mem. If managed correctly (i.e no returns ever), GHC functions should never require a stack frame.
	// We allocate a slab to use for all functions as they tail-call into each other.
	c.sub(a64::sp, a64::sp, Imm(8192));

	// Execute LLE call
	c.blr(call_target);

	// Return address after far jump. Reset sp and start unwinding...
	c.bind(hv_ctx_pc);

	// Clear scratchpad allocation
	c.add(a64::sp, a64::sp, Imm(8192));

	c.ldr(a64::x20, arm::Mem(a64::sp));
	c.add(a64::sp, a64::sp, Imm(16));

	// We either got here through normal "ret" which keeps our x20 intact, or we jumped here and the escape reset our x20 reg
	// Either way, x26 contains our thread base and we forcefully reset the stack pointer
	c.add(a64::x14, a64::x20, Imm(hv_register_array_offset));  // Per-thread context save

	c.ldr(a64::x15, arm::Mem(a64::x14, 8));
	c.ldp(a64::x18, a64::x19, arm::Mem(a64::x14, 16));
	c.ldp(a64::x20, a64::x21, arm::Mem(a64::x14, 32));
	c.ldp(a64::x22, a64::x23, arm::Mem(a64::x14, 48));
	c.ldp(a64::x24, a64::x25, arm::Mem(a64::x14, 64));
	c.ldp(a64::x26, a64::x27, arm::Mem(a64::x14, 80));
	c.ldp(a64::x28, a64::x29, arm::Mem(a64::x14, 96));
	c.ldr(a64::x30, arm::Mem(a64::x14, 112));

	// Return
	c.mov(a64::sp, a64::x15);
	c.ret(a64::x30);
#endif
}

const auto ppu_gateway = build_function_asm<void(*)(ppu_thread*)>("ppu_gateway", emit_ppu_gateway<false>);

#ifdef LLVM_AVAILABLE
static void ppu_gateway_leased(ppu_thread* thread, u64 target, u32 seg0)
{
	static const auto gateway = build_function_asm<void(*)(ppu_thread*, u64, u32)>("ppu_gateway_leased", emit_ppu_gateway<true>);
	gateway(thread, target, seg0);
}
#endif

const extern auto ppu_escape = build_function_asm<void(*)(ppu_thread*)>("ppu_escape", [](native_asm& c, auto& args)
{
	using namespace asmjit;

#if defined(ARCH_X64)
	// Restore native stack pointer (longjmp emulation)
	c.mov(x86::rsp, x86::qword_ptr(args[0], ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs)));

	// Return to the return location
	c.sub(x86::rsp, 8);
	c.ret();
#else
	// We really shouldn't be using this, but an implementation shoudln't hurt
	// Far jump return. Only clobbers x30.
	const arm::GpX ppu_t_base = a64::x20;
	const u64 hv_register_array_offset = ::offset32(&ppu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
	c.mov(ppu_t_base, args[0]);
	c.mov(a64::x30, Imm(hv_register_array_offset));
	c.ldr(a64::x30, arm::Mem(ppu_t_base, a64::x30));
	c.ret(a64::x30);
#endif
});

void ppu_recompiler_fallback(ppu_thread& ppu);

#if defined(ARCH_X64)
const auto ppu_recompiler_fallback_ghc = build_function_asm<void(*)(ppu_thread& ppu)>("", [](native_asm& c, auto& args)
{
	using namespace asmjit;

	c.mov(args[0], x86::rbp);
	c.jmp(ppu_recompiler_fallback);
});
#elif defined(ARCH_ARM64)
const auto ppu_recompiler_fallback_ghc = build_function_asm<void(*)(ppu_thread& ppu)>("", [](native_asm& c, auto& args)
{
	using namespace asmjit;

	Label fallback_fn = c.newLabel();
	Label escape_fn = c.newLabel();

	// This is called as GHC so the first arg is in x20.
	// Fix up the arg registers and call the real function.
	c.mov(args[0], a64::x20);
	c.ldr(a64::x13, arm::ptr(fallback_fn));
	c.blr(a64::x13);

	// There is no call-stack to return to in arm64 GHC. Escape to host.
	c.mov(a64::x0, a64::x20);
	c.ldr(a64::x13, arm::ptr(escape_fn));
	c.br(a64::x13);

	c.bind(fallback_fn);
	c.embedUInt64(reinterpret_cast<u64>(ppu_recompiler_fallback));
	c.bind(escape_fn);
	c.embedUInt64(reinterpret_cast<u64>(ppu_escape));
});
#endif

// Get pointer to executable cache
static inline u8* ppu_ptr(u32 addr)
{
	return vm::g_exec_addr + u64{addr} * 2;
}

static inline u8* ppu_seg_ptr(u32 addr)
{
	return vm::g_exec_addr + vm::g_exec_addr_seg_offset + (addr >> 1);
}

static inline ppu_intrp_func_t ppu_read(u32 addr)
{
	return read_from_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr));
}

static bool ppu_coherent_requested()
{
	// The launcher sets this before boot. Dispatcher slots are initialized once
	// for the selected policy, so it must stay fixed for the process lifetime.
	static const bool enabled = []()
	{
		const char* value = std::getenv("RPCS3_PPU_COHERENT");
		return value && value[0] == '1' && value[1] == '\0';
	}();
	return enabled;
}

bool ppu_llvm_opcode_guard_enabled()
{
	static const bool enabled = []()
	{
		const char* value = std::getenv("RPCS3_PPU_LLVM_GUARD");
		return value && value[0] == '1' && value[1] == '\0';
	}();
	return enabled;
}

#ifdef LLVM_AVAILABLE
static void ppu_try_live_refresh(ppu_thread& ppu);

struct ppu_guarded_dispatch_entry
{
	u64 target = 0;
	u32 seg0 = 0;
	std::shared_ptr<const void> owner;
};

struct ppu_live_recipe;

class ppu_guarded_dispatch_table
{
	struct range
	{
		u32 first;
		u64 end;

		bool overlaps(u32 begin, u64 finish) const noexcept
		{
			return first < finish && end > begin;
		}
	};

	struct publication
	{
		range code;
		std::vector<range> dependencies;
		std::shared_ptr<const ppu_live_recipe> recipe;
		std::chrono::steady_clock::time_point retry_after{};
		bool cancelled = false;

		bool overlaps(u32 first, u64 end) const noexcept
		{
			return std::any_of(dependencies.begin(), dependencies.end(), [&](const auto& dependency)
			{
				return dependency.overlaps(first, end);
			});
		}
	};

public:
	using batch = std::map<u32, ppu_guarded_dispatch_entry>;
	using ticket = std::shared_ptr<publication>;

	ppu_guarded_dispatch_entry acquire(u32 pc)
	{
		std::shared_lock lock(m_mutex);
		const auto found = m_entries.find(pc);
		return found == m_entries.end() ? ppu_guarded_dispatch_entry{} : found->second;
	}

	ticket prepare(u32 first, u32 size)
	{
		struct segment { u32 addr, size; };
		return prepare(first, size, std::vector<segment>{});
	}

	template<typename Segments>
	ticket prepare(u32 first, u32 size, const Segments& segments, std::shared_ptr<const ppu_live_recipe> recipe = {})
	{
		const auto end = u64{first} + size;
		if (!size || (first | size) % 4 || end > 0x1'0000'0000ull)
			return {};

		auto request = std::make_shared<publication>();
		request->code = {first, end};
		request->recipe = std::move(recipe);
		request->dependencies.push_back(request->code);
		for (const auto& segment : segments)
		{
			if (!segment.size || (segment.addr == first && segment.size == size))
				continue;
			const auto segment_end = u64{segment.addr} + segment.size;
			if (segment_end > 0x1'0000'0000ull)
				return {};
			request->dependencies.push_back({segment.addr, segment_end});
		}
		std::unique_lock lock(m_mutex);
		std::erase_if(m_pending, [](const auto& pending) { return pending.expired(); });
		m_pending.push_back(request);
		return request;
	}

	bool publish(const ticket& request, batch next)
	{
		return publish_checked(request, std::move(next), [] { return true; });
	}

	template<typename Validate>
	bool publish_checked(const ticket& request, batch next, Validate&& validate, bool fenced = false)
	{
		if (!request)
			return false;

		for (const auto& [pc, entry] : next)
		{
			if (pc % 4 || pc < request->code.first || pc >= request->code.end || !entry.target || !entry.owner)
				return false;
		}

		batch retired;
		std::unique_lock lock(m_mutex, std::defer_lock);
		if (fenced)
		{
			// The caller has parked the guest. Do not wait for another publisher
			// or allocate, and leave its generation alone if it got here first.
			if (!lock.try_lock() || m_live.size() == m_live.capacity() ||
				std::ranges::any_of(m_live, [&](const auto& entry)
				{
					return entry->overlaps(request->code.first, request->code.end);
				}))
				return false;
		}
		else
		{
			lock.lock();
		}
		// Recheck the loader's input while its publication ticket cannot change.
		// A caller with a mutable capture must already hold its writer fence.
		if (request->cancelled || !validate())
			return false;

		if (!fenced)
			m_live.reserve(m_live.size() + 1);
		detach(request->code.first, request->code.end, retired, request.get());
		if (!next.empty())
			m_live.push_back(request);
		m_entries.merge(next);
		return true;
	}

	bool invalidate(u32 entry_pc, const ppu_guarded_dispatch_entry& observed, bool require_recipe = false)
	{
		batch retired;
		std::unique_lock lock(m_mutex);
		const auto current = m_entries.find(entry_pc);
		if (current == m_entries.end() || current->second.owner != observed.owner || current->second.target != observed.target)
			return false;

		const auto module = std::ranges::find_if(m_live, [&](const auto& item)
		{
			return item->code.overlaps(entry_pc, u64{entry_pc} + 4);
		});
		const auto rebuild = module == m_live.end() ? ticket{} : *module;
		if (require_recipe && (!rebuild || !rebuild->recipe))
			return false;
		detach(entry_pc, u64{entry_pc} + 4, retired);
		if (rebuild && rebuild->recipe)
		{
			rebuild->retry_after = {};
			m_refresh.insert_or_assign(rebuild->code.first, rebuild);
		}
		return true;
	}

	ticket begin_refresh(u32 pc)
	{
		std::unique_lock lock(m_mutex);
		const auto after = m_refresh.upper_bound(pc);
		if (after == m_refresh.begin())
			return {};
		const auto& rebuild = std::prev(after)->second;
		const auto now = std::chrono::steady_clock::now();
		if (!rebuild->code.overlaps(pc, u64{pc} + 4) || now < rebuild->retry_after)
			return {};
		rebuild->retry_after = now + std::chrono::milliseconds(250);
		m_live.reserve(m_live.size() + 1);
		auto request = std::make_shared<publication>(*rebuild);
		request->cancelled = false;
		std::erase_if(m_pending, [](const auto& pending) { return pending.expired(); });
		m_pending.push_back(request);
		return request;
	}

	void abandon_refresh(const ticket& request)
	{
		std::unique_lock lock(m_mutex);
		const auto it = m_refresh.find(request->code.first);
		if (it != m_refresh.end() && it->second->recipe == request->recipe)
			m_refresh.erase(it);
	}

	void retire(u32 first, u32 size)
	{
		if (!size)
			return;

		batch retired;
		std::unique_lock lock(m_mutex);
		detach(first, u64{first} + size, retired);
	}

private:
	// Keep removed owners alive until after the caller has dropped the lock.
	void detach(u32 first, u64 end, batch& retired, const publication* replacement = nullptr)
	{
		// A function can enter before the unmapped bytes and execute into them.
		// Detach every entry of any affected generation, including those PCs.
		std::erase_if(m_live, [&](const auto& current)
		{
			if (!current->overlaps(first, end))
				return false;
			const auto [code_first, code_end] = current->code;
			for (auto it = m_entries.lower_bound(code_first); it != m_entries.end() && it->first < code_end;)
				retired.insert(m_entries.extract(it++));
			return true;
		});

		std::erase_if(m_refresh, [first, end](const auto& job) { return job.second->overlaps(first, end); });

		std::erase_if(m_pending, [first, end, replacement](const auto& pending)
		{
			const auto request = pending.lock();
			if (!request)
				return true;

			if (request.get() == replacement)
			{
				// Publication tickets are single-use, even across an unmap/remap.
				request->cancelled = true;
			}
			else if (request->overlaps(first, end))
				request->cancelled = true;

			return request->cancelled;
		});
	}

	std::shared_mutex m_mutex;
	batch m_entries;
	std::vector<ticket> m_live;
	std::map<u32, ticket> m_refresh;
	std::vector<std::weak_ptr<publication>> m_pending;
};

struct ppu_guarded_module_loader
{
	std::vector<std::pair<u32, ppu_guarded_dispatch_entry>> entries;
	usz expected;
	bool invalid = false;
};

static void ppu_collect_guarded_entry(ppu_guarded_module_loader* loading, u64 pc, u8* target, u64 seg0) noexcept
{
	if (loading->entries.size() >= loading->expected || pc > u32{umax} || seg0 > u32{umax} || pc % 4 || !target)
	{
		loading->invalid = true;
		return;
	}

	loading->entries.emplace_back(static_cast<u32>(pc), ppu_guarded_dispatch_entry{reinterpret_cast<u64>(target), static_cast<u32>(seg0), {}});
}

struct ppu_guarded_execution
{
	inline static thread_local const ppu_guarded_execution* current = nullptr;

	const u32 entry_pc;
	const ppu_guarded_dispatch_entry& lease;
	const ppu_guarded_execution* const outer;

	ppu_guarded_execution(u32 pc, const ppu_guarded_dispatch_entry& entry) noexcept
		: entry_pc(pc), lease(entry), outer(std::exchange(current, this))
	{
	}

	~ppu_guarded_execution()
	{
		current = outer;
	}
};
#endif

// Get interpreter cache value
static ppu_intrp_func_t ppu_cache(u32 addr)
{
	if (g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
	{
		fmt::throw_exception("Invalid PPU decoder");
	}

	return g_fxo->get<ppu_interpreter_rt>().decode(vm::read32(addr));
}

static ppu_intrp_func ppu_ret = {[](ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func*)
{
	// Fix PC and return (step execution)
	ppu.cia = vm::get_addr(this_op);
	return;
}};

static void ppu_fallback(ppu_thread& ppu, ppu_opcode_t op, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	if (ppu_coherent_requested())
	{
		// Use exactly the fetched word for both handler selection and operands.
		// Cache only explicit hooks. Normal slots keep this decode trampoline.
		return g_fxo->get<ppu_interpreter_rt>().decode(op.opcode)(ppu, op, this_op, next_fn);
	}

	const auto _pc = vm::get_addr(this_op);
	const auto _fn = ppu_cache(_pc);
	write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(_pc), _fn);
	return _fn(ppu, op, this_op, next_fn);
}

// TODO: Make this a dispatch call
void ppu_recompiler_fallback(ppu_thread& ppu)
{
	perf_meter<"PPUFALL1"_u64> perf0;

	if (g_cfg.core.ppu_debug)
	{
		ppu_log.error("Unregistered PPU Function (LR=0x%x)", ppu.lr);
	}

	const auto& table = g_fxo->get<ppu_interpreter_rt>();
	const bool guarded = ppu_llvm_opcode_guard_enabled();

	while (true)
	{
		if (uptr func = uptr(ppu_read(ppu.cia)); func != reinterpret_cast<uptr>(ppu_recompiler_fallback_ghc))
		{
			// We found a recompiler function at cia, return
			break;
		}

#ifdef LLVM_AVAILABLE
		if (const auto dispatch = g_fxo->try_get<ppu_guarded_dispatch_table>(); dispatch && dispatch->acquire(ppu.cia).target)
			break;
#endif

		// Use the captured guest word for both selection and execution.
		auto* const at = vm::_ptr<u32>(ppu.cia);
		const u32 op = guarded ? atomic_storage<be_t<u32>>::load(*at) : *at;
		table.decode(op)(ppu, {op}, at, &ppu_ret);

		if (ppu.test_stopped())
		{
			break;
		}
	}
}

void ppu_reservation_fallback(ppu_thread& ppu)
{
	perf_meter<"PPUFALL2"_u64> perf0;

	const auto& table = g_fxo->get<ppu_interpreter_rt>();
	const bool guarded = ppu_llvm_opcode_guard_enabled();

	while (true)
	{
		auto* const at = vm::_ptr<u32>(ppu.cia);
		const u32 op = guarded ? atomic_storage<be_t<u32>>::load(*at) : *at;
		table.decode(op)(ppu, {op}, at, &ppu_ret);

		if (!ppu.raddr || !ppu.use_full_rdata)
		{
			// We've escaped from reservation, return.
			return;
		}

		if (ppu.test_stopped())
		{
			return;
		}
	}
}

u32 ppu_read_mmio_aware_u32(u8* vm_base, u32 eal)
{
	if (eal >= RAW_SPU_BASE_ADDR)
	{
		// RawSPU MMIO
		auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));

		if (!thread)
		{
			// Access Violation
		}
		else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + sizeof(u32) - 1 < SPU_LS_SIZE) // LS access
		{
		}
		else if (u32 value{}; thread->read_reg(eal, value))
		{
			return std::bit_cast<be_t<u32>>(value);
		}
		else
		{
			fmt::throw_exception("Invalid RawSPU MMIO offset (addr=0x%x)", eal);
		}
	}

	// Value is assumed to be swapped
	return read_from_ptr_unsafe<u32>(vm_base, eal);
}

void ppu_write_mmio_aware_u32(u8* vm_base, u32 eal, u32 value)
{
	if (eal >= RAW_SPU_BASE_ADDR)
	{
		// RawSPU MMIO
		auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu((eal - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET));

		if (!thread)
		{
			// Access Violation
		}
		else if ((eal - RAW_SPU_BASE_ADDR) % RAW_SPU_OFFSET + sizeof(u32) - 1 < SPU_LS_SIZE) // LS access
		{
		}
		else if (thread->write_reg(eal, std::bit_cast<be_t<u32>>(value)))
		{
			return;
		}
		else
		{
			fmt::throw_exception("Invalid RawSPU MMIO offset (addr=0x%x)", eal);
		}
	}

	// Value is assumed swapped
	write_to_ptr_unsafe<u32>(vm_base + eal, value);
}

extern bool ppu_test_address_may_be_mmio(std::span<const be_t<u32>> insts)
{
	std::set<u32> reg_offsets;
	bool found_raw_spu_base = false;
	bool found_spu_area_offset_element = false;

	for (u32 inst : insts)
	{
		// Common around MMIO (orders IO)
		if (inst == ppu_instructions::EIEIO())
		{
			return true;
		}

		const u32 op_imm16 = (inst & 0xfc00ffff);

		// RawSPU MMIO base
		// 0xe00000000 is a common constant so try to find an ORIS 0x10 or ADDIS 0x10 nearby (for multiplying SPU ID by it)
		if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x2000) || op_imm16 == ppu_instructions::ORIS({}, {}, 0xe000)  || op_imm16 == ppu_instructions::XORIS({}, {}, 0xe000))
		{
			found_raw_spu_base = true;

			if (found_spu_area_offset_element)
			{
				// Found both
				return true;
			}
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0x10) || op_imm16 == ppu_instructions::ADDIS({}, {}, 0x10))
		{
			found_spu_area_offset_element = true;

			if (found_raw_spu_base)
			{
				// Found both
				return true;
			}
		}
		// RawSPU MMIO base + problem state offset
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffc))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe004))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe004))
		{
			return true;
		}
		// RawSPU MMIO base + problem state offset + 64k of SNR1 offset
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffb))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe005))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe005))
		{
			return true;
		}
		// RawSPU MMIO base + problem state offset + 264k of SNR2 offset (STW allows 32K+- offset so in order to access SNR2 it needs to first add another 64k)
		// SNR2 is the only register currently implemented that has its 0x80000 bit is set so its the only one its hardcoded access is done this way
		else if (op_imm16 == ppu_instructions::ADDIS({}, {}, -0x1ffa))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::ORIS({}, {}, 0xe006))
		{
			return true;
		}
		else if (op_imm16 == ppu_instructions::XORIS({}, {}, 0xe006))
		{
			return true;
		}
		// Try to detect a function that receives RawSPU problem state base pointer as an argument
		else if ((op_imm16 & ~0xffff) == ppu_instructions::LWZ({}, {}, 0) ||
			(op_imm16 & ~0xffff) == ppu_instructions::STW({}, {}, 0) ||
			(op_imm16 & ~0xffff) == ppu_instructions::ADDI({}, {}, 0))
		{
			const bool is_load = (op_imm16 & ~0xffff) == ppu_instructions::LWZ({}, {}, 0);
			const bool is_store = (op_imm16 & ~0xffff) == ppu_instructions::STW({}, {}, 0);
			const bool is_neither = !is_store && !is_load;
			const bool is_snr = (is_store || is_neither) && ((op_imm16 & 0xffff) == (SPU_RdSigNotify2_offs & 0xffff) || (op_imm16 & 0xffff) == (SPU_RdSigNotify1_offs & 0xffff));

			if (is_snr || spu_thread::test_is_problem_state_register_offset(op_imm16 & 0xffff, is_load || is_neither, is_store || is_neither))
			{
				reg_offsets.insert(op_imm16 & 0xffff);

				if (reg_offsets.size() >= 2)
				{
					// Assume high MMIO likelyhood if more than one offset appears in nearby code
					// Such as common IN_MBOX + OUT_MBOX
					return true;
				}
			}
		}
	}

	return false;
}

struct ppu_toc_manager
{
	std::unordered_map<u32, u32> toc_map;

	shared_mutex mutex;
};

static void ppu_check_toc(ppu_thread& ppu, ppu_opcode_t op, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	ppu.cia = vm::get_addr(this_op);

	{
		auto& toc_manager = g_fxo->get<ppu_toc_manager>();

		reader_lock lock(toc_manager.mutex);

		auto& ppu_toc = toc_manager.toc_map;

		const auto found = ppu_toc.find(ppu.cia);

		if (found != ppu_toc.end())
		{
			const u32 toc = atomic_storage<u32>::load(found->second);

			// Compare TOC with expected value
			if (toc != umax && ppu.gpr[2] != toc)
			{
				ppu_log.error("Unexpected TOC (0x%x, expected 0x%x)", ppu.gpr[2], toc);
				atomic_storage<u32>::exchange(found->second, u32{umax});
			}
		}
	}

	// Fallback to the interpreter function
	if (ppu_coherent_requested())
		return ppu_fallback(ppu, op, this_op, next_fn);

	return ppu_cache(ppu.cia)(ppu, op, this_op, next_fn);
}

extern void ppu_register_range(u32 addr, u32 size)
{
	if (!size)
	{
		ppu_log.error("ppu_register_range(0x%x): empty range", addr);
		return;
	}

	if (ppu_coherent_requested() && g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
	{
		fmt::throw_exception("Coherent PPU dispatch requires Interpreter (static)");
	}

	size = utils::align(size + addr % 0x10000, 0x10000);
	addr &= -0x10000;

	// Register executable range at
	utils::memory_commit(ppu_ptr(addr), u64{size} * 2, utils::protection::rw);
	ensure(vm::page_protect(addr, size, 0, vm::page_executable));

	// Segment data
	utils::memory_commit(ppu_seg_ptr(addr), size >> 1, utils::protection::rw);

	if (g_cfg.core.ppu_debug)
	{
		utils::memory_commit(vm::g_stat_addr + addr, size);
	}

	const u64 seg_base = addr;

	while (size)
	{
		if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
		{
			// Assume addr is the start of first segment of PRX
			write_to_ptr_unsafe<uptr>(ppu_ptr(addr), std::bit_cast<uptr>(ppu_recompiler_fallback_ghc));
			write_to_ptr_unsafe<u16>(ppu_seg_ptr(addr), static_cast<u16>(seg_base >> 13));
		}
		else
		{
			write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), ppu_fallback);
			write_to_ptr_unsafe<u16>(ppu_seg_ptr(addr), 0);
		}

		addr += 4;
		size -= 4;
	}
}

static void ppu_far_jump(ppu_thread&, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*);

extern void ppu_register_function_at(u32 addr, u32 size, ppu_intrp_func_t ptr = nullptr)
{
	// Initialize specific function
	if (ptr)
	{
		write_to_ptr_unsafe<uptr>(ppu_ptr(addr), std::bit_cast<uptr>(ptr));
		return;
	}

	if (!size)
	{
		if (g_cfg.core.ppu_debug)
		{
			ppu_log.error("ppu_register_function_at(0x%x): empty range", addr);
		}

		return;
	}

	if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm || ppu_coherent_requested())
	{
		return;
	}

	size = utils::align<u32>(size + addr % 4, 4);
	addr &= -4;

	// Initialize interpreter cache
	while (size)
	{
		if (auto old = ppu_read(addr); old != ppu_break && old != ppu_far_jump)
		{
			write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), ppu_cache(addr));
		}

		addr += 4;
		size -= 4;
	}
}

extern void ppu_register_function_at(u32 addr, u32 size, u64 ptr)
{
	return ppu_register_function_at(addr, size, reinterpret_cast<ppu_intrp_func_t>(ptr));
}

u32 ppu_get_exported_func_addr(u32 fnid, const std::string& module_name);

void ppu_return_from_far_jump(ppu_thread& ppu, ppu_opcode_t, be_t<u32>*, ppu_intrp_func*)
{
	auto& calls_info = ppu.hle_func_calls_with_toc_info;
	ensure(!calls_info.empty());

	// Branch to next instruction after far jump call entry with restored R2 and LR
	const auto restore_info = &calls_info.back();
	ppu.cia = restore_info->cia + 4;
	ppu.lr = restore_info->saved_lr;
	ppu.gpr[2] = restore_info->saved_r2;

	calls_info.pop_back();
}

static const bool s_init_return_far_jump_func = []
{
	REG_HIDDEN_FUNC_PURE(ppu_return_from_far_jump);
	return true;
}();

struct ppu_far_jumps_t
{
	struct all_info_t
	{
		u32 target;
		bool link;
		bool with_toc;
		std::string module_name;
		ppu_intrp_func_t func;

		u32 get_target(u32 pc, ppu_thread* ppu = nullptr) const
		{
			u32 direct_target = this->target;

			bool to_link = this->link;
			bool from_opd = this->with_toc;

			if (!this->module_name.empty())
			{
				direct_target = ppu_get_exported_func_addr(direct_target, this->module_name);
			}

			if (from_opd && !vm::check_addr<sizeof(ppu_func_opd_t)>(direct_target))
			{
				// Avoid reading unmapped memory under mutex
				from_opd = false;
			}

			if (from_opd)
			{
				auto& opd = vm::_ref<ppu_func_opd_t>(direct_target);
				direct_target = opd.addr;

				// We modify LR to custom values here
				to_link = false;

				if (ppu)
				{
					auto& calls_info = ppu->hle_func_calls_with_toc_info;

					// Save LR and R2
					// Set LR to the this ppu_return_from_far_jump branch for restoration of registers
					// NOTE: In order to clean up this information all calls must return in order
					auto& saved_info = calls_info.emplace_back();
					saved_info.cia = pc;
					saved_info.saved_lr = std::exchange(ppu->lr, g_fxo->get<ppu_function_manager>().func_addr(FIND_FUNC(ppu_return_from_far_jump), true));
					saved_info.saved_r2 = std::exchange(ppu->gpr[2], opd.rtoc);
				}
			}

			if (to_link && ppu)
			{
				ppu->lr = pc + 4;
			}

			return direct_target;
		}
	};

	ppu_far_jumps_t(int) noexcept {}

	std::map<u32, all_info_t> vals;
	std::pair<u32, u32> vals_range{0, 0};
	::jit_runtime rt;

	mutable shared_mutex mutex;

	void add_value(u32 addr, all_info_t info)
	{
		vals.insert_or_assign(addr, std::move(info));

		if (vals.size() == 1)
		{
			vals_range.first = addr;
			vals_range.second = addr;
		}
		else
		{
			vals_range.first = std::min<u32>(vals_range.first, addr);
			vals_range.second = std::max<u32>(vals_range.second, addr);
		}
	}

	// Get target address, 'ppu' is used in ppu_far_jump in order to modify registers
	u32 get_target(u32 pc, ppu_thread* ppu = nullptr)
	{
		if (vals_range.first > pc)
		{
			return 0;
		}

		if (vals_range.second < pc)
		{
			return 0;
		}

		reader_lock lock(mutex);

		if (auto it = vals.find(pc); it != vals.end())
		{
			all_info_t& all_info = it->second;
			return all_info.get_target(pc, ppu);
		}

		return 0;
	}

	// Get function patches in range (entry -> target)
	std::vector<std::pair<u32, u32>> get_targets(u32 pc, u32 size)
	{
		std::vector<std::pair<u32, u32>> targets;

		if (vals_range.first >= pc + size)
		{
			return targets;
		}

		if (vals_range.second < pc)
		{
			return targets;
		}

		reader_lock lock(mutex);

		auto it = vals.lower_bound(pc);

		if (it == vals.end())
		{
			return targets;
		}

		if (it->first >= pc + size)
		{
			return targets;
		}

		for (auto end = vals.lower_bound(pc + size); it != end; it++)
		{
			all_info_t& all_info = it->second;

			if (u32 target = all_info.get_target(it->first))
			{
				targets.emplace_back(it->first, target);
			}
		}

		return targets;
	}

	// Generate a mini-function which updates PC (for LLVM) and jumps to ppu_far_jump to handle redirections
	template <bool Locked = true>
	ppu_intrp_func_t gen_jump(u32 pc)
	{
		[[maybe_unused]] std::conditional_t<Locked, std::lock_guard<shared_mutex>, const shared_mutex&> lock(mutex);

		auto it = vals.find(pc);

		if (it == vals.end())
		{
			return nullptr;
		}

		if (!it->second.func)
		{
			it->second.func = build_function_asm<ppu_intrp_func_t>("", [&](native_asm& c, auto& args)
			{
				using namespace asmjit;

#ifdef ARCH_X64
				c.mov(args[0], x86::rbp);
				c.mov(args[2], vm::g_base_addr + pc);
				c.jmp(ppu_far_jump);
#else
				Label jmp_address = c.newLabel();
				Label this_op_address = c.newLabel();

				if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
				{
					c.mov(args[0], a64::x20);
				}

				c.ldr(args[2], arm::ptr(this_op_address));
				c.ldr(args[1], arm::ptr(jmp_address));
				c.br(args[1]);

				c.align(AlignMode::kCode, 16);
				c.bind(jmp_address);
				c.embedUInt64(reinterpret_cast<u64>(ppu_far_jump));
				c.bind(this_op_address);
				c.embedUInt64(reinterpret_cast<u64>(vm::g_base_addr) + pc);
#endif
			}, &rt);
		}

		return it->second.func;
	}
};

bool ppu_has_far_jump(u32 addr, u32 size)
{
	if (!g_fxo->is_init<ppu_far_jumps_t>())
	{
		return false;
	}

	auto& jumps = g_fxo->get<ppu_far_jumps_t>();
	reader_lock lock(jumps.mutex);
	const auto it = jumps.vals.lower_bound(addr);
	return it != jumps.vals.end() && it->first - addr < size;
}

u32 ppu_get_far_jump(u32 pc)
{
	if (!g_fxo->is_init<ppu_far_jumps_t>())
	{
		return 0;
	}

	return g_fxo->get<ppu_far_jumps_t>().get_target(pc);
}

static void ppu_far_jump(ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func*)
{
	const u32 cia = g_fxo->get<ppu_far_jumps_t>().get_target(vm::get_addr(this_op), &ppu);

	if (!vm::check_addr(cia, vm::page_executable))
	{
		fmt::throw_exception("PPU far jump failed! (returned cia = 0x%08x)", cia);
	}

	ppu.cia = cia;
}

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link, bool with_toc, std::string module_name)
{
	// Force align entry and target
	entry &= -4;

	// Exported functions are using target as FNID, must not be changed
	if (module_name.empty())
	{
		target &= -4;

		u32 cia_target = target;

		if (with_toc)
		{
			ppu_func_opd_t opd{};
			if (!vm::try_access(target, &opd, sizeof(opd), false))
			{
				// Cannot access function descriptor
				return false;
			}

			// For now allow situations where OPD is changed later by patches or by the program itself
			//cia_target = opd.addr;

			// So force a valid target (executable, yet not equal to entry)
			cia_target = entry ^ 8;
		}

		// Target CIA must be aligned, executable and not equal with
		if (cia_target % 4 || entry == cia_target || !vm::check_addr(cia_target, vm::page_executable))
		{
			return false;
		}
	}

	// Entry must be executable
	if (!vm::check_addr(entry, vm::page_executable))
	{
		return false;
	}

	g_fxo->init<ppu_far_jumps_t>(0);

	if (!module_name.empty())
	{
		// Always use function descriptor for exported functions
		with_toc = true;
	}

	if (with_toc)
	{
		// Always link for calls with function descriptor
		link = true;
	}

	// Register branch target in host memory, not guest memory
	auto& jumps = g_fxo->get<ppu_far_jumps_t>();

	std::lock_guard lock(jumps.mutex);
	jumps.add_value(entry, ppu_far_jumps_t::all_info_t{target, link, with_toc, std::move(module_name)});
	ppu_register_function_at(entry, 4, g_cfg.core.ppu_decoder == ppu_decoder_type::_static ? &ppu_far_jump : ensure(g_fxo->get<ppu_far_jumps_t>().gen_jump<false>(entry)));

	return true;
}

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link, bool with_toc)
{
	return ppu_form_branch_to_code(entry, target, link, with_toc, std::string{});
}

bool ppu_form_branch_to_code(u32 entry, u32 target, bool link)
{
	return ppu_form_branch_to_code(entry, target, link, false, std::string{});
}

bool ppu_form_branch_to_code(u32 entry, u32 target)
{
	return ppu_form_branch_to_code(entry, target, false, false, std::string{});
}

void ppu_remove_hle_instructions(u32 addr, u32 size)
{
#ifdef LLVM_AVAILABLE
	if (const auto dispatch = g_fxo->try_get<ppu_guarded_dispatch_table>())
		dispatch->retire(addr, size);
#endif

	if (Emu.IsStopped() || !g_fxo->is_init<ppu_far_jumps_t>())
	{
		return;
	}

	auto& jumps = g_fxo->get<ppu_far_jumps_t>();

	std::lock_guard lock(jumps.mutex);

	for (auto it = jumps.vals.begin(); it != jumps.vals.end();)
	{
		if (it->first >= addr && it->first <= addr + size - 1 && size)
		{
			it = jumps.vals.erase(it);
			continue;
		}

		it++;
	}
}

atomic_t<bool> g_debugger_pause_all_threads_on_bp = false;

// Breakpoint entry point
static void ppu_break(ppu_thread& ppu, ppu_opcode_t, be_t<u32>* this_op, ppu_intrp_func* next_fn)
{
	const bool pause_all = g_debugger_pause_all_threads_on_bp;

	const u32 old_cia = vm::get_addr(this_op);
	ppu.cia = old_cia;

	// Pause
	ppu.state.atomic_op([&](bs_t<cpu_flag>& state)
	{
		if (pause_all) state += cpu_flag::dbg_global_pause;
		if (pause_all || !(state & cpu_flag::dbg_step)) state += cpu_flag::dbg_pause;
	});

	if (pause_all)
	{
		// Pause all other threads
		Emu.CallFromMainThread([]() { Emu.Pause(); });
	}

	if (ppu.check_state() || old_cia != atomic_storage<u32>::load(ppu.cia))
	{
		// Do not execute if PC changed
		return;
	}

	// Fallback to the interpreter function
	if (ppu_coherent_requested())
		return ppu_fallback(ppu, {atomic_storage<be_t<u32>>::load(*this_op)}, this_op, &ppu_ret);

	return ppu_cache(ppu.cia)(ppu, {*this_op}, this_op, ppu.state ? &ppu_ret : next_fn);
}

// Set or remove breakpoint
extern bool ppu_breakpoint(u32 addr, bool is_adding)
{
	if (addr % 4 || !vm::check_addr(addr, vm::page_executable) || g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
	{
		return false;
	}

	// Remove breakpoint parameters
	ppu_intrp_func_t func_original = 0;
	ppu_intrp_func_t breakpoint = &ppu_break;

	if (u32 hle_addr{}; g_fxo->is_init<ppu_function_manager>() && (hle_addr = g_fxo->get<ppu_function_manager>().addr))
	{
		// HLE function index
		const u32 index = (addr - hle_addr) / 8;

		if (addr % 8 == 4 && index < ppu_function_manager::get().size())
		{
			// HLE function placement
			func_original = ppu_function_manager::get()[index];
		}
	}

	if (!func_original)
	{
		// If not an HLE function use regular instruction function
		func_original = ppu_coherent_requested() ? ppu_fallback : ppu_cache(addr);
	}

	if (is_adding)
	{
		if (!ppu_coherent_requested() && ppu_read(addr) == ppu_fallback)
		{
			ppu_log.error("Unregistered instruction replaced with a breakpoint at 0x%08x", addr);
			func_original = ppu_fallback;
		}

		if (ppu_read(addr) != func_original)
		{
			return false;
		}

		write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), breakpoint);
		return true;
	}

	if (ppu_read(addr) != breakpoint)
	{
		return false;
	}

	write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), func_original);
	return true;
}

extern bool ppu_patch(u32 addr, u32 value)
{
	if (addr % 4)
	{
		ppu_log.fatal("Patch failed at 0x%x: unaligned memory address.", addr);
		return false;
	}

	ensure(!cpu_thread::get_current());

	vm::writer_lock rlock;

	if (!vm::check_addr(addr))
	{
		ppu_log.fatal("Patch failed at 0x%x: invalid memory address.", addr);
		return false;
	}

	const bool is_exec = vm::check_addr(addr, vm::page_executable);
	const bool is_llvm = g_cfg.core.ppu_decoder == ppu_decoder_type::llvm;

	if (is_llvm && vm::range_touches_executable_mapping(addr, sizeof(u32), rlock))
	{
		// Ready includes parallel preload, and a fallback slot can be inside a compiled block.
		// The VM writer lock does not invalidate compiled code or direct native calls.
		ppu_log.fatal("Patch failed at 0x%x: LLVM executable memory or an alias cannot be patched after loading.", addr);
		return false;
	}

	*vm::get_super_ptr<u32>(addr) = value;

	if (is_exec && !is_llvm && !ppu_coherent_requested())
	{
		if (auto old = ppu_read(addr); old != ppu_break && old != ppu_fallback)
		{
			write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), ppu_cache(addr));
		}
	}

	return true;
}

std::array<u32, 2> op_branch_targets(u32 pc, ppu_opcode_t op)
{
	std::array<u32, 2> res{pc + 4, umax};

	if (u32 target = g_fxo->is_init<ppu_far_jumps_t>() ? g_fxo->get<ppu_far_jumps_t>().get_target(pc) : 0)
	{
		res[0] = target;
		return res;
	}

	switch (const auto type = g_ppu_itype.decode(op.opcode))
	{
	case ppu_itype::B:
	case ppu_itype::BC:
	{
		res[type == ppu_itype::BC ? 1 : 0] = ((op.aa ? 0 : pc) + (type == ppu_itype::B ? +op.bt24 : +op.bt14));
		break;
	}
	case ppu_itype::BCCTR:
	case ppu_itype::BCLR:
	case ppu_itype::UNK:
	{
		res[0] = umax;
		break;
	}
	default: break;
	}

	return res;
}

void ppu_thread::dump_regs(std::string& ret, std::any& custom_data) const
{
	const system_state emu_state = Emu.GetStatus(false);
	const bool is_stopped_or_frozen = state & cpu_flag::exit || emu_state == system_state::frozen || emu_state <= system_state::stopping;
	const ppu_debugger_mode mode = debugger_mode.load();

	const bool is_decimal = !is_stopped_or_frozen && mode == ppu_debugger_mode::is_decimal;

	struct dump_registers_data_t
	{
		u32 preferred_cr_field_index = 7;
	};

	dump_registers_data_t* func_data = std::any_cast<dump_registers_data_t>(&custom_data);

	if (!func_data)
	{
		custom_data.reset();
		custom_data = std::make_any<dump_registers_data_t>();
		func_data = ensure(std::any_cast<dump_registers_data_t>(&custom_data));
	}

	PPUDisAsm dis_asm(cpu_disasm_mode::normal, vm::g_sudo_addr);

	for (uint i = 0; i < 32; ++i)
	{
		auto reg = gpr[i];

		// Fixup for syscall arguments
		if (current_function && i >= 3 && i <= 10) reg = syscall_args[i - 3];

		auto [is_const, const_value] = dis_asm.try_get_const_gpr_value(i, cia);

		if (const_value != reg)
		{
			// Expectation of predictable code path has not been met (such as a branch directly to the instruction)
			is_const = false;
		}

		fmt::append(ret, "r%d%s%s ", i, i <= 9 ? " " : "", is_const ? "©" : ":");

		bool printed_error = false;

		if ((reg >> 31) == 0x1'ffff'ffff)
		{
			const usz old_size = ret.size();

			fmt::append(ret, "%s (0x%x)", CellError{static_cast<u32>(reg)}, reg);

			// Test if failed to format (appended " 0x8".. in such case)
			if (ret[old_size] == '0')
			{
				// Failed
				ret.resize(old_size);
			}
			else
			{
				printed_error = true;
			}
		}

		if (!printed_error)
		{
			if (is_decimal)
			{
				fmt::append(ret, "%-11d", reg);
			}
			else
			{
				fmt::append(ret, "0x%-8llx", reg);
			}
		}

		constexpr u32 max_str_len = 32;
		constexpr u32 hex_count = 8;

		if (reg <= u32{umax} && vm::check_addr<max_str_len>(static_cast<u32>(reg)))
		{
			bool is_function = false;
			u32 toc = 0;

			auto is_exec_code = [&](u32 addr)
			{
				return addr % 4 == 0 && vm::check_addr(addr, vm::page_executable) && g_ppu_itype.decode(*vm::get_super_ptr<u32>(addr)) != ppu_itype::UNK;
			};

			if (const u32 reg_ptr = *vm::get_super_ptr<be_t<u32, 1>>(static_cast<u32>(reg));
				vm::check_addr<8>(reg_ptr) && !vm::check_addr(toc, vm::page_executable))
			{
				// Check executability and alignment
				if (reg % 4 == 0 && is_exec_code(reg_ptr))
				{
					toc = *vm::get_super_ptr<u32>(static_cast<u32>(reg + 4));

					if (toc % 4 == 0 && (toc >> 29) == (reg_ptr >> 29) && vm::check_addr(toc) && !vm::check_addr(toc, vm::page_executable))
					{
						is_function = true;
						reg = reg_ptr;
					}
				}
			}
			else if (is_exec_code(static_cast<u32>(reg)))
			{
				is_function = true;
			}

			const auto gpr_buf = vm::get_super_ptr<u8>(static_cast<u32>(reg));

			std::string buf_tmp(gpr_buf, gpr_buf + max_str_len);

			std::string_view sv(buf_tmp.data(), std::min<usz>(buf_tmp.size(), buf_tmp.find_first_of("\0\n"sv)));

			if (is_function)
			{
				if (toc)
				{
					fmt::append(ret, " -> func(at=0x%x, toc=0x%x)", reg, toc);
				}
				else
				{
					dis_asm.disasm(static_cast<u32>(reg));
					fmt::append(ret, " -> %s", dis_asm.last_opcode);
				}
			}
			// NTS: size of 3 and above is required
			// If ends with a newline, only one character is required
			else if ((sv.size() == buf_tmp.size() || (sv.size() >= (buf_tmp[sv.size()] == '\n' ? 1 : 3))) &&
				std::all_of(sv.begin(), sv.end(), [](u8 c){ return utils::isprint(c); }))
			{
				fmt::append(ret, " -> \"%s\"", sv);
			}
			else
			{
				fmt::append(ret, " -> ");

				for (u32 j = 0; j < hex_count; ++j)
				{
					fmt::append(ret, "%02x ", buf_tmp[j]);
				}
			}
		}

		fmt::trim_back(ret);
		ret += '\n';
	}

	const u32 current_cia = cia;
	const u32 cr_packed = cr.pack();

	for (u32 addr :
	{
		current_cia,
		current_cia + 4,
		current_cia + 8,
		current_cia - 4,
		current_cia + 12,
	})
	{
		dis_asm.disasm(addr);

		if (dis_asm.last_opcode.size() <= 4)
		{
			continue;
		}

		usz index = dis_asm.last_opcode.rfind(",cr");

		if (index > dis_asm.last_opcode.size() - 4)
		{
			index = dis_asm.last_opcode.rfind(" cr");
		}

		if (index <= dis_asm.last_opcode.size() - 4)
		{
			const char result = dis_asm.last_opcode[index + 3];

			if (result >= '0' && result <= '7')
			{
				func_data->preferred_cr_field_index = result - '0';
				break;
			}
		}

		if (dis_asm.last_opcode.find("stdcx.") != umax || dis_asm.last_opcode.find("stwcx.") != umax)
		{
			// Modifying CR0
			func_data->preferred_cr_field_index = 0;
			break;
		}
	}

	const u32 displayed_cr_field = (cr_packed >> ((7 - func_data->preferred_cr_field_index) * 4)) & 0xf;

	fmt::append(ret, "CR: 0x%08x, CR%d: [LT=%u GT=%u EQ=%u SO=%u]\n", cr_packed, func_data->preferred_cr_field_index, displayed_cr_field >> 3, (displayed_cr_field >> 2) & 1, (displayed_cr_field >> 1) & 1, displayed_cr_field & 1);

	for (uint i = 0; i < 32; ++i)
	{
		const f64 r = fpr[i];

		if (!std::bit_cast<u64>(r))
		{
			fmt::append(ret, "f%d%s: %-12.6G [%-18s] (f32=0x%x)\n", i, i <= 9 ? " " : "", r, "", std::bit_cast<u32>(f32(r)));
			continue;
		}

		fmt::append(ret, "f%d%s: %-12.6G [0x%016x] (f32=0x%x)\n", i, i <= 9 ? " " : "", r, std::bit_cast<u64>(r), std::bit_cast<u32>(f32(r)));
	}

	for (uint i = 0; i < 32; ++i, ret += '\n')
	{
		fmt::append(ret, "v%d%s: ", i, i <= 9 ? " " : "");

		const auto r = vr[i];
		const u32 i3 = r.u32r[0];

		if (v128::from32p(i3) == r)
		{
			// Shortand formatting
			fmt::append(ret, "%08x", i3);
			fmt::append(ret, " [x: %g]", r.fr[0]);
		}
		else
		{
			fmt::append(ret, "%08x %08x %08x %08x", r.u32r[0], r.u32r[1], r.u32r[2], r.u32r[3]);
			fmt::append(ret, " [x: %g y: %g z: %g w: %g]", r.fr[0], r.fr[1], r.fr[2], r.fr[3]);
		}
	}

	fmt::append(ret, "CIA: 0x%x\n", current_cia);
	fmt::append(ret, "LR: 0x%llx\n", lr);
	fmt::append(ret, "CTR: 0x%llx\n", ctr);
	fmt::append(ret, "VRSAVE: 0x%08x\n", vrsave);
	fmt::append(ret, "XER: [CA=%u | OV=%u | SO=%u | CNT=%u]\n", xer.ca, xer.ov, xer.so, xer.cnt);
	fmt::append(ret, "VSCR: [SAT=%u | NJ=%u]\n", sat, nj);
	fmt::append(ret, "FPSCR: [FL=%u | FG=%u | FE=%u | FU=%u]\n", fpscr.fl, fpscr.fg, fpscr.fe, fpscr.fu);

	const u32 addr = raddr;

	if (addr)
		fmt::append(ret, "Reservation Addr: 0x%x", addr);
	else
		fmt::append(ret, "Reservation Addr: none");

	fmt::append(ret, "\nReservation Data (entire cache line):\n");

	be_t<u32> data[32]{};
	std::memcpy(data, rdata, sizeof(rdata)); // Show the data even if the reservation was lost inside the atomic loop

	if (addr && !use_full_rdata)
	{
		const u32 offset = addr & 0x78;

		fmt::append(ret, "[0x%02x] %08x %08x\n", offset, data[offset / sizeof(u32)], data[offset / sizeof(u32) + 1]);

		// Asterisk marks the offset of data that had been given to the guest PPU code
		*(&ret.back() - (addr & 4 ? 9 : 18)) = '*';
	}
	else
	{
		for (usz i = 0; i < std::size(data); i += 4)
		{
			fmt::append(ret, "[0x%02x] %08x %08x %08x %08x\n", i * sizeof(data[0])
				, data[i + 0], data[i + 1], data[i + 2], data[i + 3]);
		}

		if (addr)
		{
			// See the note above
			*(&ret.back() - (4 - (addr % 16 / 4)) * 9 - (8 - (addr % 128 / 16)) * std::size("[0x00]"sv)) = '*';
		}
	}
}

std::string ppu_thread::dump_callstack() const
{
	std::string ret;

	fmt::append(ret, "Call stack:\n=========\n0x%08x (0x0) called\n", cia);

	for (const auto& sp : dump_callstack_list())
	{
		// TODO: function addresses too
		fmt::append(ret, "> from 0x%08x (sp=0x%08x)\n", sp.first, sp.second);
	}

	return ret;
}

std::vector<std::pair<u32, u32>> ppu_thread::dump_callstack_list() const
{
	//std::shared_lock rlock(vm::g_mutex); // Needs optimizations

	// Determine stack range
	const u64 r1 = gpr[1];

	if (r1 > u32{umax} || r1 % 0x10)
	{
		return {};
	}

	const u32 stack_ptr = static_cast<u32>(r1);

	if (!vm::check_addr(stack_ptr, vm::page_writable))
	{
		// Normally impossible unless the code does not follow ABI rules
		return {};
	}

	u32 stack_min = stack_ptr & ~0xfff;
	u32 stack_max = stack_min + 4096;

	while (stack_min && vm::check_addr(stack_min - 4096, vm::page_writable))
	{
		stack_min -= 4096;
	}

	while (stack_max + 4096 && vm::check_addr(stack_max, vm::page_writable))
	{
		stack_max += 4096;
	}

	std::vector<std::pair<u32, u32>> call_stack_list;

	bool is_first = true;
	bool skip_single_frame = false;

	const u64 _lr = this->lr;
	const u32 _cia = this->cia;
	const u64 gpr0 = this->gpr[0];

	for (
		u64 sp = r1;
		sp % 0x10 == 0u && sp >= stack_min && sp <= stack_max - ppu_stack_start_offset;
		is_first = false
		)
	{
		auto is_invalid = [](u64 addr)
		{
			if (addr > u32{umax} || addr % 4 || !vm::check_addr(static_cast<u32>(addr), vm::page_executable))
			{
				return true;
			}

			// Ignore HLE stop address
			return addr == g_fxo->get<ppu_function_manager>().func_addr(1, true);
		};

		if (is_first && !is_invalid(_lr))
		{
			// Detect functions with no stack or before LR has been stored

			// Tracking if instruction has already been passed through
			// Instead of using map or set, use two vectors relative to CIA and resize as needed
			std::vector<be_t<u32>> inst_neg;
			std::vector<be_t<u32>> inst_pos;

			auto get_inst = [&](u32 pos) -> be_t<u32>&
			{
				static be_t<u32> s_inst_empty{};

				if (pos < _cia)
				{
					const u32 neg_dist = (_cia - pos - 4) / 4;

					if (neg_dist >= inst_neg.size())
					{
						const u32 inst_bound = pos & -256;

						const usz old_size = inst_neg.size();
						const usz new_size = neg_dist + (pos - inst_bound) / 4 + 1;

						if (new_size >= 0x8000)
						{
							// Gross lower limit for the function (if it is that size it is unlikely that it is even a leaf function)
							return s_inst_empty;
						}

						inst_neg.resize(new_size);

						if (!vm::try_access(inst_bound, &inst_neg[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
						{
							// Failure (this would be detected as failure by zeroes)
						}

						// Reverse the array (because this buffer directs backwards in address)

						for (usz start = old_size, end = new_size - 1; start < end; start++, end--)
						{
							std::swap(inst_neg[start], inst_neg[end]);
						}
					}

					return inst_neg[neg_dist];
				}

				const u32 pos_dist = (pos - _cia) / 4;

				if (pos_dist >= inst_pos.size())
				{
					const u32 inst_bound = utils::align<u32>(pos, 256);

					const usz old_size = inst_pos.size();
					const usz new_size = pos_dist + (inst_bound - pos) / 4 + 1;

					if (new_size >= 0x8000)
					{
						// Gross upper limit for the function (if it is that size it is unlikely that it is even a leaf function)
						return s_inst_empty;
					}

					inst_pos.resize(new_size);

					if (!vm::try_access(pos, &inst_pos[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
					{
						// Failure (this would be detected as failure by zeroes)
					}
				}

				return inst_pos[pos_dist];
			};

			bool upper_abort = false;

			struct context_t
			{
				u32 start_point;
				bool maybe_leaf = false; // True if the function is leaf or at the very end/start of non-leaf
				bool non_leaf = false; // Absolutely not a leaf
				bool about_to_push_frame = false; // STDU incoming
				bool about_to_store_lr = false; // Link is about to be stored on stack
				bool about_to_pop_frame = false; // ADDI R1 is about to be issued
				bool about_to_load_link = false; // MTLR is about to be issued
				bool maybe_use_reg0_instead_of_lr = false; // Use R0 at the end of a non-leaf function if ADDI has been issued before MTLR
			};

			// Start with CIA
			std::deque<context_t> workload{context_t{_cia}};

			usz start = 0;

			for (; start < workload.size(); start++)
			{
				for (u32 wa = workload[start].start_point; vm::check_addr(wa, vm::page_executable);)
				{
					be_t<u32>& opcode = get_inst(wa);

					auto& [_, maybe_leaf, non_leaf, about_to_push_frame, about_to_store_lr,
						about_to_pop_frame, about_to_load_link, maybe_use_reg0_instead_of_lr] = workload[start];

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if (workload.size() == 1 && type == ppu_itype::STDU && op.rs == 1u && op.ra == 1u)
					{
						if (op.simm16 >= 0)
						{
							// Against ABI
							non_leaf = true;
							upper_abort = true;
							break;
						}

						// Saving LR to register: this is indeed a new function (ok because LR has not been saved yet)
						maybe_leaf = true;
						about_to_push_frame = true;
						about_to_pop_frame = false;
						upper_abort = true;
						break;
					}

					if (workload.size() == 1 && type == ppu_itype::STD && op.ra == 1u && op.rs == 0u)
					{
						bool found_matching_stdu = false;

						for (u32 back = 1; back < 20; back++)
						{
							be_t<u32>& opcode = get_inst(utils::sub_saturate<u32>(_cia, back * 4));

							if (!opcode)
							{
								// Already passed or failure of reading
								break;
							}

							const ppu_opcode_t test_op{opcode};

							const auto type = g_ppu_itype.decode(test_op.opcode);

							if (type == ppu_itype::BCLR)
							{
								break;
							}

							if (type == ppu_itype::STDU && test_op.rs == 1u && test_op.ra == 1u)
							{
								if (0 - (test_op.ds << 2) == (op.ds << 2) - 0x10)
								{
									found_matching_stdu = true;
								}

								break;
							}
						}

						if (found_matching_stdu)
						{
							// Saving LR to stack: this is indeed a new function (ok because LR has not been saved yet)
							maybe_leaf = true;
							about_to_store_lr = true;
							about_to_pop_frame = true;
							upper_abort = true;
							break;
						}
					}

					const u32 spr = ((op.spr >> 5) | ((op.spr & 0x1f) << 5));

					// It can be placed before or after STDU, ignore for now
					// if (workload.size() == 1 && type == ppu_itype::MFSPR && op.rs == 0u && spr == 0x8)
					// {
					// 	// Saving LR to register: this is indeed a new function (ok because LR has not been saved yet)
					// 	maybe_leaf = true;
					// 	about_to_store_lr = true;
					// 	about_to_pop_frame = true;
					// }

					if (type == ppu_itype::MTSPR && spr == 0x8 && op.rs == 0u)
					{
						// Test for special case: if ADDI R1 is not found later in code, it means that LR is not restored and R0 should be used instead
						// Can also search for ADDI R1 backwards and pull the value from stack (needs more research if it is more reliable)
						maybe_use_reg0_instead_of_lr = true;
					}

					if (type == ppu_itype::UNK)
					{
						// Ignore for now
						break;
					}

					if ((type & ppu_itype::branch) && op.lk)
					{
						// Gave up on LR before saving
						non_leaf = true;
						about_to_pop_frame = true;
						upper_abort = true;
						break;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR)
					{
						// Returned
						maybe_leaf = true;
						upper_abort = true;
						break;
					}

					if (type == ppu_itype::ADDI && op.ra == 1u && op.rd == 1u)
					{
						if (op.simm16 < 0)
						{
							// Against ABI
							non_leaf = true;
							upper_abort = true;
							break;
						}
						else if (op.simm16 > 0)
						{
							// Remember that SP is about to be restored
							about_to_pop_frame = true;
							non_leaf = true;
							upper_abort = true;
							break;
						}
					}

					const auto results = op_branch_targets(wa, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc});
							}
							else
							{
								// Next PC
								wa = route_pc;
								proceeded = true;
							}
						}
					}
				}

				if (upper_abort)
				{
					break;
				}
			}

			const context_t& res = workload[std::min<usz>(start, workload.size() - 1)];

			if (res.maybe_leaf && !res.non_leaf)
			{
				const u32 result = res.maybe_use_reg0_instead_of_lr && !is_invalid(static_cast<u32>(gpr0)) ? static_cast<u32>(gpr0) : static_cast<u32>(_lr);

				// Same stack as far as we know
				call_stack_list.emplace_back(result, static_cast<u32>(sp));

				if (res.about_to_store_lr)
				{
					// LR has yet to be stored on stack, ignore the stack value
					skip_single_frame = true;
				}
			}

			if (res.about_to_pop_frame || (res.maybe_leaf && !res.non_leaf))
			{
				const u64 temp_sp = *vm::get_super_ptr<u64>(static_cast<u32>(sp));

				if (temp_sp <= sp)
				{
					// Ensure inequality and that the old stack pointer is higher than current
					break;
				}

				// Read the first stack frame so caller addresses can be obtained
				sp = temp_sp;
				continue;
			}
		}

		u64 addr = *vm::get_super_ptr<u64>(static_cast<u32>(sp + 16));

		if (skip_single_frame)
		{
			skip_single_frame = false;
		}
		else if (!is_invalid(addr))
		{
			// TODO: function addresses too
			call_stack_list.emplace_back(static_cast<u32>(addr), static_cast<u32>(sp));
		}
		else if (!is_first)
		{
			break;
		}

		const u64 temp_sp = *vm::get_super_ptr<u64>(static_cast<u32>(sp));

		if (temp_sp <= sp)
		{
			// Ensure inequality and that the old stack pointer is higher than current
			break;
		}

		sp = temp_sp;

		is_first = false;
	}

	// Experimental: include tail calls in callstack
	// Debuggers are often so naive to calling optimizations 
	// Try to have higher standards
	std::vector<std::pair<u32, u32>> call_stack_list_expanded_with_tail_calls;

	if (!call_stack_list.empty())
	{
		for (usz i = 0; i < call_stack_list.size(); i++)
		{
			const auto [func_call_before, stack_frame_addr_prev] = call_stack_list[i];
			const auto [func_call_next, stack_frame_addr_next] = i == 0 ? std::make_pair(_cia, stack_ptr) : call_stack_list[i - 1];

			ensure(func_call_before > 4);

			be_t<u32> opcode;
			if (!vm::try_access(func_call_before - 4, &opcode, sizeof(opcode), false))
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			const ppu_opcode_t op{opcode};

			const auto results = op_branch_targets(func_call_before - 4, op);

			bool proceeded = false;
			u32 func_call_before_target = umax;

			for (usz res_i = 0; res_i < results.size(); res_i++)
			{
				const u32 route_pc = results[res_i];

				if (route_pc == umax || route_pc == func_call_before)
				{
					continue;
				}

				if (vm::check_addr(route_pc, vm::page_executable))
				{
					ensure(!proceeded);

					// Next PC
					func_call_before_target = route_pc;
					proceeded = true;
					break;
				}
			}

			if (!proceeded)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			struct context_t
			{
				u32 start_point;
				bool modified_stack = false;
				bool restored_stack = false;

				bool can_be_tail_call() const
				{
					// Either stack was not touched or was saved and restored
					// Either way, stack address did not change in the end
					return modified_stack == restored_stack;
				}
			};

			std::deque<context_t> workload{context_t{func_call_before_target}};

			std::vector<be_t<u32>> inst_pos;

			auto get_inst = [&](u32 pos, u32 low_bound) -> be_t<u32>&
			{
				static be_t<u32> s_inst_empty{};

				if (pos < low_bound)
				{
					return s_inst_empty;
				}

				const u32 pos_dist = (pos - low_bound) / 4;

				if (pos_dist >= inst_pos.size())
				{
					const u32 inst_bound = utils::align<u32>(pos, 256);

					const usz old_size = inst_pos.size();
					const usz new_size = pos_dist + (inst_bound - pos) / 4 + 1;

					if (new_size >= 0x2000)
					{
						// Let's not analyse a function this far at the moment
						// Functions using tail calls are very short
						return s_inst_empty;
					}

					inst_pos.resize(new_size);

					if (!vm::try_access(pos, &inst_pos[old_size], ::narrow<u32>((new_size - old_size) * sizeof(be_t<u32>)), false))
					{
						// Failure (this would be detected as failure by zeroes)
					}
				}

				return inst_pos[pos_dist];
			};

			// Tail call CIAs
			std::vector<u32> tail_calls_found;

			// Highest target address, but must be lower than func_call_before_target
			// Which would be the only option to be the parent function
			u32 highest_CIA_target_of_tail_call = 0;

			for (usz wi = 0; wi < workload.size(); wi++)
			{
				auto& [work_pc, modified_stack, restored_stack] = workload[wi];

				for (u32 inst_pc = work_pc;;)
				{
					be_t<u32>& opcode = get_inst(inst_pc, func_call_before_target);

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if ((type & ppu_itype::branch) && op.lk)
					{
						if (!modified_stack || restored_stack)
						{
							// Cannot be a valid call, abort
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						// We do not care about the target here
						inst_pc += 4;
						continue;
					}

					if (type == ppu_itype::B || type == ppu_itype::BC)
					{
						const u32 target = ((op.aa ? 0 : inst_pc) + (type == ppu_itype::B ? +op.bt24 : +op.bt14));

						if (modified_stack == restored_stack)
						{
							// Can be a tail call

							if (target && highest_CIA_target_of_tail_call < target && target < func_call_before_target)
							{
								// All the previous list is discarded as being irrelevant
								tail_calls_found.clear();
								highest_CIA_target_of_tail_call = target;
							}

							if (target && highest_CIA_target_of_tail_call == target)
							{
								tail_calls_found.emplace_back(inst_pc);
							}
						}
					}

					if (type == ppu_itype::STDU && op.rs == 1u && op.ra == 1u)
					{
						if (modified_stack)
						{
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						modified_stack = true;
					}
					else if (type == ppu_itype::ADDI && op.ra == 1u && op.rd == 1u)
					{
						if (!modified_stack || restored_stack)
						{
							highest_CIA_target_of_tail_call = 0;
							tail_calls_found.clear();
							break;
						}

						restored_stack = true;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR || type == ppu_itype::BCCTR)
					{
						// This is more complex than that but let's treat it as function return for now
						// Jump table is not to be supported in this short and humble function analyzer
						break;
					}

					const auto results = op_branch_targets(inst_pc, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc, func_call_before_target))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc, modified_stack, restored_stack});
							}
							else
							{
								// Next PC
								inst_pc = route_pc;
								proceeded = true;
							}
						}
					}

					if (!proceeded)
					{
						break;
					}
				}
			}

			if (tail_calls_found.empty() || !highest_CIA_target_of_tail_call)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			if (tail_calls_found.size() >= 2)
			{
				// Ambiguity: it is impossible to handle
				// There is more than one tail call that targets the function
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			const u32 tail_call_cia = ::at32(tail_calls_found, 0);

			// Now we check if highest_CIA_target_of_tail_call is actually the function that hosts the program counter

			workload.clear();
			inst_pos.clear();
			workload.push_back(context_t{highest_CIA_target_of_tail_call});

			bool path_to_current_frame_found = false;

			for (usz wi = 0; !path_to_current_frame_found && wi < workload.size(); wi++)
			{
				auto& [work_pc, modified_stack, restored_stack] = workload[wi];

				for (u32 inst_pc = work_pc;;)
				{
					if (inst_pc == func_call_next)
					{
						// Match found!
						path_to_current_frame_found = true;
						break;
					}

					be_t<u32>& opcode = get_inst(inst_pc, highest_CIA_target_of_tail_call);

					if (!opcode)
					{
						// Already passed or failure of reading
						break;
					}

					const ppu_opcode_t op{opcode};

					// Mark as passed through
					opcode = 0;

					const auto type = g_ppu_itype.decode(op.opcode);

					if ((type & ppu_itype::branch) && op.lk)
					{
						// We do not care about the target here
						inst_pc += 4;
						continue;
					}

					// Even if BCLR is conditional, it still counts because LR value is ready for return
					if (type == ppu_itype::BCLR || type == ppu_itype::BCCTR)
					{
						// This is more complex than that but let's treat it as function return for now
						// Jump table is not to be supported in this short and humble function analyzer
						break;
					}

					const auto results = op_branch_targets(inst_pc, op);

					bool proceeded = false;

					for (usz res_i = 0; res_i < results.size(); res_i++)
					{
						const u32 route_pc = results[res_i];

						if (route_pc == umax)
						{
							continue;
						}

						if (vm::check_addr(route_pc, vm::page_executable) && get_inst(route_pc, highest_CIA_target_of_tail_call))
						{
							if (proceeded)
							{
								// Remember next route start point
								workload.push_back(context_t{route_pc, modified_stack, restored_stack});
							}
							else
							{
								// Next PC
								inst_pc = route_pc;
								proceeded = true;
							}
						}
					}

					if (!proceeded)
					{
						break;
					}
				}
			}

			if (!path_to_current_frame_found)
			{
				// Fail
				call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
				continue;
			}

			// Tail call found!
			call_stack_list_expanded_with_tail_calls.emplace_back(tail_call_cia, stack_frame_addr_next); // TODO: Check stack frame, maybe it is stack_frame_addr_prev
			call_stack_list_expanded_with_tail_calls.emplace_back(call_stack_list[i]);
		}
	}

	ensure(call_stack_list_expanded_with_tail_calls.size() >= call_stack_list.size());
	return call_stack_list_expanded_with_tail_calls;
}

void ppu_thread::dump_misc(std::string& ret, std::any& custom_data) const
{
	cpu_thread::dump_misc(ret, custom_data);

	if (ack_suspend)
	{
		if (ret.ends_with("\n"))
		{
			ret.pop_back();
		}

		fmt::append(ret, " (LV2 suspended)\n");
	}

	fmt::append(ret, "Priority: %d\n", prio.load().prio);
	fmt::append(ret, "Stack: 0x%x..0x%x\n", stack_addr, stack_addr + stack_size - 1);
	fmt::append(ret, "Joiner: %s\n", joiner.load());

	if (const auto size = cmd_queue.size())
		fmt::append(ret, "Commands: %u\n", size);

	const char* _func = current_function;

	if (_func)
	{
		ret += "In function: ";
		ret += _func;
		ret += '\n';

		for (u32 i = 3; i <= 10; i++)
			if (u64 v = gpr[i]; v != syscall_args[i - 3])
				fmt::append(ret, " ** r%d: 0x%llx\n", i, v);
	}
	else if (is_paused() || is_stopped())
	{
		if (const auto last_func = last_function)
		{
			_func = last_func;
			ret += "Last function: ";
			ret += _func;
			ret += '\n';
		}
	}

	if (const auto _time = start_time)
	{
		fmt::append(ret, "Waiting: %fs\n", (get_guest_system_time() - _time) / 1000000.);
	}
	else
	{
		ret += '\n';
	}

	if (!_func)
	{
		ret += '\n';
	}
}

void ppu_thread::dump_all(std::string& ret) const
{
	cpu_thread::dump_all(ret);

	if (call_history.data.size() > 1)
	{
		ret +=
			"\nCalling History:"
			"\n================";

		fmt::append(ret, "%s", call_history);
	}

	if (syscall_history.data.size() > 1)
	{
		ret +=
			"\nHLE/LV2 History:"
			"\n================";

		fmt::append(ret, "%s", syscall_history);
	}
}

extern thread_local std::string(*g_tls_log_prefix)();

void ppu_thread::cpu_task()
{
	std::fesetround(FE_TONEAREST);

	if (g_cfg.core.set_daz_and_ftz)
	{
		gv_set_zeroing_denormals();
	}
	else
	{
		gv_unset_zeroing_denormals();
	}

	// Execute cmd_queue
	while (cmd64 cmd = cmd_wait())
	{
		const u32 arg = cmd.arg2<u32>(); // 32-bit arg extracted

		switch (auto type = cmd.arg1<ppu_cmd>())
		{
		case ppu_cmd::opcode:
		{
			cmd_pop(), g_fxo->get<ppu_interpreter_rt>().decode(arg)(*this, {arg}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::set_gpr:
		{
			if (arg >= 32)
			{
				fmt::throw_exception("Invalid ppu_cmd::set_gpr arg (0x%x)", arg);
			}

			gpr[arg % 32] = cmd_get(1).as<u64>();
			cmd_pop(1);
			break;
		}
		case ppu_cmd::set_args:
		{
			if (arg > 8)
			{
				fmt::throw_exception("Unsupported ppu_cmd::set_args size (0x%x)", arg);
			}

			for (u32 i = 0; i < arg; i++)
			{
				gpr[i + 3] = cmd_get(1 + i).as<u64>();
			}

			cmd_pop(arg);
			break;
		}
		case ppu_cmd::lle_call:
		{
			const vm::ptr<u32> opd(arg < 32 ? vm::cast(gpr[arg]) : vm::cast(arg));
			cmd_pop(), fast_call(opd[0], opd[1]);
			break;
		}
		case ppu_cmd::entry_call:
		{
			if (const u32 caller_id = start_gate_caller.exchange(0))
			{
				// The caller of sys_ppu_thread_start has higher or equal priority and waits for the exchange above:
				// let it leave the syscall and run its first instructions before this thread starts
				// Bounded, as it may enter another syscall right away (e.g. joining this thread), and ended on suspension, which cannot be acknowledged here
				if (const auto caller = idm::get_unlocked<named_thread<ppu_thread>>(caller_id))
				{
					for (const u64 wait_start = get_system_time(); !is_stopped() && cpu_flag::suspend - state && get_system_time() - wait_start < 1000;)
					{
						const auto caller_state = +caller->state;

						// Cannot run anyway: nothing to wait for
						if (caller_state.all_of(cpu_flag::suspend) || ::is_stopped(caller_state))
						{
							break;
						}

						// Left the syscall: heuristic margin, as the first instructions it runs are not observable
						if (caller_state.none_of(cpu_flag::wait))
						{
							constexpr u64 caller_head_start_us = 10;

							for (const u64 start = get_system_time(); !is_stopped() && cpu_flag::suspend - state && get_system_time() - start < caller_head_start_us;)
							{
								std::this_thread::yield();
							}

							break;
						}

						std::this_thread::yield();
					}
				}
			}

			cmd_pop(), fast_call(entry_func.addr, entry_func.rtoc, true);
			break;
		}
		case ppu_cmd::hle_call:
		{
			cmd_pop(), ::at32(ppu_function_manager::get(), arg)(*this, {arg}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::opd_call:
		{
			const ppu_func_opd_t opd = cmd_get(1).as<ppu_func_opd_t>();
			cmd_pop(1), fast_call(opd.addr, opd.rtoc);
			break;
		}
		case ppu_cmd::ptr_call:
		{
			const ppu_intrp_func_t func = cmd_get(1).as<ppu_intrp_func_t>();
			cmd_pop(1), func(*this, {}, vm::_ptr<u32>(cia - 4), &ppu_ret);
			break;
		}
		case ppu_cmd::cia_call:
		{
			loaded_from_savestate = true;
			cmd_pop(), fast_call(std::exchange(cia, 0), gpr[2], true);
			break;
		}
		case ppu_cmd::initialize:
		{
			cmd_pop();

			ppu_initialize();

			if (Emu.IsStopped())
			{
				return;
			}

			spu_cache::initialize();

#ifdef ARCH_ARM64
			// Flush all cache lines after potentially writing executable code
			asm("ISB");
			asm("DSB ISH");
#endif

			// Wait until the progress dialog is closed.
			// We don't want to open a cell dialog while a native progress dialog is still open.
			while (u32 v = g_progr_ptotal)
			{
				if (Emu.IsStopped())
				{
					return;
				}

				g_progr_ptotal.wait(v);
			}

			g_fxo->get<progress_dialog_workaround>().show_overlay_message_only = true;

			// Sadly we can't postpone initializing guest time because we need to run PPU threads
			// (the farther it's postponed, the less accuracy of guest time has been lost)
			Emu.FixGuestTime();

			// Run SPUs waiting on a syscall (savestates related)
			idm::select<named_thread<spu_thread>>([&](u32, named_thread<spu_thread>& spu)
			{
				if (spu.group && spu.index == spu.group->waiter_spu_index)
				{
					if (std::exchange(spu.stop_flag_removal_protection, false))
					{
						return;
					}

					ensure(spu.state.test_and_reset(cpu_flag::stop));
					spu.state.notify_one();
				}
			});

			// Check if this is the only PPU left to initialize (savestates related)
			if (lv2_obj::is_scheduler_ready())
			{
				if (Emu.IsStarting())
				{
					Emu.FinalizeRunRequest();
				}
			}

			break;
		}
		case ppu_cmd::sleep:
		{
			cmd_pop(), lv2_obj::sleep(*this);
			break;
		}
		case ppu_cmd::reset_stack:
		{
			cmd_pop(), gpr[1] = stack_addr + stack_size - ppu_stack_start_offset;
			break;
		}
		default:
		{
			fmt::throw_exception("Unknown ppu_cmd(0x%x)", static_cast<u32>(type));
		}
		}
	}
}

void ppu_thread::cpu_sleep()
{
	// Clear reservation
	raddr = 0;

	// Setup wait flag and memory flags to relock itself
	state += cpu_flag::wait + cpu_flag::memory;

	if (auto ptr = vm::g_tls_locked)
	{
		ptr->compare_and_swap(this, nullptr);
	}

	hw_sleep_time = 0;
	lv2_obj::awake(this);
}

void ppu_thread::cpu_on_stop()
{
	if (current_function && is_stopped())
	{
		if (start_time)
		{
			ppu_log.warning("'%s' aborted (%fs)", current_function, (get_guest_system_time() - start_time) / 1000000.);
		}
		else
		{
			ppu_log.warning("'%s' aborted", current_function);
		}
	}

	current_function = {};

	// TODO: More conditions
	if (Emu.IsStopped() && g_cfg.core.ppu_debug)
	{
		std::string ret;
		dump_all(ret);
		ppu_log.notice("thread context: %s", ret);
	}

	if (is_stopped())
	{
		if (last_succ == 0 && last_fail == 0 && exec_bytes == 0)
		{
			perf_log.notice("PPU thread perf stats are not available.");
		}
		else
		{
			perf_log.notice("Perf stats for STCX reload: success %u, failure %u", last_succ, last_fail);
			perf_log.notice("Perf stats for instructions: total %u", exec_bytes / 4);
		}
	}
}

void ppu_thread::cpu_wait(bs_t<cpu_flag> old)
{
	// Meanwhile while waiting, notify SPU waiters
	if (u32 addr = res_notify)
	{
		res_notify = 0;
		res_notify_postpone_streak = 0;

		if (res_notify_time + 128 == (vm::reservation_acquire(addr) & -128))
		{
			vm::reservation_notifier_notify(addr, res_notify_time);
		}
	}

	if (old != state)
	{
		return;
	}

	hw_sleep_time = 0;
	state.wait(old);
}

void ppu_thread::exec_task()
{
#ifdef __APPLE__
	// Ensure correct state before executing JIT code
	pthread_jit_write_protect_np(true);
#endif

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
	{
		// HVContext push to allow recursion. This happens with guest callback invocations.
		const auto old_hv_ctx = hv_ctx;

		while (true)
		{
			if (state) [[unlikely]]
			{
				if (check_state())
					break;
			}

#ifdef LLVM_AVAILABLE
			if (const auto dispatch = g_fxo->try_get<ppu_guarded_dispatch_table>(); dispatch &&
				uptr(ppu_read(cia)) == reinterpret_cast<uptr>(ppu_recompiler_fallback_ghc))
			{
				const auto lease = dispatch->acquire(cia);
				if (lease.target)
				{
					// Keep the engine alive through native returns, escapes and callbacks.
					const ppu_guarded_execution executing(cia, lease);
					ppu_gateway_leased(this, lease.target, lease.seg0);
					continue;
				}
				ppu_try_live_refresh(*this);
				// A successful refresh installs a lease, while deferred or unsupported
				// captures leave the original interpreter gateway available.
				if (dispatch->acquire(cia).target)
					continue;
			}
#endif
			ppu_gateway(this);
		}

		// HVContext pop
		hv_ctx = old_hv_ctx;
		return;
	}

	const auto cache = vm::g_exec_addr;
	const auto mem_ = vm::g_base_addr;
	const bool coherent = ppu_coherent_requested();

	while (true)
	{
		if (test_stopped()) [[unlikely]]
		{
			return;
		}

		gv_zeroupper();

		// Execute instruction (may be step; execute only one instruction if state)
		const auto op = reinterpret_cast<be_t<u32>*>(mem_ + u64{cia});
		const auto fn = reinterpret_cast<ppu_intrp_func*>(cache + u64{cia} * 2);
		const u32 word = coherent ? atomic_storage<be_t<u32>>::load(*op) : *op;
		fn->fn(*this, {word}, op, coherent || state ? &ppu_ret : fn + 1);
	}
}

ppu_thread::~ppu_thread()
{
}

ppu_thread::ppu_thread(const ppu_thread_params& param, std::string_view name, u32 _prio, int detached)
	: cpu_thread(idm::last_id<ppu_thread>())
	, stack_size(param.stack_size)
	, stack_addr(param.stack_addr)
	, joiner(detached != 0 ? ppu_join_status::detached : ppu_join_status::joinable)
	, entry_func(param.entry)
	, start_time(get_guest_system_time())
	, is_interrupt_thread(detached < 0)
	, ppu_tname(make_single<std::string>(name))
{
	prio.raw().prio = _prio;

	memset(&hv_ctx, 0, sizeof(hv_ctx));

	gpr[1] = stack_addr + stack_size - ppu_stack_start_offset;

	gpr[13] = param.tls_addr;

	if (detached >= 0)
	{
		// Initialize thread args
		gpr[3] = param.arg0;
		gpr[4] = param.arg1;
	}

	optional_savestate_state = std::make_shared<utils::serial>();

	// Trigger the scheduler
	state += cpu_flag::suspend;

	// Acquire memory passive lock
	state += cpu_flag::memory;

	call_history.data.resize(g_cfg.core.ppu_call_history ? call_history_max_size : 1);
	syscall_history.data.resize(g_cfg.core.ppu_call_history ? syscall_history_max_size : 1);
	syscall_history.count_debug_arguments = static_cast<u32>(g_cfg.core.ppu_call_history ? std::size(syscall_history.data[0].args) : 0);

#ifdef ARCH_ARM64
	// Flush all cache lines after potentially writing executable code
	asm("ISB");
	asm("DSB ISH");
#endif
}

struct disable_precomp_t
{
	atomic_t<bool> disable = false;
};

void vdecEntry(ppu_thread& ppu, u32 vid);

bool ppu_thread::savable() const
{
	if (joiner == ppu_join_status::exited)
	{
		return false;
	}

	if (cia == g_fxo->get<ppu_function_manager>().func_addr(FIND_FUNC(vdecEntry)))
	{
		// Do not attempt to save the state of HLE VDEC threads
		return false;
	}

	return true;
}

void ppu_thread::serialize_common(utils::serial& ar)
{
	[[maybe_unused]] const s32 version = GET_OR_USE_SERIALIZATION_VERSION(ar.is_writing(), ppu);

	ar(gpr, fpr, cr, fpscr.bits, lr, ctr, vrsave, cia, xer, sat, nj, prio.raw().all);

	if (cia % 4 || (cia >> 28) >= 0xCu)
	{
		fmt::throw_exception("Failed to serialize PPU thread ID=0x%x (cia=0x%x, ar=%s)", this->id, cia, ar);
	}

	ar(optional_savestate_state, vr);

	if (!ar.is_writing())
	{
		if (optional_savestate_state->data.empty())
		{
			optional_savestate_state->clear();
		}

		optional_savestate_state->set_reading_state();
	}
}

struct save_lv2_tag
{
	atomic_t<bool> saved = false;
	atomic_t<bool> loaded = false;
};

ppu_thread::ppu_thread(utils::serial& ar)
	: cpu_thread(idm::last_id<ppu_thread>()) // last_id<>() is shown to constructor on serialization
	, stack_size(ar)
	, stack_addr(ar)
	, joiner(ar.pop<ppu_join_status>())
	, entry_func(std::bit_cast<ppu_func_opd_t>(ar.pop<u64>()))
	, is_interrupt_thread(ar)
{
	[[maybe_unused]] const s32 version = GET_SERIALIZATION_VERSION(ppu);

	struct init_pushed
	{
		bool pushed = false;
		atomic_t<u32> inited = false;
	};

	call_history.data.resize(g_cfg.core.ppu_call_history ? call_history_max_size : 1);
	syscall_history.data.resize(g_cfg.core.ppu_call_history ? syscall_history_max_size : 1);
	syscall_history.count_debug_arguments = static_cast<u32>(g_cfg.core.ppu_call_history ? std::size(syscall_history.data[0].args) : 0);

	if (version >= 2 && !g_fxo->get<save_lv2_tag>().loaded.exchange(true))
	{
		ar(lv2_obj::g_priority_order_tag);
	}

	if (version >= 3)
	{
		// Function and module for HLE function relocation
		// TODO: Use it
		ar.pop<std::string>();
		ar.pop<std::string>();
	}

	serialize_common(ar);

	// Restore jm_mask
	jm_mask = nj ? 0x7F800000 : 0x7fff'ffff;

	auto queue_intr_entry = [&]()
	{
		if (is_interrupt_thread)
		{
			void ppu_interrupt_thread_entry(ppu_thread&, ppu_opcode_t, be_t<u32>*, struct ppu_intrp_func*);

			cmd_list
			({
				{ ppu_cmd::ptr_call, 0 },
				std::bit_cast<u64>(&ppu_interrupt_thread_entry)
			});
		}
	};

	const u32 status = ar.pop<u32>();

	switch (status)
	{
	case PPU_THREAD_STATUS_IDLE:
	{
		stop_flag_removal_protection = true;
		break;
	}
	case PPU_THREAD_STATUS_RUNNABLE:
	case PPU_THREAD_STATUS_ONPROC:
	{
		if (version >= 2)
		{
			const u32 order = ar.pop<u32>();

			struct awake_pushed
			{
				bool pushed = false;
				shared_mutex dummy;
				std::map<u32, ppu_thread*> awake_ppus;
			};

			g_fxo->get<awake_pushed>().awake_ppus[order] = this;

			if (!std::exchange(g_fxo->get<awake_pushed>().pushed, true))
			{
				Emu.PostponeInitCode([this]()
				{
					u32 prev = umax;

					for (auto ppu : g_fxo->get<awake_pushed>().awake_ppus)
					{
						ensure(prev + 1 == ppu.first);
						prev = ppu.first;
						lv2_obj::awake(ppu.second);
					}

					g_fxo->get<awake_pushed>().awake_ppus.clear();
				});
			}
		}
		else
		{
			lv2_obj::awake(this);
		}

		[[fallthrough]];
	}
	case PPU_THREAD_STATUS_SLEEP:
	{
		if (std::exchange(g_fxo->get<init_pushed>().pushed, true))
		{
			cmd_list
			({
				{ppu_cmd::ptr_call, 0}, +[](ppu_thread&) -> bool
				{
					while (!Emu.IsStopped() && !g_fxo->get<init_pushed>().inited)
					{
						thread_ctrl::wait_on(g_fxo->get<init_pushed>().inited, 0);
					}
					return false;
				}
			});
		}
		else
		{
			g_fxo->init<disable_precomp_t>();
			g_fxo->get<disable_precomp_t>().disable = true;

			cmd_push({ppu_cmd::initialize, 0});
			cmd_list
			({
				{ppu_cmd::ptr_call, 0}, +[](ppu_thread&) -> bool
				{
					auto& inited = g_fxo->get<init_pushed>().inited;
					inited = 1;
					inited.notify_all();
					return true;
				}
			});
		}

		if (status == PPU_THREAD_STATUS_SLEEP)
		{
			cmd_list
			({
				{ppu_cmd::ptr_call, 0},

				+[](ppu_thread& ppu) -> bool
				{
					const u32 op = vm::read32(ppu.cia);
					const auto& table = g_fxo->get<ppu_interpreter_rt>();
					ppu.loaded_from_savestate = true;
					ppu.prio.raw().preserve_bit = 1;
					table.decode(op)(ppu, {op}, vm::_ptr<u32>(ppu.cia), &ppu_ret);
					ppu.prio.raw().preserve_bit = 0;

					ppu.optional_savestate_state->clear(); // Reset to writing state
					ppu.loaded_from_savestate = false;
					return true;
				}
			});

			lv2_obj::set_future_sleep(this);
		}

		queue_intr_entry();
		cmd_push({ppu_cmd::cia_call, 0});
		break;
	}
	case PPU_THREAD_STATUS_ZOMBIE:
	{
		state += cpu_flag::exit;
		break;
	}
	case PPU_THREAD_STATUS_STOP:
	{
		queue_intr_entry();
		break;
	}
	}

	// Trigger the scheduler
	state += cpu_flag::suspend;
	state += cpu_flag::memory;

	ppu_tname = make_single<std::string>(ar.pop<std::string>());

	ppu_log.notice("Loading PPU Thread [0x%x: %s]: cia=0x%x, state=%s, status=%s", id, *ppu_tname.load(), cia, +state, ppu_thread_status{status});
}

void ppu_thread::save(utils::serial& ar)
{
	// For debugging purposes, load this as soon as this function enters
	const bs_t<cpu_flag> state_flags = state;

	USING_SERIALIZATION_VERSION(ppu);

	const u64 entry = std::bit_cast<u64>(entry_func);

	ppu_join_status _joiner = joiner;
	if (_joiner >= ppu_join_status::max)
	{
		// Joining thread should recover this member properly
		_joiner = ppu_join_status::joinable;
	}

	ar(stack_size, stack_addr, _joiner, entry, is_interrupt_thread);

	const bool is_null = ar.m_file_handler && ar.m_file_handler->is_null();

	if (!is_null && !g_fxo->get<save_lv2_tag>().saved.exchange(true))
	{
		ar(lv2_obj::g_priority_order_tag);
	}

	if (current_module && current_module[0])
	{
		ar(std::string{current_module});
		ar(std::string{last_function});
	}
	else
	{
		ar(std::string{});
		ar(std::string{});
	}

	serialize_common(ar);

	auto [status, order] = lv2_obj::ppu_state(this, false);

	if (status == PPU_THREAD_STATUS_SLEEP && cpu_flag::again - state)
	{
		// Hack for sys_fs
		status = PPU_THREAD_STATUS_RUNNABLE;
	}

	ar(status);

	if (status == PPU_THREAD_STATUS_RUNNABLE || status == PPU_THREAD_STATUS_ONPROC)
	{
		ar(order);
	}

	ar(*ppu_tname.load());

	if (current_module && current_module[0])
	{
		ppu_log.notice("Saving PPU Thread [0x%x: %s]: cia=0x%x, state=%s, statu=%s (at function: %s)", id, *ppu_tname.load(), cia, state_flags, ppu_thread_status{status}, last_function);
	}
	else
	{
		ppu_log.notice("Saving PPU Thread [0x%x: %s]: cia=0x%x, state=%s, statu=%s", id, *ppu_tname.load(), cia, state_flags, ppu_thread_status{status});
	}
}

ppu_thread::thread_name_t::operator std::string() const
{
	std::string thread_name = fmt::format("PPU[0x%x]", _this->id);

	if (const std::string name = *_this->ppu_tname.load(); !name.empty())
	{
		fmt::append(thread_name, " %s", name);
	}

	return thread_name;
}

void ppu_thread::cmd_push(cmd64 cmd)
{
	// Reserve queue space
	const u32 pos = cmd_queue.push_begin();

	// Write single command
	cmd_queue[pos] = cmd;
}

void ppu_thread::cmd_list(std::initializer_list<cmd64> list)
{
	// Reserve queue space
	const u32 pos = cmd_queue.push_begin(static_cast<u32>(list.size()));

	// Write command tail in relaxed manner
	for (u32 i = 1; i < list.size(); i++)
	{
		cmd_queue[pos + i].raw() = list.begin()[i];
	}

	// Write command head after all
	cmd_queue[pos] = *list.begin();
}

void ppu_thread::cmd_pop(u32 count)
{
	// Get current position
	const u32 pos = cmd_queue.peek();

	// Clean command buffer for command tail
	for (u32 i = 1; i <= count; i++)
	{
		cmd_queue[pos + i].raw() = cmd64{};
	}

	// Free
	cmd_queue.pop_end(count + 1);
}

cmd64 ppu_thread::cmd_wait()
{
	while (true)
	{
#ifdef __PROSPERO__
		vm::detail::guest_snapshot_point();
#endif
		if (cmd64 result = cmd_queue[cmd_queue.peek()].exchange(cmd64{}))
		{
#ifdef __PROSPERO__
			vm::detail::guest_snapshot_point(this);
#endif
			return result;
		}

		if (is_stopped())
		{
			return {};
		}

		thread_ctrl::wait_on(cmd_notify, 0);
		cmd_notify = 0;
	}
}

be_t<u64>* ppu_thread::get_stack_arg(s32 i, u64 align)
{
	if (align != 1 && align != 2 && align != 4 && align != 8 && align != 16) fmt::throw_exception("Unsupported alignment: 0x%llx", align);
	return vm::_ptr<u64>(vm::cast((gpr[1] + 0x30 + 0x8 * (i - 1)) & (0 - align)));
}

void ppu_thread::fast_call(u32 addr, u64 rtoc, bool is_thread_entry)
{
	const auto old_cia = cia;
	const auto old_rtoc = gpr[2];
	const auto old_lr = lr;
	const auto old_func = current_function;
	const auto old_fmt = g_tls_log_prefix;

	interrupt_thread_executing = true;
	cia = addr;
	gpr[2] = rtoc;
	lr = g_fxo->get<ppu_function_manager>().func_addr(1, true); // HLE stop address
	current_function = nullptr;

	if (std::exchange(loaded_from_savestate, false))
	{
		lr = old_lr;
	}

	g_tls_log_prefix = []
	{
		const auto _this = static_cast<ppu_thread*>(get_current_cpu_thread());

		static thread_local shared_ptr<std::string> name_cache;

		if (!_this->ppu_tname.is_equal(name_cache)) [[unlikely]]
		{
			_this->ppu_tname.peek_op([&](const shared_ptr<std::string>& ptr)
			{
				if (ptr != name_cache)
				{
					name_cache = ptr;
				}
			});
		}

		const auto cia = _this->cia;

		if (_this->current_function && g_fxo->get<ppu_function_manager>().is_func(cia))
		{
			return fmt::format("PPU[0x%x] Thread (%s) [HLE:0x%08x, LR:0x%08x]", _this->id, *name_cache.get(), cia, _this->lr);
		}

		extern const char* get_prx_name_by_cia(u32 addr);

		if (auto name = get_prx_name_by_cia(cia))
		{
			return fmt::format("PPU[0x%x] Thread (%s) [%s: 0x%08x]", _this->id, *name_cache.get(), name, cia);
		}

		return fmt::format("PPU[0x%x] Thread (%s) [0x%08x]", _this->id, *name_cache.get(), cia);
	};

	auto at_ret = [&]()
	{
		if (old_cia)
		{
			if (state & cpu_flag::again)
			{
				ppu_log.error("HLE callstack savestate is not implemented!");
			}

			cia = old_cia;
			gpr[2] = old_rtoc;
			lr = old_lr;
		}
		else if (state & cpu_flag::ret && cia == g_fxo->get<ppu_function_manager>().func_addr(1, true) + 4 && is_thread_entry)
		{
			std::string ret;
			dump_all(ret);

			ppu_log.error("Returning from the thread entry function! (func=0x%x)", entry_func.addr);
			ppu_log.notice("Thread context: %s", ret);

			lv2_obj::sleep(*this);

			// For savestates
			state += cpu_flag::again;
			std::memcpy(syscall_args, &gpr[3], sizeof(syscall_args));
		}

		if (!old_cia && state & cpu_flag::again)
		{
			// Fixup argument registers and CIA for reloading
			std::memcpy(&gpr[3], syscall_args, sizeof(syscall_args));
			cia -= 4;
		}

		current_function = old_func;
		g_tls_log_prefix = old_fmt;
		state -= cpu_flag::ret;
	};

	exec_task();
	at_ret();
}

std::pair<vm::addr_t, u32> ppu_thread::stack_push(u32 size, u32 align_v)
{
	if (auto cpu = get_current_cpu_thread<ppu_thread>())
	{
		ppu_thread& context = static_cast<ppu_thread&>(*cpu);

		const u32 old_pos = vm::cast(context.gpr[1]);
		context.gpr[1] -= size; // room minimal possible size
		context.gpr[1] &= ~(u64{align_v} - 1); // fix stack alignment

		auto is_stack = [&](u64 addr)
		{
			return addr >= context.stack_addr && addr < context.stack_addr + context.stack_size;
		};

		// TODO: This check does not care about custom stack memory
		if (is_stack(old_pos) != is_stack(context.gpr[1]))
		{
			fmt::throw_exception("Stack overflow (size=0x%x, align=0x%x, SP=0x%llx, stack=*0x%x)", size, align_v, old_pos, context.stack_addr);
		}
		else
		{
			const u32 addr = static_cast<u32>(context.gpr[1]);
			std::memset(vm::base(addr), 0, size);
			return {vm::cast(addr), old_pos - addr};
		}
	}

	fmt::throw_exception("Invalid thread");
}

void ppu_thread::stack_pop_verbose(u32 addr, u32 size) noexcept
{
	if (auto cpu = get_current_cpu_thread<ppu_thread>())
	{
		ppu_thread& context = static_cast<ppu_thread&>(*cpu);

		if (context.gpr[1] != addr)
		{
			ppu_log.error("Stack inconsistency (addr=0x%x, SP=0x%llx, size=0x%x)", addr, context.gpr[1], size);
			return;
		}

		context.gpr[1] += size;
		return;
	}

	ppu_log.error("Invalid thread");
}

extern ppu_intrp_func_t ppu_get_syscall(u64 code);

void ppu_trap(ppu_thread& ppu, u64 addr)
{
	ensure((addr & (~u64{0xffff'ffff} | 0x3)) == 0);
	ppu.cia = static_cast<u32>(addr);

	u32 add = static_cast<u32>(g_cfg.core.stub_ppu_traps) * 4;

	// If stubbing is enabled, check current instruction and the following
	if (!add || !vm::check_addr(ppu.cia, vm::page_executable) || !vm::check_addr(ppu.cia + add, vm::page_executable))
	{
		fmt::throw_exception("PPU Trap! Sometimes tweaking the setting \"Stub PPU Traps\" can be a workaround to this crash.\nBest values depend on game code, if unsure try 1.");
	}

	ppu_log.error("PPU Trap: Stubbing %d instructions %s.", std::abs(static_cast<s32>(add) / 4), add >> 31 ? "backwards" : "forwards");
	ppu.cia += add; // Skip instructions, hope for valid code (interprter may be invoked temporarily)
}

static void ppu_error(ppu_thread& ppu, u64 addr, u32 /*op*/)
{
	ppu.cia = ::narrow<u32>(addr);
	ppu_recompiler_fallback(ppu);
}

static void ppu_check(ppu_thread& ppu, u64 addr)
{
	ppu.cia = ::narrow<u32>(addr);

	if (ppu.test_stopped())
	{
		return;
	}
}

#ifdef LLVM_AVAILABLE
enum class ppu_leaf_operation
{
	add,
	bit_or,
	bit_xor,
};

struct ppu_leaf_effect
{
	ppu_leaf_operation operation;
	u32 source;
	u32 dest;
	u64 immediate;
	bool zero_source;
};

static std::optional<ppu_leaf_effect> ppu_decode_leaf(u32 opcode)
{
	const u32 primary = opcode >> 26;
	const u32 rt = (opcode >> 21) & 31;
	const u32 ra = (opcode >> 16) & 31;
	const auto immediate = static_cast<u16>(opcode);

	switch (primary)
	{
	case 14: // ADDI
	case 15: // ADDIS
		return ppu_leaf_effect{ppu_leaf_operation::add, ra, rt,
			static_cast<u64>(static_cast<s16>(immediate)) << (primary == 15 ? 16 : 0), ra == 0};
	case 24: // ORI
	case 25: // ORIS
	case 26: // XORI
	case 27: // XORIS
		return ppu_leaf_effect{primary < 26 ? ppu_leaf_operation::bit_or : ppu_leaf_operation::bit_xor,
			rt, ra, u64{immediate} << ((primary & 1) ? 16 : 0), false};
	default:
		return std::nullopt;
	}
}

static void ppu_emit_leaf(LLVMModuleRef module, const ppu_leaf_effect& effect)
{
	const auto context = LLVMGetModuleContext(module);
	auto word = LLVMInt64TypeInContext(context);
	const auto function = LLVMAddFunction(module, "ppu_leaf", LLVMFunctionType(word, &word, 1, false));
	const auto builder = LLVMCreateBuilderInContext(context);
	LLVMPositionBuilderAtEnd(builder, LLVMAppendBasicBlockInContext(context, function, "entry"));

	const auto input = effect.zero_source ? LLVMConstInt(word, 0, false) : LLVMGetParam(function, 0);
	const auto immediate = LLVMConstInt(word, effect.immediate, false);
	LLVMValueRef result = nullptr;

	switch (effect.operation)
	{
	case ppu_leaf_operation::add:
		result = LLVMBuildAdd(builder, input, immediate, "result");
		break;
	case ppu_leaf_operation::bit_or:
		result = LLVMBuildOr(builder, input, immediate, "result");
		break;
	case ppu_leaf_operation::bit_xor:
		result = LLVMBuildXor(builder, input, immediate, "result");
		break;
	}

	LLVMBuildRet(builder, result);
	LLVMDisposeBuilder(builder);
}

struct ppu_leaf_code
{
	// Own the LLVM engine and its private code allocation through every call.
	std::unique_ptr<jit_compiler> owner;
	u64 (*entry)(u64);
};

static std::shared_ptr<const ppu_leaf_code> ppu_build_leaf(const ppu_leaf_effect& effect)
{
	auto jit = jit_compiler::create_private(g_cfg.core.llvm_cpu.to_string());
	if (!jit)
		return {};

	auto module = std::make_unique<llvm::Module>("ppu_leaf", jit->get_context());
	module->setTargetTriple(llvm::Triple(jit_compiler::triple1()));
	module->setDataLayout(jit->get_engine().getTargetMachine()->createDataLayout());
	ppu_emit_leaf(llvm::wrap(module.get()), effect);

	std::string error;
	if (!jit->try_add(std::move(module), error) || !jit->try_fin(error))
	{
		ppu_log.warning("LLVM: guarded leaf compilation failed: %s", error);
		return {};
	}

	const auto entry = jit->get("ppu_leaf");
	if (!entry)
		return {};

	return std::make_shared<ppu_leaf_code>(ppu_leaf_code{std::move(jit), reinterpret_cast<u64(*)(u64)>(entry)});
}

class ppu_leaf_cache
{
	struct slot
	{
		std::shared_ptr<const ppu_leaf_code> code;
		u64 generation = 0;
		u32 address = 0;
		u32 opcode = 0;
		bool failed = false;
	};

	std::array<slot, 4> m_slots{};
	std::mutex m_mutex;
	std::atomic<bool> m_building{false};

public:
	std::shared_ptr<const ppu_leaf_code> acquire(u32 address, u32 opcode, const std::optional<ppu_leaf_effect>& effect)
	{
		auto& current = m_slots[(address / 4) % m_slots.size()];
		std::shared_ptr<const ppu_leaf_code> retired;
		u64 generation;

		{
			std::lock_guard lock(m_mutex);
			if (current.address != address || current.opcode != opcode)
			{
				retired = std::move(current.code);
				current = {nullptr, current.generation + 1, address, opcode, false};
			}

			if (current.code || current.failed || !effect || m_building.exchange(true))
				return current.code;

			generation = current.generation;
		}

		struct release_compiler
		{
			std::atomic<bool>& busy;
			~release_compiler() { busy.store(false); }
		} release{m_building};

		retired.reset();
		auto compiled = ppu_build_leaf(*effect);
		std::lock_guard lock(m_mutex);
		if (current.generation != generation)
			return {};

		current.failed = !compiled;
		current.code = compiled;
		return compiled;
	}
};
#endif

static void ppu_stale_instruction(ppu_thread& ppu, u64 addr, u32 opcode)
{
	ppu.cia = ::narrow<u32>(addr);
	if (!ppu.test_stopped())
	{
		// The guard already fetched this instruction. Decode that same word
		// once, then return to dispatch rather than continuing stale code.
#ifdef LLVM_AVAILABLE
		const auto effect = ppu_decode_leaf(opcode);
		const auto code = g_fxo->get<ppu_leaf_cache>().acquire(ppu.cia, opcode, effect);
		if (ppu.test_stopped())
			return;

		if (code)
		{
			const auto input = effect->zero_source ? 0 : ppu.gpr[effect->source];
			ppu.gpr[effect->dest] = code->entry(input);
			ppu.cia += 4;
			return;
		}
#endif
		g_fxo->get<ppu_interpreter_rt>().decode(opcode)(ppu, {opcode}, vm::_ptr<u32>(ppu.cia), &ppu_ret);
	}
}

static void ppu_stale_instruction_link(ppu_thread& ppu, u64 addr, u32 opcode)
{
#ifdef LLVM_AVAILABLE
	// Retire only the generation we entered. The normal fallback executes
	// this instruction before a later dispatcher miss can request a rebuild.
	if (const auto active = ppu_guarded_execution::current; active &&
		g_fxo->get<ppu_guarded_dispatch_table>().invalidate(active->entry_pc, active->lease, !!ppu_decode_leaf(opcode)))
	{
		ppu_log.notice("LLVM: retired guarded PPU generation after live change at 0x%x", addr);
	}
#endif
	ppu_stale_instruction(ppu, addr, opcode);
}

static void ppu_trace(u64 addr)
{
	ppu_log.notice("Trace: 0x%llx", addr);
}

template <typename T>
static T ppu_load_acquire_reservation(ppu_thread& ppu, u32 addr)
{
	perf_meter<"LARX"_u32> perf0;

	// Do not allow stores accessed from the same cache line to past reservation load
	atomic_fence_seq_cst();

	if (addr % sizeof(T))
	{
		fmt::throw_exception("PPU %s: Unaligned address: 0x%08x", sizeof(T) == 4 ? "LWARX" : "LDARX", addr);
	}

	// Always load aligned 64-bit value
	auto& data = vm::_ref<const atomic_be_t<u64>>(addr & -8);
	const u64 size_off = (sizeof(T) * 8) & 63;
	const u64 data_off = (addr & 7) * 8;

	ppu.raddr = addr;

	u32 addr_mask = -1;

	if (const s32 max = g_cfg.core.ppu_128_reservations_loop_max_length)
	{
		// If we use it in HLE it means we want the accurate version
		ppu.use_full_rdata = max < 0 || ppu.current_function || [&]()
		{
			const u32 cia = ppu.cia;

			if ((cia & 0xffff) >= 0x10000u - max * 4)
			{
				// Do not cross 64k boundary
				return false;
			}

			const auto inst = vm::_ptr<const nse_t<u32>>(cia);

			// Search for STWCX or STDCX nearby (LDARX-STWCX and LWARX-STDCX loops will use accurate 128-byte reservations)
			constexpr u32 store_cond = stx::se_storage<u32>::swap(sizeof(T) == 8 ? 0x7C00012D : 0x7C0001AD);
			constexpr u32 mask = stx::se_storage<u32>::swap(0xFC0007FF);

			const auto store_vec = v128::from32p(store_cond);
			const auto mask_vec = v128::from32p(mask);

			s32 i = 2;

			for (const s32 _max = max - 3; i < _max; i += 4)
			{
				const auto _inst = v128::loadu(inst + i) & mask_vec;

				if (!gv_testz(gv_eq32(_inst, store_vec)))
				{
					return false;
				}
			}

			for (; i < max; i++)
			{
				const u32 val = inst[i] & mask;

				if (val == store_cond)
				{
					return false;
				}
			}

			return true;
		}();

		if (ppu.use_full_rdata)
		{
			addr_mask = -128;
		}
	}
	else
	{
		ppu.use_full_rdata = false;
	}

	if (ppu_log.trace && (addr & addr_mask) == (ppu.last_faddr & addr_mask))
	{
		ppu_log.trace(u8"LARX after fail: addr=0x%x, faddr=0x%x, time=%u c", addr, ppu.last_faddr, (perf0.get() - ppu.last_ftsc));
	}

	if ((addr & addr_mask) == (ppu.last_faddr & addr_mask) && (perf0.get() - ppu.last_ftsc) < 600 && (vm::reservation_acquire(addr) & -128) == ppu.last_ftime)
	{
		be_t<u64> rdata;
		std::memcpy(&rdata, &ppu.rdata[addr & 0x78], 8);

		if (rdata == data.load())
		{
			ppu.rtime = ppu.last_ftime;
			ppu.raddr = ppu.last_faddr;
			ppu.last_ftime = 0;
			return static_cast<T>(rdata << data_off >> size_off);
		}

		ppu.last_fail++;
		ppu.last_faddr = 0;
	}
	else
	{
		// Silent failure
		ppu.last_faddr = 0;
	}

	const u32 res_cached = ppu.res_cached;

	if ((addr & -128) == (res_cached & -128))
	{
		// Reload "cached" reservation of previous succeeded conditional store
		// This seems like a hardware feature according to cellSpursAddUrgentCommand function
	}
	else
	{
		ppu.rtime = vm::reservation_acquire(addr) & -128;
	}

	be_t<u64> rdata;

	if (!ppu.use_full_rdata)
	{
		rdata = data.load();

		// Store only 64 bits of reservation data
		std::memcpy(&ppu.rdata[addr & 0x78], &rdata, 8);
	}
	else
	{
		mov_rdata(ppu.rdata, vm::_ref<spu_rdata_t>(addr & -128));
		atomic_fence_acquire();

		// Load relevant 64 bits of reservation data
		std::memcpy(&rdata, &ppu.rdata[addr & 0x78], 8);
	}

	return static_cast<T>(rdata << data_off >> size_off);
}

extern u32 ppu_lwarx(ppu_thread& ppu, u32 addr)
{
	return ppu_load_acquire_reservation<u32>(ppu, addr);
}

extern u64 ppu_ldarx(ppu_thread& ppu, u32 addr)
{
	return ppu_load_acquire_reservation<u64>(ppu, addr);
}

template <typename T>
static bool ppu_store_reservation(ppu_thread& ppu, u32 addr, u64 reg_value)
{
	perf_meter<"STCX"_u32> perf0;

	if (addr % sizeof(T))
	{
		fmt::throw_exception("PPU %s: Unaligned address: 0x%08x", sizeof(T) == 4 ? "STWCX" : "STDCX", addr);
	}

	// Notify breakpoint handler
	vm::write<void>(addr, T{0}, &ppu);

	auto& data = const_cast<atomic_be_t<u64>&>(vm::_ref<atomic_be_t<u64>>(addr & -8));
	auto& res = vm::reservation_acquire(addr);
	const u64 rtime = ppu.rtime;

	be_t<u64> old_data = 0;
	std::memcpy(&old_data, &ppu.rdata[addr & 0x78], sizeof(old_data));
	be_t<u64> new_data = old_data;

	if constexpr (sizeof(T) == sizeof(u32))
	{
		// Rebuild reg_value to be 32-bits of new data and 32-bits of old data
		const be_t<u32> reg32 = static_cast<u32>(reg_value);
		std::memcpy(reinterpret_cast<char*>(&new_data) + (addr & 4), &reg32, sizeof(u32));
	}
	else
	{
		new_data = reg_value;
	}

	// Test if store address is on the same aligned 8-bytes memory as load
	if (const u32 raddr = ppu.raddr; raddr / 8 != addr / 8)
	{
		// If not and it is on the same aligned 128-byte memory, proceed only if 128-byte reservations are enabled
		// In realhw the store address can be at any address of the 128-byte cache line
		if (raddr / 128 != addr / 128 || !ppu.use_full_rdata)
		{
			// Even when the reservation address does not match the target address must be valid
			if (!vm::check_addr(addr, vm::page_writable))
			{
				// Access violate
				data += 0;
			}

			ppu.raddr = 0;
			ppu.res_cached = 0;
			return false;
		}
	}

	if (old_data != data || rtime != (res & -128))
	{
		ppu.raddr = 0;
		ppu.res_cached = 0;
		return false;
	}

	if ([&]()
	{
		if (ppu.use_full_rdata) [[unlikely]]
		{
			auto [_oldd, _ok] = res.fetch_op([&](u64& r)
			{
				if ((r & -128) != rtime || (r & 127))
				{
					return false;
				}

				r += vm::rsrv_unique_lock;
				return true;
			});

			if (!_ok)
			{
				// Already locked or updated: give up
				return false;
			}

			// Align address: we do not need the lower 7 bits anymore
			addr &= -128;

			// Cache line data
			//auto& cline_data = vm::_ref<spu_rdata_t>(addr);

			data += 0;
			auto range_lock = vm::alloc_range_lock();
			bool success = false;
			{
				ppu.state += cpu_flag::wait; // for vm::writer_lock
				rsx::reservation_lock rsx_lock(addr, 128);

				auto& super_data = *vm::get_super_ptr<spu_rdata_t>(addr);
				success = [&]()
				{
					// Full lock (heavyweight)
					// TODO: vm::check_addr
					vm::writer_lock lock(addr, range_lock);

					if (cmp_rdata(ppu.rdata, super_data))
					{
						data.release(new_data);
						res += 64;
						return true;
					}

					res -= 64;
					return false;
				}();
			}
			vm::free_range_lock(range_lock);

			static_cast<void>(ppu.test_stopped());
			return success;
		}

		if (new_data == old_data)
		{
			ppu.last_faddr = 0;
			return res.compare_and_swap_test(rtime, rtime + 128);
		}

		// Aligned 8-byte reservations will be used here
		addr &= -8;

		const u64 lock_bits = vm::rsrv_unique_lock;

		auto [_oldd, _ok] = res.fetch_op([&](u64& r)
		{
			if ((r & -128) != rtime || (r & 127))
			{
				return false;
			}

			r += lock_bits;
			return true;
		});

		// Give up if reservation has been locked or updated
		if (!_ok)
		{
			ppu.last_faddr = 0;
			return false;
		}

		// Store previous value in old_data on failure
		if (data.compare_exchange(old_data, new_data))
		{
			res += 128 - lock_bits;
			return true;
		}

		const u64 old_rtime = res.fetch_sub(lock_bits);

		// TODO: disabled with this setting on, since it's dangerous to mix
		if (!g_cfg.core.ppu_128_reservations_loop_max_length)
		{
			// Store old_data on failure
			if (ppu.last_faddr == addr)
			{
				ppu.last_fail++;
			}

			ppu.last_faddr = addr;
			ppu.last_ftime = old_rtime & -128;
			ppu.last_ftsc = utils::get_tsc();
			std::memcpy(&ppu.rdata[addr & 0x78], &old_data, 8);
		}

		return false;
	}())
	{
		extern atomic_t<u32> liblv2_begin, liblv2_end;

		u32 notify = ppu.res_notify;

		// Avoid notifications from lwmutex or sys_spinlock
		const bool is_liblv2_or_null = (ppu.cia >= liblv2_begin && ppu.cia < liblv2_end);

		if (!is_liblv2_or_null)
		{
			// Try to postpone notification to when PPU is asleep or join notifications on the same address
			// This also optimizes a mutex - won't notify after lock is aqcuired (prolonging the critical section duration), only notifies on unlock
			const u32 count = vm::reservation_notifier_count(addr, rtime);

			switch (count)
			{
			case 0:
			{
				// Nothing to do
				break;
			}
			case 1:
			{
				// Postpone notifications if there is no pending one OR if there is likely a complex operation on reservation going on
				// Which consists of multiple used addresses
				if (ppu.res_notify_postpone_streak <= 4)
				{
					if (!notify || ((notify & -128) == (addr & -128) && new_data != old_data))
					{
						ppu.res_notify = addr;
						ppu.res_notify_time = rtime;
						ppu.res_notify_postpone_streak++;
						notify = 0;
						break;
					}
				}

				// Notify both
				[[fallthrough]];
			}
			default:
			{
				if (cpu_flag::wait - ppu.state)
				{
					ppu.state += cpu_flag::wait;
				}

				vm::reservation_notifier_notify(addr, rtime);
				break;
			}
			}
		}

		if (notify)
		{
			if (auto waiter = vm::reservation_notifier_notify(notify, ppu.res_notify_time, true))
			{
				ppu.state += cpu_flag::wait;
				waiter->notify_all();
			}

			ppu.res_notify = 0;
			ppu.res_notify_postpone_streak = 0;
		}

		static_cast<void>(ppu.test_stopped());

		if (addr == ppu.last_faddr)
		{
			ppu.last_succ++;
		}

		ppu.last_faddr = 0;
		ppu.res_cached = ppu.raddr;
		ppu.raddr = 0;
		return true;
	}

	const u32 notify = ppu.res_notify;

	// Do not risk postponing too much (because this is probably an indefinite loop)
	// And on failure it has some time to do something else
	if (notify && ((addr ^ notify) & -128))
	{
		if (auto waiter = vm::reservation_notifier_notify(notify, ppu.res_notify_time, true))
		{
			ppu.state += cpu_flag::wait;
			waiter->notify_all();
			static_cast<void>(ppu.test_stopped());
		}

		ppu.res_notify = 0;
		ppu.res_notify_postpone_streak = 0;
	}

	ppu.raddr = 0;
	ppu.res_cached = 0;
	return false;
}

extern bool ppu_stwcx(ppu_thread& ppu, u32 addr, u32 reg_value)
{
	return ppu_store_reservation<u32>(ppu, addr, reg_value);
}

extern bool ppu_stdcx(ppu_thread& ppu, u32 addr, u64 reg_value)
{
	return ppu_store_reservation<u64>(ppu, addr, reg_value);
}

struct jit_core_allocator
{
	const s16 thread_count = g_cfg.core.llvm_threads ? std::min<s32>(g_cfg.core.llvm_threads, limit()) : limit();

	// Initialize global semaphore with the max number of threads
	::semaphore<0x7fff> sem{std::max<s16>(thread_count, 1)};

	static s16 limit()
	{
		return static_cast<s16>(std::min<s32>(0x7fff, utils::get_thread_count()));
	}
};

#ifdef LLVM_AVAILABLE
namespace
{
	// Compiled PPU module info
	struct jit_module
	{
		std::mutex link_mutex;
		std::vector<void(*)(u8*, u64)> symbol_resolvers;
		std::vector<std::shared_ptr<jit_compiler>> pjit;
		bool init = false;
	};

	struct jit_module_manager
	{
		struct bucket_t
		{
			shared_mutex mutex;
			std::unordered_map<std::string, std::shared_ptr<jit_module>> map;
		};

		std::array<bucket_t, 256> buckets;

		bucket_t& get_bucket(std::string_view sv)
		{
			const std::string& cache_path = fs::get_cache_dir();
	
			if (sv.starts_with(cache_path))
			{
				sv = sv.substr(cache_path.size());
			}

			const usz hash = rpcs3::hash_array(sv.data(), sv.size());

			usz final_index = 0;

			for  (usz i = 0; i < sizeof(hash); i++)
			{
				final_index ^= (hash >> (i * 8)) % 256;
			}

			final_index ^= sv.size();
			return buckets[final_index % std::size(buckets)];
		}

		std::shared_ptr<jit_module> get(const std::string& name)
		{
			bucket_t& bucket = get_bucket(name);
			std::lock_guard lock(bucket.mutex);
			if (const auto found = bucket.map.find(name); found != bucket.map.end())
				return found->second;
			return bucket.map.emplace(name, std::make_shared<jit_module>()).first->second;
		}

		void remove(const std::string& name) noexcept
		{
			bucket_t& bucket = get_bucket(name);

			std::shared_ptr<jit_module> to_destroy;

			std::lock_guard lock(bucket.mutex);
			const auto found = bucket.map.find(name);

			if (found == bucket.map.end()) [[unlikely]]
			{
				ppu_log.error("Failed to remove module %s", name);

				for (auto& buck : buckets)
				{
					for (auto& mod : buck.map)
					{
						ppu_log.notice("But there is module %s", mod.first);
					}
				}

				return;
			}

			to_destroy = std::move(found->second);

			bucket.map.erase(found);
		}

		jit_module_manager& operator=(thread_state s) noexcept
		{
			if (s == thread_state::destroying_context && !ppu_llvm_opcode_guard_enabled())
			{
				for (auto& buck : buckets)
				{
					for (auto& mod : buck.map)
					{
						for (auto& jit : mod.second->pjit)
						{
							*jit = s;
						}
					}
				}
			}

			return *this;
		}
	};
}
#endif

namespace
{
	// Read-only file view starting with specified offset (for MSELF)
	struct file_view : fs::file_base
	{
		const fs::file m_storage;
		const fs::file& m_file;
		const u64 m_off;
		const u64 m_max_size;
		u64 m_pos;

		explicit file_view(const fs::file& _file, u64 offset, u64 max_size) noexcept
			: m_storage(fs::file())
			, m_file(_file)
			, m_off(offset)
			, m_max_size(max_size)
			, m_pos(0)
		{
		}

		explicit file_view(fs::file&& _file, u64 offset, u64 max_size) noexcept
			: m_storage(std::move(_file))
			, m_file(m_storage)
			, m_off(offset)
			, m_max_size(max_size)
			, m_pos(0)
		{
		}

		~file_view() override
		{
		}

		fs::stat_t get_stat() override
		{
			fs::stat_t stat = m_file.get_stat();
			stat.size = std::min<u64>(utils::sub_saturate<u64>(stat.size, m_off), m_max_size);
			stat.is_writable = false;
			return stat;
		}

		bool trunc(u64) override
		{
			return false;
		}

		u64 read(void* buffer, u64 size) override
		{
			const u64 result = file_view::read_at(m_pos, buffer, size);
			m_pos += result;
			return result;
		}

		u64 read_at(u64 offset, void* buffer, u64 size) override
		{
			return m_file.read_at(offset + m_off, buffer, std::min<u64>(size, utils::sub_saturate<u64>(m_max_size, offset)));
		}

		u64 write(const void*, u64) override
		{
			return 0;
		}

		u64 seek(s64 offset, fs::seek_mode whence) override
		{
			const s64 new_pos =
				whence == fs::seek_set ? offset :
				whence == fs::seek_cur ? offset + m_pos :
				whence == fs::seek_end ? offset + size() : -1;

			if (new_pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return -1;
			}

			m_pos = new_pos;
			return m_pos;
		}

		u64 size() override
		{
			return std::min<u64>(utils::sub_saturate<u64>(m_file.size(), m_off), m_max_size);
		}
	};
}

extern fs::file make_file_view(const fs::file& _file, u64 offset, u64 max_size = umax)
{
	fs::file file;
	file.reset(std::make_unique<file_view>(_file, offset, max_size));
	return file;
}

extern fs::file make_file_view(fs::file&& _file, u64 offset, u64 max_size = umax)
{
	fs::file file;
	file.reset(std::make_unique<file_view>(std::move(_file), offset, max_size));
	return file;
}

extern void ppu_finalize(const ppu_module<lv2_obj>& info, bool force_mem_release)
{
	if (info.segs.empty())
	{
		// HLEd modules
		return;
	}

	if (!force_mem_release && info.name.empty())
	{
		// Don't remove main module from memory
		return;
	}

	if (!force_mem_release && Emu.GetCat() == "1P")
	{
		return;
	}

	const bool may_be_elf = fmt::to_lower(info.path.substr(std::max<usz>(info.path.size(), 3) - 3)) != "prx";

	const std::string dev_flash = vfs::get("/dev_flash/");

	if (!may_be_elf)
	{
		if (!force_mem_release && info.path.starts_with(dev_flash + "sys/external/"))
		{
			// Don't remove dev_flash prx from memory
			return;
		}
	}

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		return;
	}

	// Get cache path for this executable
	std::string cache_path = rpcs3::utils::get_cache_dir(info.path);

	// Add PPU hash and filename
	fmt::append(cache_path, "ppu-%s-%s/", fmt::base57(info.sha1), info.path.substr(info.path.find_last_of('/') + 1));

#ifdef LLVM_AVAILABLE
	g_fxo->get<jit_module_manager>().remove(cache_path + "_" + std::to_string(std::bit_cast<usz>(info.segs[0].ptr)));
#endif
}

extern void ppu_precompile(std::vector<std::string>& dir_queue, std::vector<ppu_module<lv2_obj>*>* loaded_modules, bool is_fast_compilation)
{
	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		return;
	}

	if (auto dis = g_fxo->try_get<disable_precomp_t>(); dis && dis->disable)
	{
		return;
	}

	std::optional<scoped_progress_dialog> progress_dialog(std::in_place, get_localized_string(localized_string_id::PROGRESS_DIALOG_SCANNING_PPU_EXECUTABLE));

	// Make sure we only have one '/' at the end and remove duplicates.
	for (std::string& dir : dir_queue)
	{
		while (dir.back() == '/' || dir.back() == '\\')
			dir.pop_back();
		dir += '/';
	}

	std::sort(dir_queue.begin(), dir_queue.end());
	dir_queue.erase(std::unique(dir_queue.begin(), dir_queue.end()), dir_queue.end());

	const std::string firmware_sprx_path = vfs::get("/dev_flash/sys/external/");

	struct file_info
	{
		std::string path;
		u64 offset;
		u64 file_size;

		file_info() noexcept = default;

		file_info(std::string _path, u64 offs, u64 size) noexcept
			: path(std::move(_path))
			, offset(offs)
			, file_size(size)
		{
		}
	};

	std::vector<file_info> file_queue;
	file_queue.reserve(2000);

	// Find all .sprx files recursively
	for (usz i = 0; i < dir_queue.size(); i++)
	{
		if (Emu.IsStopped())
		{
			file_queue.clear();
			break;
		}

		ppu_log.notice("Scanning directory: %s", dir_queue[i]);

		for (auto&& entry : fs::dir(dir_queue[i]))
		{
			if (Emu.IsStopped())
			{
				file_queue.clear();
				break;
			}

			if (entry.is_directory)
			{
				if (entry.name != "." && entry.name != "..")
				{
					dir_queue.emplace_back(dir_queue[i] + entry.name + '/');
				}

				continue;
			}

			// SCE header size
			if (entry.size <= 0x20)
			{
				continue;
			}

			std::string upper = fmt::to_upper(entry.name);

			// Skip already loaded modules or HLEd ones
			auto is_ignored = [&](s64 /*offset*/) -> bool
			{
				if (dir_queue[i] != firmware_sprx_path)
				{
					return false;
				}

				if (loaded_modules)
				{
					if (std::any_of(loaded_modules->begin(), loaded_modules->end(), [&](ppu_module<lv2_obj>* obj)
					{
						return obj->name == entry.name;
					}))
					{
						return true;
					}
				}

				if (g_cfg.core.libraries_control.get_set().count(entry.name + ":lle"))
				{
					// Force LLE
					return false;
				}
				else if (g_cfg.core.libraries_control.get_set().count(entry.name + ":hle"))
				{
					// Force HLE
					return true;
				}

				extern const std::map<std::string_view, int> g_prx_list;

				// Use list
				return g_prx_list.count(entry.name) && ::at32(g_prx_list, entry.name) != 0;
			};

			// Check PRX filename
			if (upper.ends_with(".PRX") || (upper.ends_with(".SPRX") && entry.name != "libfs_utility_init.sprx"sv))
			{
				if (is_ignored(0))
				{
					continue;
				}

				// Get full path
				file_queue.emplace_back(dir_queue[i] + entry.name, 0, entry.size);
				continue;
			}

			// Check ELF filename
			if ((upper.ends_with(".ELF") || upper.ends_with(".SELF")) && Emu.GetBoot() != dir_queue[i] + entry.name)
			{
				// Get full path
				file_queue.emplace_back(dir_queue[i] + entry.name, 0, entry.size);
				continue;
			}

			// Check .mself filename
			if (upper.ends_with(".MSELF"))
			{
				if (fs::file mself{dir_queue[i] + entry.name})
				{
					mself_header hdr{};

					if (mself.read(hdr) && hdr.get_count(mself.size()))
					{
						std::set<u64> offs;

						for (u32 j = 0; j < hdr.count; j++)
						{
							mself_record rec{};

							if (mself.read(rec) && rec.get_pos(mself.size()))
							{
								if (rec.size <= 0x20)
								{
									continue;
								}

								if (!offs.emplace(rec.off).second)
								{
									// Duplicate
									continue;
								}

								// Read characters safely
								std::string name(sizeof(rec.name), '\0');

								std::memcpy(name.data(), rec.name, name.size());
								name = std::string(name.c_str());

								upper = fmt::to_upper(name);

								if (upper.find(".SPRX") != umax || upper.find(".PRX") != umax)
								{
									// .sprx inside .mself found
									file_queue.emplace_back(dir_queue[i] + entry.name, rec.off, rec.size);
									continue;
								}

								if (upper.find(".SELF") != umax || upper.find(".ELF") != umax)
								{
									// .self inside .mself found
									file_queue.emplace_back(dir_queue[i] + entry.name, rec.off, rec.size);
									continue;
								}
							}
							else
							{
								ppu_log.error("MSELF file is possibly truncated");
								break;
							}
						}
					}
				}
			}
		}
	}

	g_progr_ftotal += ::size32(file_queue);

	u64 total_files_size = 0;

	for (const file_info& info : file_queue)
	{
		total_files_size += info.file_size;
	}

	g_progr_ftotal_bits += total_files_size;

	*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_COMPILING_PPU_MODULES);

	atomic_t<usz> fnext = 0;

	lf_queue<file_info> possible_exec_file_paths;

	// Allow to allocate 2000 times the size of each file for the use of LLVM
	// This works very nicely with Metal Gear Solid 4 for example:
	// 2 7MB overlay files -> 14GB
	// The growth in memory requirements of LLVM is not linear with file size of course
	// But these estimates should hopefully protect RPCS3 in the coming years
	// Especially when thread count is on the rise with each CPU generation
	atomic_t<u32> file_size_limit = static_cast<u32>(std::clamp<u64>(utils::aligned_div<u64>(utils::get_total_memory(), 2000), 65536, u32{umax}));

	const u32 software_thread_limit = std::min<u32>(g_cfg.core.llvm_threads ? g_cfg.core.llvm_threads : u32{umax}, ::size32(file_queue));
	const u32 cpu_thread_limit = utils::get_thread_count() > 8u ? std::max<u32>(utils::get_thread_count(), 2) - 1 : utils::get_thread_count(); // One LLVM thread less

	std::vector<u128> decrypt_klics;

	if (loaded_modules)
	{
		for (auto mod : *loaded_modules)
		{
			for (const auto& [stub, data_vec] : mod->stub_addr_to_constant_state_of_registers)
			{
				if (decrypt_klics.size() >= 4u)
				{
					break;
				}

				for (const auto& [reg_mask, constant_value] : data_vec)
				{
					if (decrypt_klics.size() >= 4u)
					{
						break;
					}

					if (constant_value > u32{umax})
					{
						continue;
					}

					// R3 - first argument
					if (reg_mask.mask & (1u << 3))
					{
						// Sizeof KLIC
						if (auto klic_ptr = mod->get_ptr<const u8>(static_cast<u32>(constant_value), 16))
						{
							// Try to read from that address
							if (const u128 klic_value = read_from_ptr_unsafe<u128>(klic_ptr))
							{
								if (std::ranges::none_of(decrypt_klics, FN(std::memcmp(&x, &klic_value, 16) == 0)))
								{
									decrypt_klics.emplace_back(klic_value);
								}
							}
						}
					}
				}
			}
		}
	}

	named_thread_group workers("SPRX Worker ", std::min<u32>(software_thread_limit, cpu_thread_limit), [&]
	{
		jit_write_guard jit_guard;

		// Set low priority
		thread_ctrl::scoped_priority low_prio(-1);
		u32 inc_fdone = 1;
		u32 restore_mem = 0;

		for (usz func_i = fnext++; func_i < file_queue.size(); func_i = fnext++, g_progr_fdone += std::exchange(inc_fdone, 1))
		{
			if (Emu.IsStopped())
			{
				continue;
			}

			if (restore_mem)
			{
				if (!file_size_limit.fetch_add(restore_mem))
				{
					file_size_limit.notify_all();
				}

				restore_mem = 0;
			}

			auto& [path, offset, file_size] = file_queue[func_i];

			ppu_log.notice("Trying to load: %s", path);

			// Load MSELF, SPRX or SELF
			fs::file src{path};

			if (!src)
			{
				ppu_log.error("Failed to open '%s' (%s)", path, fs::g_tls_error);
				continue;
			}

			if (u64 off = offset)
			{
				// Adjust offset for MSELF
				src = make_file_view(std::move(src), offset, file_size);

				// Adjust path for MSELF too
				fmt::append(path, "_x%x", off);
			}

			for (usz i = 0;; i++)
			{
				if (i > decrypt_klics.size())
				{
					src.close();
					break;
				}

				// Some files may fail to decrypt due to the lack of klic
				u128 key = i == decrypt_klics.size() ? u128{} : decrypt_klics[i];

				if (auto result = decrypt_self(src, i == decrypt_klics.size() ? nullptr : reinterpret_cast<const u8*>(&key)))
				{
					src = std::move(result);
					break;
				}
			}

			if (!src && !Emu.klic.empty() && src.open(path))
			{
				src = decrypt_self(src, reinterpret_cast<u8*>(&Emu.klic[0]));

				if (src)
				{
					ppu_log.error("Possible missed KLIC for precompilation of '%s', please report to developers.", path);

					// Ignore executables larger than 500KB to prevent a long pause on exitspawn
					if (src.size() >= 500000)
					{
						g_progr_ftotal_bits -= file_size;

						continue;
					}
				}
			}

			if (!src)
			{
				ppu_log.notice("Failed to decrypt '%s'", path);

				g_progr_ftotal_bits -= file_size;

				continue;
			}

			auto wait_for_memory = [&]() -> bool
			{
				// Try not to process too many files at once because it seems to reduce performance and cause RAM shortages
				// Concurrently compiling more OVL or huge PRX files does not have much theoretical benefit
				while (!file_size_limit.fetch_op([&](u32& value)
				{
					if (value)
					{
						// Allow at least one file, make 0 the "memory unavailable" sign value for atomic waiting efficiency
						const u32 new_val = static_cast<u32>(utils::sub_saturate<u64>(value, file_size));
						restore_mem = value - new_val;
						value = new_val;
						return true;
					}

					// Resort to waiting
					restore_mem = 0;
					return false;
				}).second)
				{
					// Wait until not 0
					file_size_limit.wait(0);
				}

				if (Emu.IsStopped())
				{
					return false;
				}

				return true;
			};

			elf_error prx_err{}, ovl_err{};

			if (ppu_prx_object obj = src; (prx_err = obj, obj == elf_error::ok))
			{
				if (!wait_for_memory())
				{
					// Emulation stopped
					continue;
				}

				std::shared_ptr<const ppu_private_compile_image> analysed_image;
				if (auto prx = ppu_load_prx(obj, true, path, offset, nullptr,
					ppu_llvm_opcode_guard_enabled() ? &analysed_image : nullptr))
				{
					obj.clear(), src.close(); // Clear decrypted file and elf object memory
					ppu_initialize_image(*prx, false, file_size, true, analysed_image.get());
					ppu_finalize(*prx, true);
					continue;
				}

				// Log error
				prx_err = elf_error::header_type;
			}

			if (ppu_exec_object obj = src; (ovl_err = obj, obj == elf_error::ok))
			{
				while (ovl_err == elf_error::ok)
				{
					if (Emu.IsStopped())
					{
						break;
					}

					const auto [ovlm, error] = ppu_load_overlay(obj, true, path, offset);

					if (error)
					{
						if (error == CELL_CANCEL + 0u)
						{
							// Emulation stopped
							break;
						}

						// Abort
						ovl_err = elf_error::header_type;
						break;
					}

					if (is_fast_compilation)
					{
						// Skip overlays in fast mode
						break;
					}

					if (!wait_for_memory())
					{
						// Emulation stopped
						break;
					}

					std::shared_ptr<const ppu_private_compile_image> analysed_image;
					// Participate in thread execution limitation (takes a long time)
					const auto analyse = [&]
					{
						std::lock_guard lock(g_fxo->get<jit_core_allocator>().sem);
						if (ppu_llvm_opcode_guard_enabled())
						{
							analysed_image = ppu_analyse_private_image(*ovlm, ovlm->entry, ovlm->seg0_code_end);
							return !!analysed_image;
						}
						return ovlm->analyse(0, ovlm->entry, ovlm->seg0_code_end, ovlm->applied_patches, {}, [] { return Emu.IsStopped(); });
					};
					if (!analyse())
					{
						// Emulation stopped
						break;
					}

					obj.clear(), src.close(); // Clear decrypted file and elf object memory
					ppu_initialize_image(*ovlm, false, file_size, true, analysed_image.get());
					ppu_finalize(*ovlm, true);
					break;
				}

				if (ovl_err == elf_error::ok)
				{
					continue;
				}
			}

			ppu_log.notice("Failed to precompile '%s' (prx: %s, ovl: %s): Attempting compilation as executable file", path, prx_err, ovl_err);
			possible_exec_file_paths.push(path, offset, file_size);
			inc_fdone = 0;
		}

		if (restore_mem)
		{
			if (!file_size_limit.fetch_add(restore_mem))
			{
				file_size_limit.notify_all();
			}
		}
	});

	// Join every thread
	workers.join();

	named_thread exec_worker("PPU Exec Worker", [&]
	{
		if (!possible_exec_file_paths)
		{
			return;
		}

		// Set low priority
		thread_ctrl::scoped_priority low_prio(-1);

		auto slice = possible_exec_file_paths.pop_all();

		auto main_module = std::move(g_fxo->get<main_ppu_module<lv2_obj>>());

		for (; slice; slice.pop_front(), g_progr_fdone++)
		{
			if (Emu.IsStopped())
			{
				continue;
			}

			const auto& [path, _, file_size] = *slice;

			ppu_log.notice("Trying to load as executable: %s", path);

			// Load SELF
			fs::file src{path};

			if (!src)
			{
				ppu_log.error("Failed to open '%s' (%s)", path, fs::g_tls_error);
				continue;
			}

			for (usz i = 0;; i++)
			{
				if (i > decrypt_klics.size())
				{
					src.close();
					break;
				}

				// Some files may fail to decrypt due to the lack of klic
				u128 key = i == decrypt_klics.size() ? u128{} : decrypt_klics[i];

				if (auto result = decrypt_self(src, i == decrypt_klics.size() ? nullptr : reinterpret_cast<const u8*>(&key)))
				{
					src = std::move(result);
					break;
				}
			}

			if (!src && !Emu.klic.empty() && src.open(path))
			{
				src = decrypt_self(src, reinterpret_cast<u8*>(&Emu.klic[0]));

				if (src)
				{
					ppu_log.error("Possible missed KLIC for precompilation of '%s', please report to developers.", path);
				}
			}

			if (!src)
			{
				ppu_log.notice("Failed to decrypt '%s'", path);

				g_progr_ftotal_bits -= file_size;

				continue;
			}

			elf_error exec_err{};

			if (ppu_exec_object obj = src; (exec_err = obj, obj == elf_error::ok))
			{
				while (exec_err == elf_error::ok)
				{
					main_ppu_module<lv2_obj>& _main = g_fxo->get<main_ppu_module<lv2_obj>>();
					_main = {};

					auto current_cache = std::move(g_fxo->get<spu_cache>());

					if (!ppu_load_exec(obj, true, path))
					{
						// Abort
						exec_err = elf_error::header_type;
						break;
					}

					if (std::memcmp(main_module.sha1, _main.sha1, sizeof(_main.sha1)) == 0)
					{
						g_fxo->get<spu_cache>() = std::move(current_cache);
						break;
					}

					std::shared_ptr<const ppu_private_compile_image> analysed_image;
					const bool analysed = ppu_llvm_opcode_guard_enabled()
						? !!(analysed_image = ppu_analyse_private_image(_main, _main.elf_entry, _main.seg0_code_end))
						: _main.analyse(0, _main.elf_entry, _main.seg0_code_end, _main.applied_patches, {}, [] { return Emu.IsStopped(); });
					if (!analysed)
					{
						g_fxo->get<spu_cache>() = std::move(current_cache);
						break;
					}

					obj.clear(), src.close(); // Clear decrypted file and elf object memory

					_main.name = ' '; // Make ppu_finalize work
					Emu.ConfigurePPUCache();
					ppu_initialize_image(_main, false, file_size, true, analysed_image.get());
					spu_cache::initialize(false);
					ppu_finalize(_main, true);
					_main = {};
					g_fxo->get<spu_cache>() = std::move(current_cache);
					break;
				}

				if (exec_err == elf_error::ok)
				{
					continue;
				}
			}

			ppu_log.notice("Failed to precompile '%s' as executable (%s)", path, exec_err);
		}

		g_fxo->get<main_ppu_module<lv2_obj>>() = std::move(main_module);
		g_fxo->get<spu_cache>().collect_funcs_to_precompile = true;
		Emu.ConfigurePPUCache();
	});

	exec_worker();
}

// Compile each startup calloc helper after validating its reachable instructions.
static void ppu_initialize_patch_helpers()
{
	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm || !g_fxo->is_init<ppu_patch_block_registry_t>())
	{
		return;
	}

	const auto& ranges = g_fxo->get<ppu_patch_block_registry_t>().code_ranges;

	for (const auto& [start, size, patch] : ranges)
	{
		if (Emu.IsStopped())
		{
			return;
		}

		if (!size || start % 4 || size % 4 || u64(start) + size > u32{umax} ||
			!vm::check_addr(start, vm::page_executable, size))
		{
			continue;
		}

		const u32 end = start + size;
		enum : u8 { entry = 1, reachable = 2, exit = 4, hook = 8, link = 16 };
		struct instruction
		{
			u32 target = 0;
			u8 flags = 0;
		};
		std::vector<instruction> instructions(size / 4);

		if (g_fxo->is_init<ppu_far_jumps_t>())
		{
			auto& jumps = g_fxo->get<ppu_far_jumps_t>();
			reader_lock lock(jumps.mutex);

			for (auto it = jumps.vals.lower_bound(start); it != jumps.vals.end() && it->first < end; ++it)
			{
				const auto& jump = it->second;
				const bool direct = !jump.with_toc && jump.module_name.empty();
				auto& inst = instructions[(it->first - start) / 4];
				inst.target = direct ? jump.target : u32{umax};
				inst.flags = hook | ((jump.link || !direct) ? link : 0);
			}
		}

		std::vector<u32> pending;

		auto enqueue = [&](u32 addr)
		{
			if (addr >= start && addr < end && addr % 4 == 0 && !(instructions[(addr - start) / 4].flags & entry))
			{
				instructions[(addr - start) / 4].flags |= entry;
				pending.emplace_back(addr);
			}
		};

		enqueue(start);

		for (usz i = 0; i < pending.size(); i++)
		{
			for (u32 pc = pending[i]; pc < end; pc += 4)
			{
				auto& inst = instructions[(pc - start) / 4];
				if (inst.flags & hook)
				{
					enqueue(inst.target);

					if (inst.flags & link)
					{
						enqueue(pc + 4);
					}

					break;
				}

				const ppu_opcode_t op{vm::read32(pc)};
				const auto type = g_ppu_itype.decode(op.opcode);

				// calloc helpers must use instructions supported by the LLVM translator.
				switch (type)
				{
				case ppu_itype::SC:
					if (op.opcode == ppu_instructions::SC(0))
					{
						break;
					}
					[[fallthrough]];
				case ppu_itype::UNK:
				case ppu_itype::ECIWX:
				case ppu_itype::ECOWX:
				case ppu_itype::LSWX:
				case ppu_itype::STSWX:
				case ppu_itype::SUBFCO:
				case ppu_itype::SUBFCO_:
				case ppu_itype::SUBFEO:
				case ppu_itype::SUBFEO_:
				case ppu_itype::ADDEO:
				case ppu_itype::ADDEO_:
				case ppu_itype::ADDZEO:
				case ppu_itype::ADDZEO_:
				case ppu_itype::SUBFZEO:
				case ppu_itype::SUBFZEO_:
				case ppu_itype::SUBFMEO:
				case ppu_itype::SUBFMEO_:
				case ppu_itype::MULLDO:
				case ppu_itype::MULLDO_:
				case ppu_itype::ADDMEO:
				case ppu_itype::ADDMEO_:
				case ppu_itype::MULLWO:
				case ppu_itype::MULLWO_:
				{
					fmt::throw_exception("Unsupported calloc instruction 0x%08x at 0x%x (helper 0x%x, patch '%s')",
						op.opcode, pc, start, patch);
				}
				default: break;
				}

				if (inst.flags & reachable)
				{
					break;
				}

				inst.flags |= reachable;

				const bool direct_branch = type == ppu_itype::B || type == ppu_itype::BC;
				const bool indirect_branch = type == ppu_itype::BCLR || type == ppu_itype::BCCTR;
				const bool exception = type == ppu_itype::SC || (type & ppu_itype::trap);
				if (direct_branch)
				{
					enqueue((op.aa ? 0 : pc) + (type == ppu_itype::B ? +op.bt24 : +op.bt14));
				}

				if (direct_branch || indirect_branch || exception)
				{
					// Calls, conditional branches and exceptions may resume at the next instruction.
					if (exception || op.lk || (type != ppu_itype::B && (op.bo & 0x14) != 0x14))
					{
						enqueue(pc + 4);
					}
					inst.flags |= exit;
					break;
				}
			}
		}

		ppu_module<lv2_obj> helper;
		helper.name = fmt::format("patch-helper-%x", start);
		helper.cache = rpcs3::utils::get_cache_dir() + "patches/";
		if (!fs::create_path(helper.cache))
		{
			fmt::throw_exception("Failed to create cache directory: %s (%s)", helper.cache, fs::g_tls_error);
		}
		helper.segs.push_back({start, size, 1, 5, size, vm::base(start)});
		helper.addr_to_seg_index.emplace(start, 0);

		for (u32 i = 0; i < instructions.size();)
		{
			if (!(instructions[i].flags & reachable))
			{
				i++;
				continue;
			}

			ppu_function func;
			func.addr = start + i * 4;
			do
			{
				func.size += 4;
				if ((instructions[i++].flags & exit) || i == instructions.size() ||
					!(instructions[i].flags & reachable) || (instructions[i].flags & entry))
				{
					break;
				}
			}
			while (true);
			helper.funcs.emplace_back(std::move(func));
		}

		if (!helper.funcs.empty())
		{
			ppu_log.notice("Compiling allocated patch helper at 0x%x: %u blocks", start, helper.funcs.size());
			ppu_initialize(helper);
		}
	}
}

extern void ppu_initialize()
{
	if (!g_fxo->is_init<main_ppu_module<lv2_obj>>())
	{
		return;
	}

	if (Emu.IsStopped())
	{
		return;
	}

	auto& _main = g_fxo->get<main_ppu_module<lv2_obj>>();

	std::optional<scoped_progress_dialog> progress_dialog(std::in_place, get_localized_string(localized_string_id::PROGRESS_DIALOG_ANALYZING_PPU_EXECUTABLE));

	// Analyse executable
	if (!_main.analyse(0, _main.elf_entry, _main.seg0_code_end, _main.applied_patches, std::vector<u32>{}, [](){ return Emu.IsStopped(); }))
	{
		return;
	}

	// Validate analyser results (not required)
	_main.validate(0);

	*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_SCANNING_PPU_MODULES);

	bool compile_main = false;

	// Check main module cache
	if (!_main.segs.empty())
	{
		compile_main = ppu_initialize(_main, true);
	}

	std::vector<ppu_module<lv2_obj>*> module_list;
	module_list.emplace_back(&g_fxo->get<main_ppu_module<lv2_obj>>());

	const std::string firmware_sprx_path = vfs::get("/dev_flash/sys/external/");

	// If empty we have no indication for firmware cache state, check everything
	bool compile_fw = !Emu.IsVsh();

	idm::select<lv2_obj, lv2_prx>([&](u32, lv2_prx& _module)
	{
		if (_module.get_funcs().empty())
		{
			return;
		}

		if (_module.path.starts_with(firmware_sprx_path))
		{
			// Postpone testing
			compile_fw = false;
		}

		module_list.emplace_back(&_module);
	});

	idm::select<lv2_obj, lv2_overlay>([&](u32, lv2_overlay& _module)
	{
		module_list.emplace_back(&_module);
	});

	// Check preloaded libraries cache
	if (!compile_fw)
	{
		for (auto ptr : module_list)
		{
			if (ptr->path.starts_with(firmware_sprx_path))
			{
				compile_fw |= ppu_initialize(*ptr, true);

				// Fixup for compatibility with old savestates
				if (Emu.DeserialManager() && ptr->name == "liblv2.sprx")
				{
					static_cast<lv2_prx*>(ptr)->state = PRX_STATE_STARTED;
					static_cast<lv2_prx*>(ptr)->load_exports();
				}
			}
		}
	}

	std::vector<std::string> dir_queue;

	const std::string mount_point = vfs::get("/dev_flash/");

	bool dev_flash_located = !Emu.GetCat().ends_with('P') && Emu.IsPathInsideDir(Emu.GetBoot(), mount_point) && g_cfg.core.llvm_precompilation;

	if (compile_fw || dev_flash_located)
	{
		if (dev_flash_located)
		{
			const std::string eseibrd = mount_point + "/vsh/module/eseibrd.sprx";

			if (auto prx = ppu_load_prx(ppu_prx_object{decrypt_self(fs::file{eseibrd})}, true, eseibrd, 0))
			{
				// Check if cache exists for this infinitesimally small prx
				dev_flash_located = ppu_initialize(*prx, true);
			}
		}

		const std::string firmware_sprx_path = vfs::get(dev_flash_located ? "/dev_flash/"sv : "/dev_flash/sys/external/"sv);
		dir_queue.emplace_back(firmware_sprx_path);
	}

	// Avoid compilation if main's cache exists or it is a standalone SELF with no PARAM.SFO
	if (compile_main && g_cfg.core.llvm_precompilation && !Emu.GetTitleID().empty() && !Emu.IsChildProcess())
	{
		// Try to add all related directories
		const std::set<std::string> dirs = Emu.GetGameDirs();
		dir_queue.insert(std::end(dir_queue), std::begin(dirs), std::end(dirs));
	}

	progress_dialog.reset();

	ppu_precompile(dir_queue, &module_list, false);

	if (Emu.IsStopped())
	{
		return;
	}

	// Initialize main module cache
	if (!_main.segs.empty())
	{
		ppu_initialize(_main);
	}

	// Initialize preloaded libraries
	for (auto ptr : module_list)
	{
		if (Emu.IsStopped())
		{
			return;
		}

		ppu_initialize(*ptr);
	}

	ppu_initialize_patch_helpers();
}

template <u32 (*Estimate)(u32, bool)>
static void ppu_vec_estimate(v128& v, u32 nj)
{
	for (u32 i = 0; i < 4; i++)
	{
		v._u32[i] = Estimate(v._u32[i], nj != 0);
	}
}

struct ppu_private_compile_image
{
	ppu_module<lv2_obj> module;
	std::array<u8, 20> digest{};
};

static std::array<u8, 20> ppu_digest_private_image(const ppu_module<lv2_obj>& module)
{
	sha1_context hash;
	sha1_starts(&hash);
	const auto hash_number = [&](u64 value)
	{
		const be_t<u64> encoded = value;
		sha1_update(&hash, reinterpret_cast<const u8*>(&encoded), sizeof(encoded));
	};
	hash_number(module.is_relocatable);
	hash_number(static_cast<u8>(module.attr));
	hash_number(module.local_bounds.first);
	hash_number(module.local_bounds.second);
	hash_number(module.segs.size());
	for (const auto& seg : module.segs)
	{
		hash_number(seg.addr);
		hash_number(seg.size);
		hash_number(seg.type);
		hash_number(seg.flags);
		hash_number(seg.filesz);
		if (seg.size)
			sha1_update(&hash, static_cast<const u8*>(seg.ptr), seg.size);
	}
	hash_number(module.addr_to_seg_index.size());
	for (const auto& [addr, index] : module.addr_to_seg_index)
	{
		hash_number(addr);
		hash_number(index);
	}
	hash_number(module.relocs.size());
	for (const auto& reloc : module.relocs)
	{
		hash_number(reloc.addr);
		hash_number(reloc.type);
		hash_number(reloc.data);
	}
	hash_number(module.funcs.size());
	for (const auto& func : module.funcs)
	{
		hash_number(func.addr);
		hash_number(func.toc);
		hash_number(func.size);
		hash_number(func.blocks.size());
		for (const auto& [addr, size] : func.blocks)
		{
			hash_number(addr);
			hash_number(size);
		}
	}
	hash_number(module.excluded_funcs.size());
	for (u32 addr : module.excluded_funcs)
		hash_number(addr);
	hash_number(module.applied_patches.size());
	for (u32 addr : module.applied_patches)
		hash_number(addr);
	std::array<u8, 20> digest{};
	sha1_finish(&hash, digest.data());
	return digest;
}

static void ppu_copy_module_metadata(ppu_module<lv2_obj>& module, const ppu_module<lv2_obj>& source)
{
	module.copy_part(source);
	module.parent = nullptr;
	module.allocations.clear();
	module.funcs = source.funcs;
	module.relocs = source.relocs;
	module.secs = source.secs;
	module.local_bounds = source.local_bounds;
	module.excluded_funcs = source.excluded_funcs;
	module.applied_patches = source.applied_patches;
	module.stub_addr_to_constant_state_of_registers = source.stub_addr_to_constant_state_of_registers;
	module.cache = source.cache;
	module.analysed_from = source.analysed_from;
	module.offset = source.offset;
	for (auto& section : module.secs)
		section.ptr = nullptr;
}

static ppu_private_compile_image ppu_allocate_private_image(const ppu_module<lv2_obj>& source)
{
	ppu_private_compile_image result;
	auto& module = result.module;
	ppu_copy_module_metadata(module, source);
	for (auto& seg : module.segs)
	{
		if (!seg.size)
		{
			seg.ptr = nullptr;
			continue;
		}

		// Match the virtual loader's segment padding for the translator.
		const usz capacity = static_cast<usz>(((u64{seg.size} + 0xffff) & ~u64{0xffff}) + 4096);
		auto bytes = std::shared_ptr<u8[]>(new u8[capacity]{});
		seg.ptr = bytes.get();
		module.allocations.push_back(std::move(bytes));
	}
	return result;
}

static std::optional<ppu_private_compile_image> ppu_capture_private_image(const ppu_module<lv2_obj>& source, bool digest = true)
{
	// Only the internal virtual loaders may call this after their patches and
	// analysis. Their allocations cover the entire logical segment plus padding.
	if (source.parent || source.segs.empty() || !source.segs[0].size || source.allocations.empty())
		return {};

	for (const auto& seg : source.segs)
	{
		if (!seg.size)
			continue;
		if (!seg.ptr || seg.ptr == vm::base(seg.addr) || seg.filesz > seg.size ||
			u64{seg.addr} + seg.size + 0xffff > u32{umax} ||
			!std::ranges::any_of(source.allocations, [&](const auto& bytes) { return bytes.get() == seg.ptr; }))
			return {};
	}
	for (const auto& [addr, index] : source.addr_to_seg_index)
	{
		if (index >= source.segs.size() || source.segs[index].addr != addr || !source.segs[index].size)
			return {};
	}

	auto result = ppu_allocate_private_image(source);
	for (usz i = 0; i < source.segs.size(); ++i)
	{
		const auto& seg = source.segs[i];
		if (seg.size)
			std::memcpy(result.module.segs[i].ptr, seg.ptr, seg.size);
	}
	if (digest)
		result.digest = ppu_digest_private_image(result.module);
	return result;
}

std::shared_ptr<const ppu_private_compile_image> ppu_analyse_private_image(const ppu_module<lv2_obj>& source, u32 entry, u32 code_end,
	u32 lib_toc, const std::vector<u32>& exports)
{
	auto image = ppu_capture_private_image(source, false);
	if (!image)
	{
		ppu_log.warning("LLVM: refusing private analysis without owned segment input for '%s'", source.path);
		return {};
	}
	image->module.funcs.clear();
	image->module.attr = {};
	if (!image->module.analyse(lib_toc, entry, code_end, image->module.applied_patches, exports, [] { return Emu.IsStopped(); }))
		return {};

	image->digest = ppu_digest_private_image(image->module);
	return std::make_shared<ppu_private_compile_image>(std::move(*image));
}

#ifdef LLVM_AVAILABLE
struct ppu_live_recipe
{
	ppu_module<lv2_obj> module;
	std::vector<vm::guest_snapshot_range> ranges;
};

struct ppu_live_refresh
{
	ppu_guarded_dispatch_table::ticket request;
	vm::guest_snapshot_stamp stamp;
	bool published = false;
};

static std::shared_ptr<const ppu_live_recipe> ppu_make_live_recipe(const ppu_module<lv2_obj>& source)
{
	if (source.parent || !source.analysed_from || source.segs.empty() || !source.segs[0].size)
		return {};

	auto recipe = std::make_shared<ppu_live_recipe>();
	for (const auto& seg : source.segs)
	{
		if (!seg.size)
			continue;
		if (seg.ptr != vm::base(seg.addr) || seg.filesz > seg.size || u64{seg.addr} + seg.size + 0xffff > u32{umax})
			return {};
		recipe->ranges.push_back({seg.addr, seg.size});
	}
	ppu_copy_module_metadata(recipe->module, source);
	recipe->module.funcs.clear();
	return recipe;
}

static void ppu_rebuild_live_module(const ppu_guarded_dispatch_table::ticket& request)
{
	if (Emu.IsStopped())
		return;

	ppu_live_refresh refresh{request, {}, false};
	const auto& recipe = *request->recipe;
	const auto base = recipe.module.segs[0].addr;
	auto image = ppu_allocate_private_image(recipe.module);
	const auto status = vm::try_with_guest_snapshot(recipe.ranges, +[](void* opaque) noexcept
	{
		for (const auto& seg : static_cast<ppu_private_compile_image*>(opaque)->module.segs)
		{
			if (seg.size)
				std::memcpy(seg.ptr, vm::get_super_ptr<const u8>(seg.addr), seg.size);
		}
	}, &image, &refresh.stamp);
	if (status != vm::guest_snapshot_result::ok)
	{
		if (!vm::guest_snapshot_retryable(status))
		{
			g_fxo->get<ppu_guarded_dispatch_table>().abandon_refresh(request);
			ppu_log.warning("LLVM: live PPU capture at 0x%x rejected by VM (%u)", base, static_cast<u32>(status));
		}
		return;
	}

	const auto& inputs = *recipe.module.analysed_from;
	image.module.attr = {};
	if (!image.module.analyse(inputs.lib_toc, inputs.entry, inputs.end, image.module.applied_patches, inputs.exports,
		[] { return Emu.IsStopped(); }))
		return;
	image.digest = ppu_digest_private_image(image.module);
	ppu_initialize_image(recipe.module, false, 0, false, &image, &refresh);
	if (refresh.published)
		ppu_log.notice("LLVM: published refreshed PPU module at 0x%x", base);
}

class ppu_live_refresh_worker
{
	std::mutex m_mutex;
	std::condition_variable m_ready;
	ppu_guarded_dispatch_table::ticket m_request;
	bool m_compiling = false;
	bool m_stopping = false;

public:
	static constexpr auto thread_name = "PPU LLVM Live Compiler"sv;

	void submit(ppu_guarded_dispatch_table::ticket request)
	{
		std::unique_lock lock(m_mutex, std::try_to_lock);
		if (lock && !m_request && !m_compiling && !m_stopping)
		{
			m_request = std::move(request);
			m_ready.notify_one();
		}
	}

	void operator()()
	{
		std::unique_lock lock(m_mutex);
		while (!m_stopping)
		{
			m_ready.wait(lock, [this] { return m_stopping || m_request; });
			if (m_stopping)
				break;
			auto request = std::move(m_request);
			m_compiling = true;
			lock.unlock();
			ppu_rebuild_live_module(request);
			lock.lock();
			m_compiling = false;
		}
	}

	ppu_live_refresh_worker& operator=(thread_state)
	{
		std::lock_guard lock(m_mutex);
		m_stopping = true;
		m_request.reset();
		m_ready.notify_one();
		return *this;
	}
};

static void ppu_try_live_refresh(ppu_thread& ppu)
{
	if (auto request = g_fxo->get<ppu_guarded_dispatch_table>().begin_refresh(ppu.cia))
		g_fxo->get<named_thread<ppu_live_refresh_worker>>().submit(std::move(request));
}
#endif

bool ppu_initialize(const ppu_module<lv2_obj>& info, bool check_only, u64 file_size)
{
	return ppu_initialize_image(info, check_only, file_size, false);
}

static bool ppu_initialize_image(const ppu_module<lv2_obj>& source, bool check_only, u64 file_size, bool loader_private, const ppu_private_compile_image* private_image, ppu_live_refresh* refresh)
{
	const bool guarded = ppu_llvm_opcode_guard_enabled();
#ifdef LLVM_AVAILABLE
	std::optional<ppu_private_compile_image> captured_image;
	if (!private_image && guarded && loader_private && g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
	{
		captured_image = ppu_capture_private_image(source);
		if (!captured_image)
		{
			ppu_log.warning("LLVM: refusing private compilation without owned segment input for '%s'", source.path);
			return false;
		}
		private_image = &*captured_image;
	}
	const auto& info = private_image ? private_image->module : source;
#else
	static_cast<void>(loader_private);
	static_cast<void>(private_image);
	static_cast<void>(refresh);
	const auto& info = source;
#endif
	ppu_log.notice("Entering ppu_initialize(const ppu_module&..)");

	struct log_guard
	{
		~log_guard() noexcept
		{
			ppu_log.notice("Leaving ppu_initialize(const ppu_module&..)");
		}
	} _log_guard;

	if (g_cfg.core.ppu_decoder != ppu_decoder_type::llvm)
	{
		if (check_only || vm::base(info.segs[0].addr) != info.segs[0].ptr)
		{
			return false;
		}

		auto& toc_manager = g_fxo->get<ppu_toc_manager>();

		std::lock_guard lock(toc_manager.mutex);

		auto& ppu_toc = toc_manager.toc_map;

		for (const auto& func : info.get_funcs())
		{
			if (func.size && func.blocks.empty())
			{
				ppu_register_function_at(func.addr, func.size);
			}

			for (auto& block : func.blocks)
			{
				if (!block.second)
				{
					continue;
				}

				if (g_fxo->is_init<ppu_far_jumps_t>() && !g_fxo->get<ppu_far_jumps_t>().get_targets(block.first, block.second).empty())
				{
					// Replace the block with ppu_far_jump
					continue;
				}

				ppu_register_function_at(block.first, block.second);
			}

			if (g_cfg.core.ppu_debug && func.size && func.toc != umax && !ppu_get_far_jump(func.addr))
			{
				ppu_toc[func.addr] = func.toc;
				write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(func.addr), &ppu_check_toc);
			}
		}

		return false;
	}

	// Link table
	static const std::unordered_map<std::string, u64> s_link_table = []()
	{
		std::unordered_map<std::string, u64> link_table
		{
			{ "sys_game_set_system_sw_version", reinterpret_cast<u64>(ppu_execute_syscall) },
			{ "__trap", reinterpret_cast<u64>(&ppu_trap) },
			{ "__error", reinterpret_cast<u64>(&ppu_error) },
			{ "__check", reinterpret_cast<u64>(&ppu_check) },
			{ "__stale_instruction", reinterpret_cast<u64>(&ppu_stale_instruction_link) },
			{ "__trace", reinterpret_cast<u64>(&ppu_trace) },
			{ "__syscall", reinterpret_cast<u64>(ppu_execute_syscall) },
			{ "__get_tb", reinterpret_cast<u64>(get_timebased_time) },
			{ "__lwarx", reinterpret_cast<u64>(ppu_lwarx) },
			{ "__ldarx", reinterpret_cast<u64>(ppu_ldarx) },
			{ "__stwcx", reinterpret_cast<u64>(ppu_stwcx) },
			{ "__stdcx", reinterpret_cast<u64>(ppu_stdcx) },
			{ "__dcbz", reinterpret_cast<u64>(+[](u32 addr){ alignas(64) static constexpr u8 z[128]{}; do_cell_atomic_128_store(addr, z); }) },
			{ "__resupdate", reinterpret_cast<u64>(vm::reservation_update) },
			{ "__resinterp", reinterpret_cast<u64>(ppu_reservation_fallback) },
			{ "__escape", reinterpret_cast<u64>(+ppu_escape) },
			{ "__read_maybe_mmio32", reinterpret_cast<u64>(+ppu_read_mmio_aware_u32) },
			{ "__write_maybe_mmio32", reinterpret_cast<u64>(+ppu_write_mmio_aware_u32) },
			{ "__vrefp", reinterpret_cast<u64>(&ppu_vec_estimate<ppu_vrefp>) },
			{ "__vrsqrtefp", reinterpret_cast<u64>(&ppu_vec_estimate<ppu_vrsqrtefp>) },
			{ "__vexptefp", reinterpret_cast<u64>(&ppu_vec_estimate<ppu_vexptefp>) },
			{ "__vlogefp", reinterpret_cast<u64>(&ppu_vec_estimate<ppu_vlogefp>) },
		};

#ifdef LLVM_AVAILABLE
		link_table.emplace("__collect_guarded_ppu_entry", reinterpret_cast<u64>(&ppu_collect_guarded_entry));
#endif

		for (u64 index = 0; index < 1024; index++)
		{
			if (ppu_get_syscall(index))
			{
				link_table.emplace(fmt::format("%s", ppu_syscall_code(index)), reinterpret_cast<u64>(ppu_execute_syscall));
				link_table.emplace(fmt::format("syscall_%u", index), reinterpret_cast<u64>(ppu_execute_syscall));
			}
		}

		return link_table;
	}();

	// Get cache path for this executable
	std::string cache_path;

	if (!info.cache.empty())
	{
		cache_path = info.cache;
	}
	else
	{
		// New PPU cache location
		cache_path = rpcs3::utils::get_cache_dir(info.path);

		// Add PPU hash and filename
		fmt::append(cache_path, "ppu-%s-%s/", fmt::base57(info.sha1), info.path.substr(info.path.find_last_of('/') + 1));

		if (!fs::create_path(cache_path))
		{
			fmt::throw_exception("Failed to create cache directory: %s (%s)", cache_path, fs::g_tls_error);
		}
	}

#ifdef LLVM_AVAILABLE
	std::optional<scoped_progress_dialog> progress_dialog;

	if (!check_only && !refresh)
	{
		// Initialize progress dialog
		progress_dialog.emplace(get_localized_string(localized_string_id::PROGRESS_DIALOG_LOADING_PPU_MODULES));
	}

	jit_write_guard jit_guard;

	// Permanently loaded compiled PPU modules (name -> data)
	const auto module = refresh ? std::make_shared<jit_module>() : g_fxo->get<jit_module_manager>().get(cache_path + "_" + std::to_string(std::bit_cast<usz>(source.segs[0].ptr)));
	auto& jit_mod = *module;
	std::unique_lock link_lock(jit_mod.link_mutex, std::defer_lock);
	if (guarded)
	{
		link_lock.lock();
		if (jit_mod.init)
			return false;
	}

	// Compiler instance (deferred initialization)
	std::vector<std::shared_ptr<jit_compiler>>& jits = jit_mod.pjit;

	// Split module into fragments <= 1 MiB
	usz fpos = 0;

	// Modules counted so far
	usz module_counter = 0;

	// Difference between function name and current location
	const u32 reloc = info.is_relocatable ? ::at32(info.segs, 0).addr : 0;

	// Relocatable objects normally key off the original image and function layout.
	// Patches and savestates can change instructions without changing either input.
	std::optional<std::array<u8, 20>> relocatable_code_hash;
	if (info.is_relocatable && (!info.applied_patches.empty() || Emu.DeserialManager()))
	{
		const auto& code = info.segs[0];
		sha1_context ctx;
		sha1_starts(&ctx);
		sha1_update(&ctx, static_cast<const u8*>(code.ptr), code.size);
		sha1_finish(&ctx, relocatable_code_hash.emplace().data());
	}

	// Info to load to main JIT instance (true - compiled)
	struct link_entry
	{
		std::string obj_name;
		bool is_compiled = false;
		bool drop = false;
		std::unique_ptr<llvm::MemoryBuffer> object;
		ppu_module<lv2_obj> part;
	};
	std::vector<link_entry> link_workload;

	const bool is_being_used_in_emulation = vm::base(source.segs[0].addr) == source.segs[0].ptr;
	const char* audit_private = std::getenv("RPCS3_PPU_PRIVATE_IMAGE_AUDIT");
	const bool audit_private_cache = private_image && (refresh || (audit_private && std::string_view(audit_private) == "1"));

	const cpu_thread* cpu = cpu_thread::get_current();
	ppu_guarded_dispatch_table::ticket guarded_publication;
	if (guarded && !check_only && is_being_used_in_emulation && !jit_mod.init)
	{
		guarded_publication = refresh ? refresh->request : g_fxo->get<ppu_guarded_dispatch_table>().prepare(
			info.segs[0].addr, info.segs[0].size, info.segs, ppu_make_live_recipe(source));
	}

	// MFVSCR only matters for codegen with accurate SAT bit
	const bool has_mfvscr = g_cfg.core.ppu_set_sat_bit && [&info]()
	{
		for (const auto& func : info.get_funcs())
		{
			if (func.size == 0)
			{
				continue;
			}

			for (const auto [addr, size] : func)
			{
				if (size == 0)
				{
					continue;
				}

				auto i_ptr = ensure(info.get_ptr<u32>(addr));

				for (u32 i = addr; i < addr + size; i += 4, i_ptr++)
				{
					if (g_ppu_itype.decode(*i_ptr) == ppu_itype::MFVSCR)
					{
						ppu_log.warning("MFVSCR found");
						return true;
					}
				}
			}
		}

		return false;
	}();

	// Limit how many modules are per JIt instance
	// Advantage to lower the limit:
	// 1. Lowering contoniues memory requirements for allocations
	// Its disadvantage:
	// 1. B instruction can wander up to 16MB relatively to its range,
	// each additional split of JIT instance results in a downgraded version of around (100% / N-1th) - (100% / Nth) percent of instructions
	// where N is the total amount of JIT instances
	// Subject to change
	constexpr u32 c_modules_per_jit = 100;

	std::shared_ptr<std::pair<u32, u32>> local_jit_bounds = std::make_shared<std::pair<u32, u32>>(u32{umax}, 0);

	const auto shared_runtime = make_shared<jit_runtime>();
	const auto shared_map = make_shared<std::unordered_map<u32, u64>>();
	const auto full_sample = make_shared<u64>(0);
	const auto shared_mtx = make_shared<shared_mutex>();

	auto symbols_cement = [runtime = shared_runtime, reloc, seg0 = info.segs[0].addr, bound = info.segs[0].addr + info.segs[0].size - reloc, func_map = shared_map, shared_mtx, full_sample](const std::string& name) -> u64
	{
		u32 func_addr = umax;

		if (name.starts_with("__0x"))
		{
			u32 addr = umax;
			auto res = std::from_chars(name.c_str() + 4, name.c_str() + name.size(), addr, 16);

			if (res.ec == std::errc() && res.ptr == name.c_str() + name.size() && addr < bound)
			{
				func_addr = addr + reloc;
			}
		}

		if (func_addr == umax)
		{
			return {};
		}

		reader_lock rlock(*shared_mtx);

		if (auto it = func_map->find(func_addr); it != func_map->end())
		{
			return it->second;
		}

		rlock.upgrade();

		u64& code_ptr = (*func_map)[func_addr];

		if (code_ptr)
		{
			return +code_ptr;
		}

		[[maybe_unused]] constexpr auto abs_diff = [](u64 a, u64 b) { return a <= b ? b - a : a - b; };

		[[maybe_unused]] auto write_le = [](u8*& code, auto value)
		{
			write_to_ptr_unsafe<le_t<std::remove_cvref_t<decltype(value)>>>(code, value);
			code += sizeof(value);
		};

#if defined(ARCH_X64)
		// Try to make the code fit in 16 bytes, may fail and fallback
		if (*full_sample && (*full_sample <= s32{smax} || abs_diff(*full_sample, reinterpret_cast<u64>(jit_runtime::peek(true))) <= s32{smax}))
		{
			u8* code = jit_runtime::alloc(16, 8, true);
			code_ptr = reinterpret_cast<u64>(code);

			// mov edx, func_addr
			*code++ = 0xba;
			write_le(code, func_addr - seg0);

			const u64 diff_for_jump = abs_diff(reinterpret_cast<u64>(code + 5), *full_sample);

			if (diff_for_jump <= s32{smax})
			{
				// jmp (rel32) full_sample
				*code++ = 0xe9;

				write_le(code, static_cast<s32>(*full_sample - reinterpret_cast<u64>(code + 4)));
				return code_ptr;
			}
			else if (*full_sample <= s32{smax})
			{
				// mov eax, full_sample
				*code++ = 0xb8;

				write_le(code, static_cast<s32>(*full_sample));

				// jmp rax
				*code++ = 0xff;
				*code++ = 0xea;
				return code_ptr;
			}
			else // fallback (requiring more than 16 bytes)
			{
				// movabs rax, full_sample
				// *code++ = 0x48;
				// *code++ = 0xb8;

				// write_le(code, *full_sample);

				// // jmp rax
				// *code++ = 0xff;
				// *code++ = 0xea;
				// return code_ptr;
				ppu_log.error("JIT symbol trampoline failed.");
			}
		}
#elif 0
		// Try to make the code fit in 16 bytes, may fail and fallback
		if (*full_sample && abs_diff(*full_sample, reinterpret_cast<u64>(jit_runtime::peek(true) + 3 * 4)) < (128u << 20))
		{
			u8* code = jit_runtime::alloc(12, 4, true);
			code_ptr = reinterpret_cast<u64>(code);

			union arm_op
			{
				u32 op;
				bf_t<u32, 0, 26> b_target;
				bf_t<u32, 5, 16> mov_imm16;
			};

			const u64 diff_for_jump = abs_diff(reinterpret_cast<u64>(code + 3 * 4), *full_sample);

			if (diff_for_jump < (128u << 20))
			{
				// MOVZ w15, func_addr
				arm_op mov_pcl{0x5280000F};
				mov_pcl.mov_imm16 = func_addr & 0xffff;

				write_le(code, mov_pcl.op);

				// MOVK w15, func_addr >> 16, LSL #16
				arm_op mov_pch{0x72A0000F};
				mov_pch.mov_imm16 = func_addr >> 16;

				write_le(code, mov_pch.op);

				const s64 branch_offset = (*full_sample - reinterpret_cast<u64>(code + 4));

				// B full_sample
				arm_op b_sample{0x14000000};
				b_sample.b_target = static_cast<s32>(branch_offset / 4);

				write_le(code, b_sample.op);
				return code_ptr;
			}
			else // fallback
			{
				ppu_log.error("JIT symbol trampoline failed.");
			}
		}
#endif

		using namespace asmjit;

		usz code_size_until_jump = umax;

		auto func = build_function_asm<u8*(*)(ppu_thread&, u64, u8*, u64, u64, u64)>(name, [&](native_asm& c, auto& /*args*/)
		{
#if defined(ARCH_X64)
			c.mov(x86::edx, func_addr - seg0); // Load PC

			const auto buf_start = reinterpret_cast<const u8*>(c.bufferData());
			const auto buf_end = reinterpret_cast<const u8*>(c.bufferPtr());

			code_size_until_jump = buf_end - buf_start;

			c.add(x86::edx, seg0);
			c.movabs(x86::rax, reinterpret_cast<u64>(&vm::g_exec_addr));
			c.mov(x86::rax, x86::qword_ptr(x86::rax));
			c.mov(x86::dword_ptr(x86::rbp, ::offset32(&ppu_thread::cia)), x86::edx);

			c.mov(x86::rcx, x86::qword_ptr(x86::rax, x86::rdx, 1, 0)); // Load call target
			c.movabs(x86::r12, vm::g_exec_addr_seg_offset);
			c.add(x86::rax, x86::r12);
			c.shr(x86::edx, 1);
			c.mov(x86::edx, x86::word_ptr(x86::rax, x86::edx)); // Load relocation base
			c.shl(x86::edx, 13);
			c.mov(x86::r12d, x86::edx); // Set relocation base
			c.jmp(x86::rcx);
#else
			// Load REG_Base - use absolute jump target to bypass rel jmp range limits
			// X19 contains vm::g_exec_addr
			const arm::GpX exec_addr = a64::x19;

			// X20 contains ppu_thread*
			const arm::GpX ppu_t_base = a64::x20;

			// Load PC
			const arm::GpX pc = a64::x15;
			const arm::GpX cia_addr_reg = a64::x11;

			// Load CIA
			c.mov(pc.w(), func_addr);

			const auto buf_start = reinterpret_cast<const u8*>(c.bufferData());
			const auto buf_end = reinterpret_cast<const u8*>(c.bufferPtr());

			code_size_until_jump = buf_end - buf_start;

			// Load offset value
			c.mov(cia_addr_reg, static_cast<u64>(::offset32(&ppu_thread::cia)));

			// Update CIA
			c.str(pc.w(), arm::Mem(ppu_t_base, cia_addr_reg));

			// Multiply by 2 to index into ptr table
			c.add(pc, pc, pc);

			// Load call target
			const arm::GpX call_target = a64::x13;
			c.ldr(call_target, arm::Mem(exec_addr, pc));

			// Compute REG_Hp
			const arm::GpX reg_hp = a64::x21;
			c.mov(reg_hp, Imm(vm::g_exec_addr_seg_offset));
			c.add(reg_hp, reg_hp, pc, arm::Shift(arm::ShiftOp::kLSR, 2));
			c.ldrh(reg_hp.w(), arm::Mem(exec_addr, reg_hp));
			c.lsl(reg_hp.w(), reg_hp.w(), 13);

			// Execute LLE call
			c.br(call_target);
#endif
		}, runtime.get(), true);

#ifdef __APPLE__
		// Restore write-protection state (modified by build_function_asm)
		pthread_jit_write_protect_np(false);
#endif

		// Full sample may exist already, but is very far away
		// So in this case, a new sample is written
		ensure(code_size_until_jump != umax);
		*full_sample = reinterpret_cast<u64>(func) + code_size_until_jump;

		code_ptr = reinterpret_cast<u64>(func);
		return code_ptr;
	};

	if (has_mfvscr)
	{
		info.attr += ppu_attr::has_mfvscr;
	}

	const auto all_funcs = info.get_funcs();

	while (!jit_mod.init && fpos < all_funcs.size())
	{
		// Copy module information
		ppu_module<lv2_obj> part;
		part.copy_part(info);

		// Overall block size in bytes
		usz bsize = 0;
		usz bcount = 0;

		while (fpos < all_funcs.size())
		{
			auto& func = all_funcs[fpos];

			if (!func.size)
			{
				fpos++;
				continue;
			}

			if (bsize + func.size > 100 * 1024 && bsize)
			{
				if (bcount >= 1000)
				{
					break;
				}
			}

			if (g_fxo->is_init<ppu_far_jumps_t>())
			{
				auto targets = g_fxo->get<ppu_far_jumps_t>().get_targets(func.addr, func.size);

				if (!private_image)
				{
					for (auto [hook, target] : targets)
					{
						auto far_jump = ensure(g_fxo->get<ppu_far_jumps_t>().gen_jump(hook));
						if (hook == func.addr)
						{
							(*shared_map)[func.addr] = reinterpret_cast<u64>(far_jump);
						}

						ppu_register_function_at(hook, 4, far_jump);
					}
				}

				if (!targets.empty())
				{
					// Replace the function with ppu_far_jump
					fpos++;
					part.excluded_funcs.emplace_back(func.addr);
					continue;
				}
			}

			local_jit_bounds->first = std::min<u32>(local_jit_bounds->first, func.addr);
			local_jit_bounds->second = std::max<u32>(local_jit_bounds->second, func.addr + func.size);

			part.local_bounds.first = std::min<u32>(part.local_bounds.first, func.addr);
			part.local_bounds.second = std::max<u32>(part.local_bounds.second, func.addr + func.size);

			bsize += func.size;

			fpos++;
			bcount++;
		}

		// Compute module hash to generate (hopefully) unique object name
		std::string obj_name;
		{
			sha1_context ctx;
			u8 output[20];
			sha1_starts(&ctx);
			if (audit_private_cache)
				sha1_update(&ctx, private_image->digest.data(), private_image->digest.size());

			if (relocatable_code_hash)
			{
				sha1_update(&ctx, relocatable_code_hash->data(), relocatable_code_hash->size());
			}

			int has_dcbz = !!g_cfg.core.accurate_cache_line_stores;

			for (const auto& func : part.get_funcs())
			{
				if (func.size == 0)
				{
					continue;
				}

				if (std::ranges::contains(part.excluded_funcs, func.addr))
				{
					continue;
				}

				const be_t<u32> addr = func.addr - reloc;
				const be_t<u32> size = func.size;
				sha1_update(&ctx, reinterpret_cast<const u8*>(&addr), sizeof(addr));
				sha1_update(&ctx, reinterpret_cast<const u8*>(&size), sizeof(size));

				for (const auto block : func)
				{
					if (block.second == 0 || reloc)
					{
						continue;
					}

					// Find relevant relocations
					auto low = std::lower_bound(part.relocs.cbegin(), part.relocs.cend(), block.first);
					auto high = std::lower_bound(low, part.relocs.cend(), block.first + block.second);
					auto addr = block.first;

					for (; low != high; ++low)
					{
						// Aligned relocation address
						const u32 roff = low->addr & ~3;

						if (roff > addr)
						{
							// Hash from addr to the beginning of the relocation
							sha1_update(&ctx, ensure(info.get_ptr<const u8>(addr)), roff - addr);
						}

						// Hash relocation type instead
						const be_t<u32> type = low->type;
						sha1_update(&ctx, reinterpret_cast<const u8*>(&type), sizeof(type));

						// Set the next addr
						addr = roff + 4;
					}

					if (has_dcbz == 1)
					{
						auto i_ptr = ensure(info.get_ptr<u32>(addr));

						for (u32 i = addr, end = block.second + block.first - 1; i <= end; i += 4, i_ptr++)
						{
							if (g_ppu_itype.decode(*i_ptr) == ppu_itype::DCBZ)
							{
								has_dcbz = 2;
								break;
							}
						}
					}

					// Hash from addr to the end of the block
					sha1_update(&ctx, ensure(info.get_ptr<const u8>(addr)), block.second - (addr - block.first));
				}

				if (reloc)
				{
					continue;
				}

				if (has_dcbz == 1)
				{
					auto i_ptr = ensure(info.get_ptr<u32>(func.addr));

					for (u32 i = func.addr, end = func.addr + func.size - 1; i <= end; i += 4, i_ptr++)
					{
						if (g_ppu_itype.decode(*i_ptr) == ppu_itype::DCBZ)
						{
							has_dcbz = 2;
							break;
						}
					}
				}

				sha1_update(&ctx, ensure(info.get_ptr<const u8>(func.addr)), func.size);
			}

			const bool has_symbol_resolver = fpos >= all_funcs.size() || (module_counter % c_modules_per_jit) == (c_modules_per_jit - 1);

			if (has_symbol_resolver)
			{
				// Hash the entire function grouped addresses for the integrity of the symbol resolver function
				// Potentially occuring during patches
				// Avoid doing it for files with a single module such as most PRX

				std::vector<be_t<u32>> addrs;

				constexpr auto compare = [](const ppu_function& a, u32 addr) { return a.addr < addr; };

				const auto start = std::lower_bound(info.funcs.begin(), info.funcs.end(), local_jit_bounds->first, compare);

				std::span<const ppu_function> span_range{ start, std::lower_bound(start, info.funcs.end(), local_jit_bounds->second, compare) };

				for (const ppu_function& func : span_range)
				{
					if (func.size == 0)
					{
						continue;
					}

					if (g_fxo->is_init<ppu_far_jumps_t>() && !g_fxo->get<ppu_far_jumps_t>().get_targets(func.addr, func.size).empty())
					{
						// Filter out functions with patches
						part.excluded_funcs.emplace_back(func.addr);
						continue;
					}

					addrs.emplace_back(func.addr - reloc);
				}

				// Hash its size too
				addrs.emplace_back(::size32(addrs));

				if (module_counter != 0)
				{
					sha1_update(&ctx, reinterpret_cast<const u8*>(addrs.data()), addrs.size() * sizeof(be_t<u32>));
				}

				part.jit_bounds = std::move(local_jit_bounds);
				local_jit_bounds = std::make_shared<std::pair<u32, u32>>(u32{umax}, 0);
			}

			if (false)
			{
				const be_t<u64> forced_upd = 3;
				sha1_update(&ctx, reinterpret_cast<const u8*>(&forced_upd), sizeof(forced_upd));
			}

			sha1_finish(&ctx, output);

			// Settings: should be populated by settings which affect codegen (TODO)
			enum class ppu_settings : u32
			{
				platform_bit,
				accurate_dfma,
				fixup_vnan,
				_reserved_for_backwards_compatibility,
				accurate_cache_line_stores,
				reservations_128_byte,
				_reserved_for_backwards_compatibility_2,
				accurate_sat,
				accurate_fpcc,
				accurate_vnan,
				accurate_nj_mode,
				contains_symbol_resolver,
				daz_and_ftz,
				accurate_vest,
				guarded_instruction_fetch,

				__bitset_enum_max
			};

			be_t<bs_t<ppu_settings>> settings{};

			settings += ppu_settings::_reserved_for_backwards_compatibility;
#if !defined(_WIN32) && !defined(__APPLE__)
			settings += ppu_settings::platform_bit;
#endif
			if (g_cfg.core.use_accurate_dfma)
				settings += ppu_settings::accurate_dfma;
			if (g_cfg.core.ppu_fix_vnan)
				settings += ppu_settings::fixup_vnan;
			if (has_dcbz == 2)
				settings += ppu_settings::accurate_cache_line_stores;
			if (g_cfg.core.ppu_128_reservations_loop_max_length)
				settings += ppu_settings::reservations_128_byte;
			if (has_mfvscr)
				settings += ppu_settings::accurate_sat;
			if (g_cfg.core.ppu_set_fpcc)
				settings += ppu_settings::accurate_fpcc, fmt::throw_exception("FPCC Not implemented");
			if (g_cfg.core.ppu_set_vnan)
				settings += ppu_settings::accurate_vnan, settings -= ppu_settings::fixup_vnan, fmt::throw_exception("VNAN Not implemented");
			if (g_cfg.core.ppu_use_nj_bit)
				settings += ppu_settings::accurate_nj_mode, fmt::throw_exception("NJ Not implemented");
			if (has_symbol_resolver)
				settings += ppu_settings::contains_symbol_resolver; // Avoid invalidating all modules for this purpose
			if (g_cfg.core.set_daz_and_ftz)
				settings += ppu_settings::daz_and_ftz;
			if (g_cfg.core.ppu_set_vest)
				settings += ppu_settings::accurate_vest;
			if (ppu_llvm_opcode_guard_enabled())
				settings += ppu_settings::guarded_instruction_fetch;

			// Guarded resolvers collect a generation instead of writing the raw table.
			// Keep ordinary LLVM's object identity unchanged.
			const u32 cache_version = audit_private_cache ? 14 : guarded ? 13 : 9;
			fmt::append(obj_name, "v%u-kusa-%s-%s-%s.obj", cache_version, fmt::base57(output, 16), fmt::base57(settings), jit_compiler::cpu(g_cfg.core.llvm_cpu.to_string()));
		}

		if (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped())
		{
			break;
		}

		module_counter++;
		link_workload.push_back(link_entry{
			.obj_name = std::move(obj_name),
			.is_compiled = false,
			.drop = false,
			.object = nullptr,
			.part = std::move(part)
		});
	}

	// Multithreaded load_object
	atomic_t<bool> compiled_new = false;
	{
		atomic_t<bool> check_only_needs_compilation = false;

		const usz thread_count = std::min<usz>(link_workload.size(), rpcs3::utils::get_max_threads());
		const usz num_threads_succeeded = map_workload("PPU Loader "sv, thread_count, link_workload.size(), [&](usz index)
		{
			if (check_only_needs_compilation || (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()))
			{
				return;
			}

			link_entry& entry = ::at32(link_workload, index);

			// Check object file
			if (auto object = jit_compiler::load_object(cache_path + entry.obj_name))
			{
				if (!check_only)
				{
					if (is_being_used_in_emulation)
					{
						entry.object = std::move(object);
					}
					else
					{
						ppu_log.success("LLVM: Module exists: %s", entry.obj_name);
						entry.drop = true;
					}
				}

				return;
			}

			if (check_only || check_only_needs_compilation)
			{
				check_only_needs_compilation = true;
				return;
			}

			// Remember, used in ppu_initialize(void)
			compiled_new = true;

			// Adjust information (is_compiled)
			entry.is_compiled = true;
		});

		if (thread_count != num_threads_succeeded)
		{
			ppu_log.error("%d PPU Loader thread(s) failed with an exception!", thread_count - num_threads_succeeded);
		}

		if (check_only)
		{
			return check_only_needs_compilation;
		}
	}

	// Remove dropped entries
	std::erase_if(link_workload, [](const link_entry& entry) { return entry.drop; });

	// Fill workload list for compilation
	std::vector<std::pair<std::string, ppu_module<lv2_obj>>> workload;

	for (link_entry& entry : link_workload)
	{
		if (entry.is_compiled)
		{
			workload.emplace_back(entry.obj_name, std::move(entry.part));
		}
	}

	// Compile the parts containing a symbol resolver first (only those have jit_bounds).
	// They take by far the longest, so starting them last would leave a long single-threaded tail.
	std::stable_partition(workload.begin(), workload.end(), FN(!!x.second.jit_bounds));

	if (g_progr_ftotal_bits && file_size)
	{
		g_progr_fknown_bits += file_size;
	}

	// Create worker threads for compilation
	if (!workload.empty())
	{
		// Sync variable to acquire workloads
		atomic_t<u64> work_cv = 0;
		atomic_t<u64> work_done = 0;
		atomic_t<bool> compilation_failed = false;

		// Update progress dialog
		g_progr_ptotal += ::size32(workload);

		if (progress_dialog)
			*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_COMPILING_PPU_MODULES);

		const u32 thread_count = std::max<u32>(std::min<u32>(::size32(workload), rpcs3::utils::get_max_threads()), 1) - 1;

		struct thread_index_allocator
		{
			atomic_t<u64> index = 0;
		};

		struct thread_op
		{
			const std::add_pointer_t<atomic_t<u64>> work_cv;
			const std::add_pointer_t<atomic_t<u64>> work_done;
			atomic_t<bool>& compilation_failed;
			std::vector<std::pair<std::string, ppu_module<lv2_obj>>>& workload;
			const bool recoverable;
			const std::string& cache_path;
			const cpu_thread* cpu;

			std::unique_lock<decltype(jit_core_allocator::sem)> core_lock;

			thread_op(atomic_t<u64>* _work_cv, atomic_t<u64>* _work_done, atomic_t<bool>& compilation_failed, std::vector<std::pair<std::string, ppu_module<lv2_obj>>>& workload
				, const cpu_thread* cpu, bool recoverable, const std::string& cache_path, decltype(jit_core_allocator::sem)& sem) noexcept

				: work_cv(_work_cv)
				, work_done(_work_done)
				, compilation_failed(compilation_failed)
				, workload(workload)
				, recoverable(recoverable)
				, cache_path(cache_path)
				, cpu(cpu)
			{
				// Save mutex
				core_lock = std::unique_lock{sem, std::defer_lock};
			}

			thread_op(const thread_op& other) noexcept
				: work_cv(other.work_cv)
				, work_done(other.work_done)
				, compilation_failed(other.compilation_failed)
				, workload(other.workload)
				, recoverable(other.recoverable)
				, cache_path(other.cache_path)
				, cpu(other.cpu)
			{
				if (auto mtx = other.core_lock.mutex())
				{
					// Save mutex
					core_lock = std::unique_lock{*mtx, std::defer_lock};
				}
			}

			thread_op(thread_op&& other) noexcept = default;

			void operator()()
			{
				// Set low priority
				thread_ctrl::scoped_priority low_prio(-1);

#ifdef __APPLE__
				pthread_jit_write_protect_np(false);
#endif
				for (usz i = (*work_cv)++; i < workload.size(); i = (*work_cv)++, (*work_done)++, g_progr_pdone++)
				{
					if ((cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()) || (recoverable && compilation_failed))
					{
						continue;
					}

					// Keep allocating workload
					const auto& [obj_name, part] = std::as_const(workload)[i];

					ppu_log.warning("LLVM: Compiling module %s%s", cache_path, obj_name);

					{
						// Use another JIT instance
						jit_compiler jit2({}, g_cfg.core.llvm_cpu.to_string(), 0x1);
#ifdef RPCS3_PS5
						ppu_log.notice("PS5 LLVM stage: worker engine ready");
#endif
						if (!ppu_initialize2(jit2, part, cache_path, obj_name, recoverable))
						{
							compilation_failed = true;
							continue;
						}
					}

					ppu_log.success("LLVM: Compiled module %s", obj_name);
				}

				core_lock.unlock();
			}
		};

		// Prevent watchdog thread from terminating
		g_watchdog_hold_ctr++;

		const std::string worker_group_name = fmt::format("PPUW.%u.", ++g_fxo->get<thread_index_allocator>().index);
		const auto try_lock_thread = [&](u32 thread_index, thread_op& op)
		{
			const bool to_lock = (thread_index + *op.work_done) < workload.size() && (cpu ? !cpu->state.all_of(cpu_flag::exit) : !Emu.IsStopped());

			if (!to_lock)
			{
				return false;
			}

			// Allocate "core"
			op.core_lock.lock();

			// Second check before creating another thread
			const bool to_unlock = !((thread_index + *op.work_done) < workload.size() && (cpu ? !cpu->state.all_of(cpu_flag::exit) : !Emu.IsStopped()));

			if (to_unlock)
			{
				op.core_lock.unlock();
				return false;
			}

			return true;
		};

		named_thread_group threads(worker_group_name, thread_count
			, thread_op(&work_cv, &work_done, compilation_failed, workload, cpu, private_image != nullptr, cache_path, g_fxo->get<jit_core_allocator>().sem)
			, try_lock_thread);

		const auto old_name = thread_ctrl::get_name();
		thread_ctrl::set_name(worker_group_name + std::to_string(thread_count + 1));

		thread_op cur_op(&work_cv, &work_done, compilation_failed, workload, cpu, private_image != nullptr, cache_path, g_fxo->get<jit_core_allocator>().sem);

		if (try_lock_thread(thread_count, cur_op))
		{
			// Recycle current thread: reduce overall thrread count
			cur_op();
		}

		threads.join();
		
		thread_ctrl::set_name(old_name);
		g_watchdog_hold_ctr--;
		if (private_image && compilation_failed)
			return false;
	}

	// Initialize compiler instance
	while (jits.size() < utils::aligned_div<u64>(module_counter, c_modules_per_jit) && is_being_used_in_emulation)
	{
		jits.emplace_back(std::make_shared<jit_compiler>(s_link_table, g_cfg.core.llvm_cpu.to_string(), 0, symbols_cement));

		for (const auto& [addr, func] : *shared_map)
		{
			jits.back()->update_global_mapping(fmt::format("__0x%x", addr - reloc), func);
		}
	}

	if (jit_mod.symbol_resolvers.empty() && is_being_used_in_emulation)
	{
		jit_mod.symbol_resolvers.resize(jits.size());
	}

	bool failed_to_load = false;
	{
		if (!is_being_used_in_emulation || (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()))
		{
			return compiled_new;
		}

		if (progress_dialog)
			*progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_LINKING_PPU_MODULES);

		// Because linking is faster than compiling, consider each module linkages as a single module compilation in time
		const bool divide_by_twenty = !workload.empty();
		const usz increment_link_count_at = (divide_by_twenty ? 20 : 1);

		g_progr_ptotal += static_cast<u32>(utils::aligned_div<u64>(link_workload.size(), increment_link_count_at));

		usz mod_index = umax;

		ppu_log.notice("Loading %u modules", link_workload.size());

		for (link_entry& entry : link_workload)
		{
			mod_index++;

			if (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped())
			{
				break;
			}

			if (!failed_to_load)
			{
				auto& jit = jits[mod_index / c_modules_per_jit];

				const bool ok = entry.object
					? jit->add(std::move(entry.object), cache_path + entry.obj_name)
					: jit->add(cache_path + entry.obj_name); // freshly compiled modules

				if (!ok)
				{
					ppu_log.error("LLVM: Failed to load module %s", entry.obj_name);
					failed_to_load = true;
				}
			}

			if (mod_index % increment_link_count_at == (link_workload.size() - 1) % increment_link_count_at)
			{
				// Incremenet 'pdone' Nth times where N is link workload size ceil-divided by increment_link_count_at
				g_progr_pdone++;
			}

			if (failed_to_load)
			{
				continue;
			}

			if (!entry.is_compiled)
			{
				ppu_log.success("LLVM: Loaded module #%u %s", mod_index, entry.obj_name);
			}
		}
	}

	if (failed_to_load || !is_being_used_in_emulation || (cpu ? cpu->state.all_of(cpu_flag::exit) : Emu.IsStopped()))
	{
		return compiled_new;
	}

	// Jit can be null if the loop doesn't ever enter.
#ifdef __APPLE__
	pthread_jit_write_protect_np(false);
#endif
	// Try to patch all single and unregistered BLRs with the same function (TODO: Maybe generalize it into PIC code detection and patching)
	ppu_intrp_func_t BLR_func = nullptr;

	const bool showing_only_apply_stage = !g_progr_text.operator bool() && !g_progr_ptotal && !g_progr_ftotal && g_progr_ptotal.compare_and_swap_test(0, 1);

	if (progress_dialog)
		progress_dialog = get_localized_string(localized_string_id::PROGRESS_DIALOG_APPLYING_PPU_CODE);

	if (jits.empty())
	{
		// No functions - nothing to do
		ensure(info.get_funcs().empty());
		return compiled_new;
	}

	const bool is_first = !jit_mod.init;
	ppu_guarded_module_loader guarded_loader{.expected = info.get_funcs().size()};
	if (guarded_publication)
		guarded_loader.entries.reserve(guarded_loader.expected);

	if (is_first)
	{
		for (auto& jit : jits)
		{
			jit->fin();
		}
	}

	{
		usz index = umax;

#ifdef __APPLE__
		named_thread sym_worker("PPU Symbol Resolver", [&]()
		{
			// jit_compiler::get() may write to executable memory (relocations)
			pthread_jit_write_protect_np(false);
#else
		{
#endif
			if (is_first)
			{
				ppu_log.notice("Resolving %u symbol resolver functions", jit_mod.symbol_resolvers.size());

				for (auto& sim : jit_mod.symbol_resolvers)
				{
					index++;

					ensure(!sim);
					sim = ensure(reinterpret_cast<void(*)(u8*, u64)>(jits[index]->get("__resolve_symbols")));

					ppu_log.notice("Resolved symbol resolver function #%u", index);
				}
			}

			ppu_log.notice("Executing %u symbol resolvers", jit_mod.symbol_resolvers.size());

#ifdef __APPLE__
			// Virtual memory mapped by MAP_JIT cannot be executed until pthread_jit_write_protect_np(true)
			pthread_jit_write_protect_np(true);
#endif

			index = umax;

			for (auto& sim : jit_mod.symbol_resolvers)
			{
				index++;

				ensure(sim);
				if (!guarded)
					sim(vm::g_exec_addr, info.segs[0].addr);
				else if (guarded_publication)
					sim(reinterpret_cast<u8*>(&guarded_loader), info.segs[0].addr);
				else
					continue;

				ppu_log.notice("Executed symbol resolver #%u", index);
			}

#ifndef __APPLE__
		}
#else
		});

		sym_worker();
#endif
	}

	if (guarded && is_first)
	{
		ppu_guarded_dispatch_table::batch entries;
		const auto owner = std::make_shared<const std::vector<std::shared_ptr<jit_compiler>>>(jits);
		for (auto& [pc, entry] : guarded_loader.entries)
		{
			entry.owner = owner;
			if (!entries.emplace(pc, std::move(entry)).second)
				guarded_loader.invalid = true;
		}
		const auto validate_mapping = [&]
		{
			return std::ranges::all_of(info.segs, [](const auto& seg)
			{
				return !seg.size || vm::check_addr(seg.addr, vm::page_allocated, seg.size);
			}) && std::ranges::all_of(guarded_loader.entries, [](const auto& entry)
			{
				return vm::check_addr(entry.first, vm::page_executable, 4);
			});
		};
		bool published = false;
		auto& dispatch = g_fxo->get<ppu_guarded_dispatch_table>();
		if (refresh && !guarded_loader.invalid)
		{
			auto commit = [&]
			{
				published = dispatch.publish_checked(guarded_publication, std::move(entries), [&]
				{
					return validate_mapping() && std::ranges::all_of(info.segs, [](const auto& seg)
					{
						return !seg.size || std::memcmp(seg.ptr, vm::get_super_ptr<const u8>(seg.addr), seg.size) == 0;
					});
				}, true);
			};
			const auto result = vm::try_with_guest_snapshot(refresh->request->recipe->ranges, +[](void* opaque) noexcept
			{
				(*static_cast<decltype(commit)*>(opaque))();
			}, &commit, &refresh->stamp);
			if (result != vm::guest_snapshot_result::ok && !vm::guest_snapshot_retryable(result))
				dispatch.abandon_refresh(refresh->request);
			refresh->published = published;
		}
		else if (!guarded_loader.invalid)
		{
			published = dispatch.publish_checked(guarded_publication, std::move(entries), validate_mapping);
		}
		if (!published)
			ppu_log.warning("LLVM: guarded publication declined at 0x%x; keeping dispatch fallback", info.segs[0].addr);

		// Entries and active gateways are the only owners once linking finishes.
		// A dirty generation can now be reclaimed without unloading its PRX.
		jit_mod.symbol_resolvers.clear();
		jits.clear();
	}

	// Find a BLR-only function in order to copy it to all BLRs (some games need it)
	if (!guarded)
	{
		for (const auto& func : info.get_funcs())
		{
			if (func.size == 4 && *info.get_ptr<u32>(func.addr) == ppu_instructions::BLR())
			{
				BLR_func = ppu_read(func.addr);
				break;
			}
		}
	}

	if (is_first)
	{
		jit_mod.init = true;
	}

	if (BLR_func)
	{
		auto inst_ptr = info.get_ptr<u32>(info.segs[0].addr);

		for (u32 addr = info.segs[0].addr; addr < info.segs[0].addr + info.segs[0].size; addr += 4, inst_ptr++)
		{
			if (*inst_ptr == ppu_instructions::BLR() && reinterpret_cast<uptr>(ppu_read(addr)) == reinterpret_cast<uptr>(ppu_recompiler_fallback_ghc))
			{
				write_to_ptr_unsafe<ppu_intrp_func_t>(ppu_ptr(addr), BLR_func);
			}
		}
	}

	if (showing_only_apply_stage)
	{
		// Done
		g_progr_pdone++;
	}

	return compiled_new;
#else
	fmt::throw_exception("LLVM is not available in this build.");
#endif
}

static bool ppu_initialize2(jit_compiler& jit, const ppu_module<lv2_obj>& module_part, const std::string& cache_path, const std::string& obj_name, bool recoverable)
{
#ifdef LLVM_AVAILABLE
	using namespace llvm;

	// Create LLVM module
	std::unique_ptr<Module> _module = std::make_unique<Module>(obj_name, jit.get_context());

	// Initialize target
	_module->setTargetTriple(Triple(jit_compiler::triple1()));
	_module->setDataLayout(jit.get_engine().getTargetMachine()->createDataLayout());
#ifdef RPCS3_PS5
	ppu_log.notice("PS5 LLVM stage: module layout ready");
#endif

	// Initialize translator
	PPUTranslator translator(jit.get_context(), _module.get(), module_part, jit.get_engine());

	// Define some types
	const auto _func = FunctionType::get(translator.get_type<void>(), {
		translator.get_type<u8*>(), // Exec base
		translator.get_type<u8*>(), // PPU context
		translator.get_type<u64>(), // Segment address (for PRX)
		translator.get_type<u8*>(), // Memory base
		translator.get_type<u64>(), // r0
		translator.get_type<u64>(), // r1
		translator.get_type<u64>(), // r2
		}, false);

	// Difference between function name and current location
	const u32 reloc = module_part.is_relocatable ? ::at32(module_part.segs, 0).addr : 0;

	// Initialize function list
	for (const auto& func : module_part.get_funcs())
	{
		if (func.size)
		{
			if (std::ranges::contains(module_part.excluded_funcs, func.addr))
			{
				continue;
			}

			const auto f = cast<Function>(_module->getOrInsertFunction(fmt::format("__0x%x", func.addr - reloc), _func).getCallee());
			f->setCallingConv(CallingConv::GHC);
			f->addParamAttr(1, llvm::Attribute::NoAlias);
			f->addFnAttr(Attribute::NoUnwind);
		}
	}

	{
		if (g_cfg.core.ppu_debug)
		{
			translator.build_interpreter();
		}

		// Create the analysis managers.
		// These must be declared in this order so that they are destroyed in the
		// correct order due to inter-analysis-manager references.
		LoopAnalysisManager lam;
		FunctionAnalysisManager fam;
		CGSCCAnalysisManager cgam;
		ModuleAnalysisManager mam;

		// Create the new pass manager builder.
		// Take a look at the PassBuilder constructor parameters for more
		// customization, e.g. specifying a TargetMachine or various debugging
		// options.
		PassBuilder pb;

		// Register all the basic analyses with the managers.
		pb.registerModuleAnalyses(mam);
		pb.registerCGSCCAnalyses(cgam);
		pb.registerFunctionAnalyses(fam);
		pb.registerLoopAnalyses(lam);
		pb.crossRegisterProxies(lam, fam, cgam, mam);

		FunctionPassManager fpm;
		// Basic optimizations
		fpm.addPass(EarlyCSEPass());

		u32 guest_code_size = 0;
		u32 min_addr = umax;
		u32 max_addr = 0;
		u32 num_func = 0;

		// Translate functions
		// Start with the lowest bound of the module, function list is sorted
		for (const auto& mod_func : module_part.get_funcs())
		{
			if (Emu.IsStopped())
			{
				ppu_log.success("LLVM: Translation cancelled");
				return false;
			}

			if (mod_func.size)
			{
				if (std::ranges::contains(module_part.excluded_funcs, mod_func.addr))
				{
					continue;
				}

				num_func++;
				guest_code_size += mod_func.size;
				max_addr = std::max<u32>(max_addr, mod_func.addr + mod_func.size);
				min_addr = std::min<u32>(min_addr, mod_func.addr);

				// Translate
				if ([[maybe_unused]] const auto func = translator.Translate(mod_func))
				{
#ifdef ARCH_X64 // TODO
					// Run optimization passes
					fpm.run(*func, fam);
#endif // ARCH_X64
				}
				else
				{
					if (!recoverable)
						Emu.Pause();
					return false;
				}
			}
		}

		// Run this only in one module for all functions compiled
		if (module_part.jit_bounds)
		{
			if ([[maybe_unused]] const auto func = translator.GetSymbolResolver(module_part))
			{
#ifdef ARCH_X64 // TODO
				// Run optimization passes
				fpm.run(*func, fam);
#endif // ARCH_X64
			}
			else
			{
				if (!recoverable)
					Emu.Pause();
				return false;
			}
		}

		//legacy::PassManager mpm;

		// Remove unused functions, structs, global variables, etc
		//mpm.add(createStripDeadPrototypesPass());
		//mpm.add(createFunctionInliningPass());
		//mpm.add(createDeadInstEliminationPass());
		//mpm.run(*module);

		std::string result;
		raw_string_ostream out(result);

		if (g_cfg.core.llvm_logs)
		{
			out << *_module; // print IR
			fs::write_file(cache_path + obj_name + ".log", fs::rewrite, out.str());
			result.clear();
		}

		if (verifyModule(*_module, &out))
		{
			out.flush();
			ppu_log.error("LLVM: Verification failed for %s:\n%s", obj_name, result);
			if (!recoverable)
				Emu.CallFromMainThread([]{ Emu.GracefulShutdown(false, true); });
			return false;
		}

		ppu_log.notice("LLVM: %zu functions generated (code_size=0x%x, num_func=%d, max_addr(-)min_addr=0x%x)", _module->getFunctionList().size(), guest_code_size, num_func, max_addr - min_addr);
	}

#ifdef RPCS3_PS5
	ppu_log.notice("PS5 LLVM stage: object generation begin");
#endif
	// Load or compile module
	if (recoverable)
	{
		std::string error;
		if (!jit.try_add(std::move(_module), cache_path, error))
		{
			ppu_log.warning("LLVM: Private module compilation refused for '%s': %s", obj_name, error);
			return false;
		}
	}
	else
	{
		jit.add(std::move(_module), cache_path);
	}
#ifdef RPCS3_PS5
	ppu_log.notice("PS5 LLVM stage: object generation returned");
#endif
	return true;
#else
	return false;
#endif // LLVM_AVAILABLE
}
