#include "util/types.hpp"
#include "util/sysinfo.hpp"
#include "Utilities/Thread.h"
#include "JIT.h"
#include "StrFmt.h"
#include "File.h"
#include "util/logs.hpp"
#include "mutex.h"
#include "util/vm.hpp"
#include "util/asm.hpp"
#include "Crypto/unzip.h"

#include <bit>
#include <charconv>
#include <new>

#if defined(__APPLE__)
#include <pthread.h>
#elif defined(ANDROID)
#include "util/cctype.hpp"
#endif

LOG_CHANNEL(jit_log, "JIT");

extern "C" void recompiler_llvm_setup_step(const char* step)
{
    jit_log.notice("PS5 LLVM setup: %s", step);
}


#ifdef LLVM_AVAILABLE

#include <unordered_map>

#ifdef _MSC_VER
#pragma warning(push, 0)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#pragma GCC diagnostic ignored "-Wredundant-decls"
#pragma GCC diagnostic ignored "-Weffc++"
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
#endif
#include <llvm/Support/CodeGen.h>
#include "llvm/Support/TargetSelect.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/ExecutionEngine/ExecutionEngine.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/ExecutionEngine/ObjectCache.h"
#include "llvm/ExecutionEngine/JITEventListener.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Object/SymbolSize.h"
#if defined(ARCH_X64) && (defined(RPCS3_PS5) || (defined(__linux__) && !defined(__ANDROID__)))
#include "JITLLVMRemote.h"
#include <llvm-c/Core.h>
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Target/TargetMachine.h"
#endif
#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

#ifdef ARCH_ARM64
#include "Emu/CPU/Backends/AArch64/AArch64Common.h"
#endif

namespace
{
	thread_local std::string* g_llvm_fatal_message = nullptr;

	template <typename F>
	bool run_recoverable_llvm(F&& func, std::string& error)
	{
		error.clear();

		// Run LLVM codegen in a disposable thread. If LLVM invokes the fatal
		// handler, only this helper thread exits.
		named_thread worker("LLVM JIT", [&]()
		{
#if defined(__APPLE__)
			pthread_jit_write_protect_np(false);
#endif
			g_llvm_fatal_message = &error;

			std::forward<F>(func)();

			g_llvm_fatal_message = nullptr;
#if defined(__APPLE__)
			pthread_jit_write_protect_np(true);
#endif
		});

		worker();
		const bool result = static_cast<thread_state>(worker) == thread_state::finished;

		if (!result && error.empty())
		{
			error = "LLVM crash recovery invoked";
		}

		return result;
	}
}

const bool jit_initialize = []() -> bool
{
	llvm::InitializeNativeTarget();
	llvm::InitializeNativeTargetAsmPrinter();
	llvm::InitializeNativeTargetAsmParser();
	LLVMLinkInMCJIT();
	return true;
}();

[[noreturn]] static void null(const char* name)
{
	fmt::throw_exception("Null function: %s", name);
}

namespace vm
{
	extern u8* const g_sudo_addr;
}

static shared_mutex null_mtx;

static std::unordered_map<std::string, u64> null_funcs;

static u64 make_null_function(const std::string& name)
{
	if (name.starts_with("__0x"))
	{
		u32 addr = -1;
		auto res = std::from_chars(name.c_str() + 4, name.c_str() + name.size(), addr, 16);

		if (res.ec == std::errc() && res.ptr == name.c_str() + name.size() && addr < 0x8000'0000)
		{
			fmt::throw_exception("Unhandled symbols cementing! (name='%s'", name);
		}
	}

	std::lock_guard lock(null_mtx);

	if (u64& func_ptr = null_funcs[name]) [[likely]]
	{
		// Already exists
		return func_ptr;
	}
	else
	{
		using namespace asmjit;

		// Build a "null" function that contains its name
		const auto func = build_function_asm<void (*)()>("NULL", [&](native_asm& c, auto& args)
		{
#if defined(ARCH_X64)
			Label data = c.newLabel();
			c.lea(args[0], x86::qword_ptr(data, 0));
			c.jmp(Imm(&null));
			c.align(AlignMode::kCode, 16);
			c.bind(data);

			// Copy function name bytes
			for (char ch : name)
				c.db(ch);
			c.db(0);
			c.align(AlignMode::kData, 16);
#else
			// AArch64 implementation
			Label data = c.newLabel();
			Label jump_address = c.newLabel();
			c.ldr(args[0], arm::ptr(data, 0));
			c.ldr(a64::x14, arm::ptr(jump_address, 0));
			c.br(a64::x14);

			// Data frame
			c.align(AlignMode::kCode, 16);
			c.bind(jump_address);
			c.embedUInt64(reinterpret_cast<u64>(&null));

			c.align(AlignMode::kData, 16);
			c.bind(data);
			c.embed(name.c_str(), name.size());
			c.embedUInt8(0U);
			c.align(AlignMode::kData, 16);
#endif
		});

		func_ptr = reinterpret_cast<u64>(func);
		return func_ptr;
	}
}

struct JITAnnouncer : llvm::JITEventListener
{
	void notifyObjectLoaded(u64, const llvm::object::ObjectFile& obj, const llvm::RuntimeDyld::LoadedObjectInfo& info) override
	{
		using namespace llvm;

		object::OwningBinary<object::ObjectFile> debug_obj_ = info.getObjectForDebug(obj);
		if (!debug_obj_.getBinary())
		{
#ifdef __linux__
			jit_log.error("LLVM: Failed to announce JIT events (no debug object)");
#endif
			return;
		}

		const object::ObjectFile& debug_obj = *debug_obj_.getBinary();

		for (const auto& [sym, size] : computeSymbolSizes(debug_obj))
		{
			Expected<object::SymbolRef::Type> type_ = sym.getType();
			if (!type_ || *type_ != object::SymbolRef::ST_Function)
				continue;

			Expected<StringRef> name = sym.getName();
			if (!name)
				continue;

			Expected<u64> addr = sym.getAddress();
			if (!addr)
				continue;

			jit_announce(*addr, size, {name->data(), name->size()});
		}
	}
};

#ifndef __PROSPERO__
static atomic_t<usz> s_min_memory_reserve_addr = u64{128} << 32;
#endif

// Simple memory manager
struct MemoryManager1 : llvm::RTDyldMemoryManager
{
	// 256 MiB for code or data
	static constexpr u64 c_max_size = 0x1000'0000;

	// Allocation unit (2M)
	static constexpr u64 c_page_size = 2 * 1024 * 1024;
	const u64 m_section_size;

	// Reserve 256 MiB blocks
	void* m_code_mems = nullptr;
	void* m_data_ro_mems = nullptr;
	void* m_data_rw_mems = nullptr;

	u64 code_ptr = 0;
	u64 data_ro_ptr = 0;
	u64 data_rw_ptr = 0;

	// First fallback for non-existing symbols
	// May be a memory container internally
	std::function<u64(const std::string&)> m_symbols_cement;

	MemoryManager1(std::function<u64(const std::string&)> symbols_cement = {}, bool recoverable_private = false) noexcept
		: m_section_size(recoverable_private ? c_page_size : c_max_size)
		, m_symbols_cement(std::move(symbols_cement))
	{
		u8* ptr = nullptr;
		if (recoverable_private)
		{
			ptr = static_cast<u8*>(utils::memory_reserve(m_section_size * 3, true));
			if (!ptr)
				return;
		}
		else
		{
#ifdef __PROSPERO__
			ptr = ensure(static_cast<u8*>(utils::memory_reserve(m_section_size * 3, true)), "JIT memory manager: out of address space");
#else
			// Reserve in advancing memory to prevent reuse of address space, see jit_announce.
			while (!ptr)
			{
				ptr = static_cast<u8*>(utils::memory_reserve(m_section_size * 3, reinterpret_cast<void*>(s_min_memory_reserve_addr.fetch_add(m_section_size * 3)), false, true));
			}
#endif
		}
		m_code_mems = ptr;
		m_data_rw_mems = ptr + m_section_size;
	}

	MemoryManager1(const MemoryManager1&) = delete;

	MemoryManager1& operator=(const MemoryManager1&) = delete;

	~MemoryManager1() override
	{
		if (m_code_mems)
			utils::memory_release(m_code_mems, m_section_size * 3);
	}

	llvm::JITSymbol findSymbol(const std::string& name) override
	{
		u64 addr = RTDyldMemoryManager::getSymbolAddress(name);

		if (!addr && m_symbols_cement)
		{
			addr = m_symbols_cement(name);
		}

		if (!addr)
		{
			addr = make_null_function(name);

			if (!addr)
			{
				fmt::throw_exception("Failed to link '%s'", name);
			}
		}

		return {addr, llvm::JITSymbolFlags::Exported};
	}

	u8* allocate(u64& alloc_pos, void* block, uptr size, u64 align, utils::protection prot)
	{
		align = align ? align : 16;

		const u64 sizea = utils::align(size, align);

		if (!size || !std::has_single_bit(align) || align > c_page_size || sizea > m_section_size || sizea < size)
		{
			jit_log.fatal("Unsupported size/alignment (size=0x%x, align=0x%x)", size, align);
			return nullptr;
		}

		u64 oldp = alloc_pos;

		const u64 olda = utils::align(oldp, align);
		if (oldp > m_section_size || olda > m_section_size || sizea > m_section_size - olda)
		{
			fmt::throw_exception("Out of JIT section memory (size=0x%x, align=0x%x)", size, align);
		}

		const u64 newp = olda + sizea;

		constexpr usz page_quarter = c_page_size / 4;

		// Optimization: split the first allocation to 512 KiB for single-module compilers
		if (oldp < c_page_size && align < page_quarter && (std::min(newp, c_page_size) - 1) / page_quarter != (oldp - 1) / page_quarter)
		{
			const u64 pagea = utils::align(oldp, page_quarter);
			const u64 psize = utils::align(std::min(newp, c_page_size) - pagea, page_quarter);
			utils::memory_commit(static_cast<u8*>(block) + pagea, psize, prot);

			// Advance
			oldp = pagea + psize;
		}

		if ((newp - 1) / c_page_size != (oldp - 1) / c_page_size)
		{
			// Allocate pages on demand
			const u64 pagea = utils::align(oldp, c_page_size);
			const u64 psize = utils::align(newp - pagea, c_page_size);
			utils::memory_commit(static_cast<u8*>(block) + pagea, psize, prot);
		}

		alloc_pos = newp;
		return static_cast<u8*>(block) + olda;
	}

	u8* allocateCodeSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/) override
	{
		return allocate(code_ptr, m_code_mems, size, align, utils::protection::wx);
	}

	u8* allocateDataSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/, bool is_ro) override
	{
		if (is_ro)
		{
			// Disabled
			//return allocate(data_ro_ptr, m_data_ro_mems, size, align, utils::protection::rw);
		}

		return allocate(data_rw_ptr, m_data_rw_mems, size, align, utils::protection::rw);
	}

	bool finalizeMemory(std::string* = nullptr) override
	{
		return false;
	}

	void registerEHFrames(u8*, u64, usz) override
	{
	}

	void deregisterEHFrames() override
	{
	}
};

// Simple memory manager
struct MemoryManager2 : llvm::RTDyldMemoryManager
{
	// First fallback for non-existing symbols
	// May be a memory container internally
	std::function<u64(const std::string&)> m_symbols_cement;

	MemoryManager2(std::function<u64(const std::string&)> symbols_cement = {}) noexcept
		: m_symbols_cement(std::move(symbols_cement))
	{
	}

	~MemoryManager2() override
	{
	}

	llvm::JITSymbol findSymbol(const std::string& name) override
	{
		u64 addr = RTDyldMemoryManager::getSymbolAddress(name);

		if (!addr && m_symbols_cement)
		{
			addr = m_symbols_cement(name);
		}

		if (!addr)
		{
			addr = make_null_function(name);

			if (!addr)
			{
				fmt::throw_exception("Failed to link '%s' (MM2)", name);
			}
		}

		return {addr, llvm::JITSymbolFlags::Exported};
	}

	u8* allocateCodeSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/) override
	{
		return jit_runtime::alloc(size, align, true);
	}

	u8* allocateDataSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/, bool /*is_ro*/) override
	{
		return jit_runtime::alloc(size, align, false);
	}

	bool finalizeMemory(std::string* = nullptr) override
	{
		return false;
	}

	void registerEHFrames(u8*, u64, usz) override
	{
	}

	void deregisterEHFrames() override
	{
	}
};

// Helper class
class ObjectCache final : public llvm::ObjectCache
{
	const std::string& m_path;
	const std::add_pointer_t<jit_compiler> m_compiler = nullptr;

public:
	ObjectCache(const std::string& path, jit_compiler* compiler = nullptr)
		: m_path(path)
		, m_compiler(compiler)
	{
	}

	~ObjectCache() override = default;

	void notifyObjectCompiled(const llvm::Module* _module, llvm::MemoryBufferRef obj) override
	{
		std::string name = m_path;

		name.append(_module->getName());
		//fs::file(name, fs::rewrite).write(obj.getBufferStart(), obj.getBufferSize());
		name.append(".gz");

		if (!obj.getBufferSize())
		{
			jit_log.error("LLVM: Nothing to write: %s", name);
			return;
		}

		ensure(m_compiler);

		fs::pending_file module_file;

		if (!module_file.open((name)))
		{
			jit_log.error("LLVM: Failed to create module file: %s (%s)", name, fs::g_tls_error);
			return;
		}

		// Bold assumption about upper limit of space consumption
		const usz max_size = obj.getBufferSize() * 4;

		if (!m_compiler->add_sub_disk_space(0 - max_size))
		{
			jit_log.error("LLVM: Failed to create module file: %s (not enough disk space left)", name);
			return;
		}

		if (!zip(obj.getBufferStart(), obj.getBufferSize(), module_file.file))
		{
			jit_log.error("LLVM: Failed to compress module: %s", std::string(_module->getName()));
			return;
		}

		jit_log.trace("LLVM: Created module: %s", std::string(_module->getName()));

		// Restore space that was overestimated
		ensure(m_compiler->add_sub_disk_space(max_size - module_file.file.size()));
		module_file.commit();
	}

	static std::unique_ptr<llvm::MemoryBuffer> load(const std::string& path)
	{
		if (fs::file cached{path + ".gz", fs::read})
		{
			const std::vector<u8> cached_data = cached.to_vector<u8>();

			if (cached_data.size() < 18) [[unlikely]] // gzip header + trailer
			{
				return nullptr;
			}

			std::unique_ptr<llvm::WritableMemoryBuffer> buf;

			// Get out size from trailer
			const u32 out_size = read_from_ptr<u32>(cached_data, cached_data.size() - 4);
			if (out_size != 0 && out_size <= cached_data.size() * 1032) // Check for impossible sizes
			{
				buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(out_size);
			}

			if (!buf || !unzip(cached_data.data(), cached_data.size(), reinterpret_cast<u8*>(buf->getBufferStart()), out_size))
			{
				jit_log.error("LLVM: Failed to unzip module directly into the buffer: '%s'", path);

				// Try again with old unzip method
				const std::vector<u8> out = unzip(cached_data);
				if (out.empty())
				{
					jit_log.error("LLVM: Failed to unzip module: '%s'", path);
					return nullptr;
				}

				buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(out.size());
				std::memcpy(buf->getBufferStart(), out.data(), out.size());
			}

			return buf;
		}

		if (fs::file cached{path, fs::read})
		{
			if (cached.size() == 0) [[unlikely]]
			{
				return nullptr;
			}

			auto buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(cached.size());
			cached.read(buf->getBufferStart(), buf->getBufferSize());
			return buf;
		}

		return nullptr;
	}

	std::unique_ptr<llvm::MemoryBuffer> getObject(const llvm::Module* _module) override
	{
		std::string path = m_path;
		path.append(_module->getName().data());

		if (auto buf = load(path))
		{
			jit_log.notice("LLVM: Loaded module: %s", _module->getName().data());
			return buf;
		}

		return nullptr;
	}
};

std::string jit_compiler::cpu(std::string_view _cpu)
{
	std::string m_cpu = std::string(_cpu);

	if (m_cpu.empty())
	{
		m_cpu = llvm::sys::getHostCPUName().str();

		if (m_cpu == "generic")
		{
			// Try to detect a best match based on other criteria
			m_cpu = fallback_cpu_detection();
		}

		if (m_cpu == "sandybridge" ||
			m_cpu == "ivybridge" ||
			m_cpu == "haswell" ||
			m_cpu == "broadwell" ||
			m_cpu == "skylake" ||
			m_cpu == "skylake-avx512" ||
			m_cpu == "cascadelake" ||
			m_cpu == "cooperlake" ||
			m_cpu == "cannonlake" ||
			m_cpu == "icelake" ||
			m_cpu == "icelake-client" ||
			m_cpu == "icelake-server" ||
			m_cpu == "tigerlake" ||
			m_cpu == "rocketlake" ||
			m_cpu == "alderlake" ||
			m_cpu == "raptorlake" ||
			m_cpu == "meteorlake")
		{
			// Downgrade if AVX is not supported by some chips
			if (!utils::has_avx())
			{
				m_cpu = "nehalem";
			}
		}

		if (m_cpu == "skylake-avx512" ||
			m_cpu == "cascadelake" ||
			m_cpu == "cooperlake" ||
			m_cpu == "cannonlake" ||
			m_cpu == "icelake" ||
			m_cpu == "icelake-client" ||
			m_cpu == "icelake-server" ||
			m_cpu == "tigerlake" ||
			m_cpu == "rocketlake")
		{
			// Downgrade if AVX-512 is disabled or not supported
			if (!utils::has_avx512())
			{
				m_cpu = "skylake";
			}
		}

		if (m_cpu == "znver1" && utils::has_clwb())
		{
			// Upgrade
			m_cpu = "znver2";
		}

		if ((m_cpu == "znver3" || m_cpu == "goldmont" || m_cpu == "alderlake" || m_cpu == "raptorlake" || m_cpu == "meteorlake") && utils::has_avx512_icl())
		{
			// Upgrade
			m_cpu = "icelake-client";
		}

		if (m_cpu == "goldmont" && utils::has_avx2())
		{
			// Upgrade
			m_cpu = "alderlake";
		}
	}

	return m_cpu;
}

std::string jit_compiler::triple1()
{
#if defined(_WIN32)
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#elif defined(__APPLE__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif (defined(__ANDROID__) || defined(__APPLE__)) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-android"); // Set environment to android to reserve x18
#elif defined(__ANDROID__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-android");
#else
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#endif
}

std::string jit_compiler::triple2()
{
#if defined(_WIN32) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif defined(_WIN32) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-gnu");
#elif defined(__APPLE__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif (defined(__ANDROID__) || defined(__APPLE__)) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-android"); // Set environment to android to reserve x18
#elif defined(__ANDROID__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-android"); // Set environment to android to reserve x18
#else
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#endif
}

bool jit_compiler::add_sub_disk_space(ssz space)
{
	if (space >= 0)
	{
		ensure(m_disk_space.fetch_add(space) < ~static_cast<usz>(space));
		return true;
	}

	return m_disk_space.fetch_op([sub_size = static_cast<usz>(0 - space)](usz& val)
	{
		if (val >= sub_size)
		{
			val -= sub_size;
			return true;
		}

		return false;
	}).second;
}

jit_compiler::jit_compiler(const std::unordered_map<std::string, u64>& _link, std::string_view _cpu, u32 flags, std::function<u64(const std::string&)> symbols_cement) noexcept
	: jit_compiler(_link, _cpu, flags, std::move(symbols_cement), init_mode::ordinary)
{
}

std::unique_ptr<jit_compiler> jit_compiler::create_private(std::string_view cpu)
{
	auto jit = std::unique_ptr<jit_compiler>(new (std::nothrow) jit_compiler({}, cpu, 1, {}, init_mode::private_leaf));
	if (jit && jit->m_engine)
		return jit;

	return {};
}

jit_compiler::jit_compiler(const std::unordered_map<std::string, u64>& _link, std::string_view _cpu, u32 flags,
	std::function<u64(const std::string&)> symbols_cement, init_mode mode)
	: m_context(new llvm::LLVMContext)
	, m_cpu(cpu(_cpu))
{
#ifdef RPCS3_PS5
if (flags & 0x1)
	jit_log.notice("PS5 LLVM stage: worker constructor entered");
#endif
	[[maybe_unused]] static const bool s_install_llvm_error_handler = []()
	{
		llvm::remove_fatal_error_handler();
		llvm::install_fatal_error_handler([](void*, const char* msg, bool)
		{
			const std::string_view out = msg ? msg : "";
			jit_log.error("RECOMPILER_LLVM_FATAL: %s", out);

			if (g_llvm_fatal_message)
			{
				*g_llvm_fatal_message = out;
				thread_ctrl::silent_exit();
			}

			fmt::throw_exception("LLVM Emergency Exit Invoked: '%s'", out);
		}, nullptr);

		return true;
	}();

	std::string result;

	auto null_mod = std::make_unique<llvm::Module> ("null_", *m_context);
	null_mod->setTargetTriple(llvm::Triple(jit_compiler::triple1()));

	std::unique_ptr<llvm::RTDyldMemoryManager> mem;

	if (_link.empty())
	{
		// Auxiliary JIT (does not use custom memory manager, only writes the objects)
		if (flags & 0x1)
		{
			auto private_memory = std::make_unique<MemoryManager1>(std::move(symbols_cement), mode == init_mode::private_leaf);
			if (!private_memory->m_code_mems)
			{
				jit_log.warning("LLVM: could not reserve virtual memory for a private leaf engine");
				return;
			}
			mem = std::move(private_memory);
		}
		else
		{
			mem = std::make_unique<MemoryManager2>(std::move(symbols_cement));
			null_mod->setTargetTriple(llvm::Triple(jit_compiler::triple2()));
		}
	}
	else
	{
		mem = std::make_unique<MemoryManager1>(std::move(symbols_cement));
	}

	std::vector<std::string> attributes;

#if defined(ARCH_ARM64)
	// LLVM groups FEAT_SHA3 and FEAT_SHA512 under the same target feature
	if (utils::has_sha512() && utils::has_sha3())
		attributes.push_back("+sha3");
	else
		attributes.push_back("-sha3");

	if (utils::has_dotprod())
		attributes.push_back("+dotprod");
	else
		attributes.push_back("-dotprod");

	// The recompilers emit i8mm intrinsics (e.g. ummla) gated on utils::has_i8mm().
	// The JIT target features must advertise i8mm too, otherwise the backend fails
	// with "Cannot select: intrinsic %llvm.aarch64.neon.ummla" whenever the resolved
	// -mcpu does not already imply it (e.g. the cortex-a78 fallback on Apple silicon).
	if (utils::has_i8mm())
		attributes.push_back("+i8mm");
	else
		attributes.push_back("-i8mm");

	if (utils::has_sve())
		attributes.push_back("+sve");
	else
		attributes.push_back("-sve");

	if (utils::has_sve2())
		attributes.push_back("+sve2");
	else
		attributes.push_back("-sve2");
#endif

	{
#ifdef RPCS3_PS5
		if (flags & 0x1)
			jit_log.notice("PS5 LLVM stage: engine creation begin");
#endif
		llvm::EngineBuilder builder(std::move(null_mod));
		if (flags & 0x1)
			recompiler_llvm_setup_step("builder constructed");
		builder.setErrorStr(&result).setEngineKind(llvm::EngineKind::JIT);
		if (flags & 0x1)
			recompiler_llvm_setup_step("memory manager attach begin");
		builder.setMCJITMemoryManager(std::move(mem));
		if (flags & 0x1)
			recompiler_llvm_setup_step("memory manager attach returned");
		builder.setOptLevel(llvm::CodeGenOptLevel::Aggressive)
			.setCodeModel(flags & 0x2 ? llvm::CodeModel::Large : llvm::CodeModel::Small)
#ifdef __APPLE__
			//.setCodeModel(llvm::CodeModel::Large)
#endif
			.setRelocationModel(llvm::Reloc::Model::PIC_)
			.setMAttrs(attributes)
			.setMCPU(m_cpu);
		if (flags & 0x1)
			recompiler_llvm_setup_step("builder options ready");
		auto* target = builder.selectTarget();
#ifdef RPCS3_PS5
		if (flags & 0x1)
			jit_log.notice("PS5 LLVM stage: target selection returned (target=%s)", target ? "present" : "absent");
#endif
		if (target || mode == init_mode::ordinary)
			m_engine.reset(builder.create(target));
	}
#ifdef RPCS3_PS5
	if (flags & 0x1)
		jit_log.notice("PS5 LLVM stage: engine creation returned");
#endif

	if (!m_engine)
	{
		if (mode == init_mode::private_leaf)
		{
			jit_log.warning("LLVM: failed to create a private leaf engine: %s", result);
			return;
		}

		fmt::throw_exception("LLVM: Failed to create ExecutionEngine: %s", result);
	}

	if (!_link.empty())
	{
		for (auto&& [name, addr] : _link)
		{
			m_engine->updateGlobalMapping(name, addr);
		}
	}

	if (!_link.empty() || !(flags & 0x1))
	{
		m_engine->RegisterJITEventListener(llvm::JITEventListener::createIntelJITEventListener());
		m_engine->RegisterJITEventListener(new JITAnnouncer);
	}

	fs::device_stat stats{};

	if (fs::statfs(fs::get_cache_dir(), stats))
	{
		m_disk_space = stats.avail_free / 4;
	}
}

jit_compiler& jit_compiler::operator=(thread_state s) noexcept
{
	if (s == thread_state::destroying_context)
	{
		// Release resources explicitly
		m_engine.reset();
		m_context.reset();
	}

	return *this;
}

jit_compiler::~jit_compiler() noexcept
{
}

#if defined(ARCH_X64) && (defined(RPCS3_PS5) || (defined(__linux__) && !defined(__ANDROID__)))
std::string jit_compiler::spu_isolated_helper()
{
	const char* root = std::getenv("RPCS3_PS5_APP_ROOT");
	if (!root || !*root || !fs::is_file(std::string(root) + "/spu-llvm-isolate.enable"))
		return {};
	return std::string(root) + "/spu-llvm-emitter.elf";
}

static bool transportable_constant(const llvm::Value* value, llvm::SmallPtrSetImpl<const llvm::Value*>& seen)
{
	if (llvm::isa<llvm::InlineAsm>(value))
		return false;
	const auto* constant = llvm::dyn_cast<llvm::Constant>(value);
	if (!constant || llvm::isa<llvm::GlobalValue>(constant) || !seen.insert(value).second)
		return true;
	// Non-null literal addresses belong to one process only. Null and dynamic
	// guest addresses are handled by the original lowering.
	if (const auto* expr = llvm::dyn_cast<llvm::ConstantExpr>(constant); expr && expr->getOpcode() == llvm::Instruction::IntToPtr)
		return expr->isNullValue();
	for (const auto& operand : constant->operands())
	{
		if (!transportable_constant(operand.get(), seen))
			return false;
	}
	return true;
}

static bool transportable_module(const llvm::Module& module, bool startup)
{
	if (!module.getModuleInlineAsm().empty())
		return false;
	llvm::SmallPtrSet<const llvm::Value*, 32> seen;
	for (const auto& global : module.globals())
	{
		if (global.hasInitializer() && !transportable_constant(global.getInitializer(), seen))
			return false;
	}
	for (const auto& function : module)
	{
		for (const auto& block : function)
		{
			for (const auto& instruction : block)
			{
				if (llvm::isa<llvm::IntToPtrInst>(instruction) && llvm::isa<llvm::Constant>(instruction.getOperand(0))
					&& !llvm::cast<llvm::Constant>(instruction.getOperand(0))->isNullValue())
					return false;
				for (const auto& operand : instruction.operands())
				{
					if (const auto* code = llvm::dyn_cast<llvm::InlineAsm>(operand.get()))
					{
						// The x64 startup interpreter uses only the original GHC return thunk.
						const auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
						if (!startup || !call || call->getCalledOperand() != code || call->arg_size()
							|| function.getCallingConv() != llvm::CallingConv::GHC
							|| !code->getFunctionType()->getReturnType()->isVoidTy() || code->getFunctionType()->isVarArg()
							|| code->getAsmString() != "ret" || !code->getConstraintString().empty()
							|| !code->hasSideEffects() || code->isAlignStack() || code->canThrow()
							|| code->getDialect() != llvm::InlineAsm::AD_Intel)
							return false;
						continue;
					}
					if (!transportable_constant(operand.get(), seen))
						return false;
				}
			}
		}
	}
	return true;
}

std::vector<char> jit_compiler::emit_isolated_spu(llvm::Module& module, llvm::TargetMachine& target, bool startup)
{
	if ((startup && module.getName() != "spu_interpreter.obj") || !transportable_module(module, startup))
		return {};

	llvm::SmallVector<char, 0> object;
	llvm::raw_svector_ostream stream(object);
	llvm::legacy::PassManager passes;
	if (target.addPassesToEmitFile(passes, stream, nullptr, llvm::CodeGenFileType::ObjectFile))
		return {};
	passes.run(module);
	return {object.begin(), object.end()};
}

bool jit_compiler::link_isolated_spu(std::string_view bytes, std::span<isolated_spu_entry> entries, const std::string& helper,
	const std::function<u64(std::string_view)>& resolve_symbol, bool (*active)())
{
	if (bytes.empty() || bytes.size() > llvm_worker::payload_limit || entries.empty() || entries.front().name.empty()
		|| entries.size() > llvm_worker::link_entry_limit || !fs::is_file(helper))
		return false;

	auto buffer = llvm::MemoryBuffer::getMemBufferCopy({bytes.data(), bytes.size()}, entries.front().name);
	auto parsed = llvm::object::ObjectFile::createObjectFile(*buffer);
	if (!parsed)
	{
		llvm::consumeError(parsed.takeError());
		return false;
	}
	const auto& object = **parsed;
	if (!object.isELF() || !object.isRelocatableObject() || object.getArch() != llvm::Triple::x86_64 || !object.isLittleEndian())
		return false;
	std::vector<bool> found(entries.size());
	llvm_worker::link_symbols external;
	for (const auto& symbol : object.symbols())
	{
		if (active && !active())
			return false;
		auto name = symbol.getName();
		auto flags = symbol.getFlags();
		if (!name || !flags)
		{
			if (!name) llvm::consumeError(name.takeError());
			if (!flags) llvm::consumeError(flags.takeError());
			return false;
		}
		if (*flags & llvm::object::SymbolRef::SF_Undefined)
		{
			if (name->empty() || name->size() > llvm_worker::settings_limit ||
				external.size() >= llvm_worker::link_symbol_limit || !external.emplace(name->str(), 0).second)
				return false;
		}
		else
		{
			for (usz i = 0; i < entries.size(); i++)
			{
				if (entries[i].name.empty() || entries[i].name != std::string_view{name->data(), name->size()})
					continue;
				auto type = symbol.getType();
				auto section = symbol.getSection();
				auto value = symbol.getAddress();
				if (!type || !section || !value)
				{
					if (!type) llvm::consumeError(type.takeError());
					if (!section) llvm::consumeError(section.takeError());
					if (!value) llvm::consumeError(value.takeError());
					return false;
				}
				if (found[i] || *type != llvm::object::SymbolRef::ST_Function || *section == object.section_end()
					|| !(*section)->isText() || *value < (*section)->getAddress()
					|| *value - (*section)->getAddress() >= (*section)->getSize())
					return false;
				found[i] = true;
			}
		}
	}

	u64 allocation = 0;
	usz relocations = 0;
	for (const auto& section : object.sections())
	{
		if (section.getSize() > llvm_worker::payload_limit - allocation || section.getAlignment().value() > 0x4000)
			return false;
		allocation += section.getSize();
		for (const auto& relocation : section.relocations())
		{
			if (++relocations > 256 * 1024 || (relocations % 256 == 0 && active && !active()))
				return false;
			switch (relocation.getType())
			{
			case llvm::ELF::R_X86_64_NONE:
			case llvm::ELF::R_X86_64_64:
			case llvm::ELF::R_X86_64_PC32:
			case llvm::ELF::R_X86_64_PLT32:
			case llvm::ELF::R_X86_64_GOTPCREL:
			case llvm::ELF::R_X86_64_GOTPCRELX:
			case llvm::ELF::R_X86_64_REX_GOTPCRELX:
			case llvm::ELF::R_X86_64_32:
			case llvm::ELF::R_X86_64_32S:
				break;
			default:
				return false;
			}
		}
	}
	for (usz i = 0; i < entries.size(); i++)
	{
		if (!entries[i].name.empty() && !found[i])
			return false;
	}
	for (auto& [name, address] : external)
	{
		if (active && !active())
			return false;
		address = resolve_symbol(name);
		// Runtime helpers emitted by the backend, not declarations from RPCS3.
		if (!address && (name == "memcpy" || name == "memmove" || name == "memset" || name == "memcmp"))
			address = llvm::RTDyldMemoryManager::getSymbolAddressInProcess(name);
		if (!address)
		{
			jit_log.warning("SPU isolated LLVM: unresolved object symbol '%s'", name);
			return false;
		}
	}
	std::vector<std::string_view> names;
	names.reserve(entries.size());
	for (const auto& entry : entries)
		names.push_back(entry.name);
	std::vector<std::uint64_t> addresses(entries.size());
	unsigned major = 0, minor = 0, patch = 0;
	LLVMGetVersion(&major, &minor, &patch);
	const llvm_worker::target target{{}, {}, {}, major, minor, patch};
	const auto linked = llvm_worker::relocate(helper.c_str(), bytes, external, names,
		addresses, target, [](auto size, auto alignment, bool code) -> void*
		{
			return jit_runtime::alloc(size, alignment, code);
		}, std::chrono::seconds(2), active);
	if (linked != llvm_worker::result_code::ok)
	{
		if (linked != llvm_worker::result_code::busy && linked != llvm_worker::result_code::cancelled)
			jit_log.warning("SPU isolated LLVM: relocation rejected (stage=%u)", static_cast<unsigned>(linked));
		return false;
	}
	for (usz i = 0; i < entries.size(); i++)
		entries[i].address = addresses[i];
	return true;
}
#endif

void jit_compiler::add(std::unique_ptr<llvm::Module> _module, const std::string& path)
{
	ObjectCache cache{path, this};
	m_engine->setObjectCache(&cache);

	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));
	m_engine->generateCodeForModule(ptr);
	m_engine->setObjectCache(nullptr);

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}
}

bool jit_compiler::try_add(std::unique_ptr<llvm::Module> _module, const std::string& path, std::string& error)
{
	ObjectCache cache{path, this};
	m_engine->setObjectCache(&cache);

	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));

	const bool compiled = run_recoverable_llvm([&]()
	{
		m_engine->generateCodeForModule(ptr);
	}, error);
	m_engine->setObjectCache(nullptr);
	if (!compiled)
	{
		return false;
	}

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}

	return true;
}

void jit_compiler::add(std::unique_ptr<llvm::Module> _module)
{
	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));
	m_engine->generateCodeForModule(ptr);

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}
}

bool jit_compiler::try_add(std::unique_ptr<llvm::Module> _module, std::string& error)
{
	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));

	if (!run_recoverable_llvm([&]()
	{
		m_engine->generateCodeForModule(ptr);
	}, error))
	{
		return false;
	}

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}

	return true;
}

bool jit_compiler::add(const std::string& path)
{
	auto cache = ObjectCache::load(path);

	if (!cache)
	{
		jit_log.error("ObjectCache: Failed to read file. (path='%s', error=%s)", path, fs::g_tls_error);
		return false;
	}

	return add(std::move(cache), path);
}

bool jit_compiler::add(std::unique_ptr<llvm::MemoryBuffer> object, const std::string& path)
{
	if (!object)
	{
		jit_log.error("ObjectCache: Failed to add nullptr object for file. (path='%s')", path);
		return false;
	}

	if (auto object_file = llvm::object::ObjectFile::createObjectFile(*object))
	{
		m_engine->addObjectFile(llvm::object::OwningBinary<llvm::object::ObjectFile>(std::move(*object_file), std::move(object)));
		jit_log.trace("ObjectCache: Successfully added %s", path);
		return true;
	}
	else
	{
		jit_log.error("ObjectCache: Adding failed: %s (%s)", path, llvm::toString(object_file.takeError()));
		return false;
	}
}

std::unique_ptr<llvm::MemoryBuffer> jit_compiler::load_object(const std::string& path)
{
	if (auto cache = ObjectCache::load(path))
	{
		if (auto object_file = llvm::object::ObjectFile::createObjectFile(*cache))
		{
			return cache;
		}
		else
		{
			llvm::consumeError(object_file.takeError());
		}

		// Remove cached and uncached file
		const bool removed_gz = fs::remove_file(path + ".gz");
		const bool removed = fs::remove_file(path);

		if (removed_gz || removed)
		{
			jit_log.error("ObjectCache: Removed damaged file: %s", path);
		}
	}

	return nullptr;
}

void jit_compiler::update_global_mapping(const std::string& name, u64 addr)
{
	m_engine->updateGlobalMapping(name, addr);
}

void jit_compiler::fin()
{
	m_engine->finalizeObject();
}

bool jit_compiler::try_fin(std::string& error)
{
	return run_recoverable_llvm([&]()
	{
		m_engine->finalizeObject();
	}, error);
}

u64 jit_compiler::get(const std::string& name)
{
	return m_engine->getGlobalValueAddress(name);
}

const char * fallback_cpu_detection()
{
#if defined(ARCH_X64)
	// If we got here we either have a very old and outdated CPU or a new CPU that has not been seen by LLVM yet.
	const std::string brand = utils::get_cpu_brand();
	const auto family = utils::get_cpu_family();
	const auto model = utils::get_cpu_model();

	jit_log.error("CPU wasn't identified by LLVM, brand = %s, family = 0x%x, model = 0x%x", brand, family, model);

	if (brand.starts_with("AMD"))
	{
		switch (family)
		{
		case 0x10:
		case 0x12: // Unimplemented in LLVM
			return "amdfam10";
		case 0x15:
			// Bulldozer class, includes piledriver, excavator, steamroller, etc
			return utils::has_avx2() ? "bdver4" : "bdver1";
		case 0x17:
		case 0x18:
			// No major differences between znver1 and znver2, return the lesser
			return "znver1";
		case 0x19:
			// Models 0-Fh are zen3 as are 20h-60h. The rest we can assume are zen4
			return ((model >= 0x20 && model <= 0x60) || model < 0x10) ? "znver3" : "znver4";
		case 0x1a:
			// Only one generation in family 1a so far, zen5, which we do not support yet.
			// Return zen4 as a workaround until the next LLVM upgrade.
			return "znver4";
		default:
			// Safest guesses
			return utils::has_avx512() ? "znver4" :
			       utils::has_avx2()   ? "znver1" :
			       utils::has_avx()    ? "bdver1" :
			                             "nehalem";
		}
	}
	else if (brand.find("Intel") != std::string::npos)
	{
		if (!utils::has_avx())
		{
			return "nehalem";
		}
		if (!utils::has_avx2())
		{
			return "ivybridge";
		}
		if (!utils::has_avx512())
		{
			return "skylake";
		}
		if (utils::has_avx512_icl())
		{
			return "cannonlake";
		}
		return "icelake-client";
	}
	else if (brand.starts_with("VirtualApple"))
	{
		// No AVX. This will change in MacOS 15+, at which point we may revise this.
		return utils::has_avx() ? "haswell" : "nehalem";
	}

#elif defined(ARCH_ARM64)
#ifdef ANDROID
	static std::string s_result = []() -> std::string
	{
		std::string result = aarch64::get_cpu_name();
		if (result.empty())
		{
			return "cortex-a78";
		}

		std::transform(result.begin(), result.end(), result.begin(), utils::tolower<char>);
		return result;
	}();

	return s_result.c_str();
#else
	// TODO: Read the data from /proc/cpuinfo. ARM CPU registers are not accessible from usermode.
	// This will be a pain when supporting snapdragon on windows but we'll cross that bridge when we get there.
	// Require at least armv8-2a. Older chips are going to be useless anyway.
	return "cortex-a78";
#endif
#endif

	// Failed to guess, use generic fallback
	return "generic";
}

#endif // LLVM_AVAILABLE
