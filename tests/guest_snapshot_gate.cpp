#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_set>
#include <sys/mman.h>
#include <unistd.h>

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using u128 = __uint128_t;
using usz = std::size_t;
constexpr struct unsigned_max
{
	template <typename T>
	constexpr operator T() const { return std::numeric_limits<T>::max(); }
	template <typename T>
	friend constexpr bool operator==(T value, unsigned_max) { return value == std::numeric_limits<T>::max(); }
} umax{};

template <typename T, std::size_t Alignment = alignof(T)>
struct alignas(Alignment) atomic_t
{
	std::atomic<T> value{};
	atomic_t() = default;
	explicit atomic_t(T initial) : value(initial) {}
	T load() const { return value.load(); }
	operator T() const { return load(); }
	void release(T next) { value.store(next); }
	void notify_one() { value.notify_one(); }
	T operator++() { return ++value; }
	T operator--() { return --value; }
	bool compare_and_swap_test(T old, T next) { return value.compare_exchange_strong(old, next); }
};

using shared_mutex = std::mutex;

namespace utils
{
	u64 get_page_size() { return 16384; }
	void pause() { std::this_thread::yield(); }
	u32 ctz128(u128 bits)
	{
		return static_cast<u64>(bits) ? std::countr_zero(static_cast<u64>(bits))
			: 64 + std::countr_zero(static_cast<u64>(bits >> 64));
	}
}

void ensure(bool condition)
{
	if (!condition)
		std::abort();
}

enum class cpu_flag : u32 { wait = 1, notify = 2 };
thread_local u32 s_tls_thread_slot = static_cast<u32>(umax);

struct ppu_thread { atomic_t<u32> cmd_notify; };

struct cpu_thread
{
	struct state_t
	{
		std::atomic<u32> flags{0};
		void operator+=(cpu_flag flag) { flags.fetch_or(static_cast<u32>(flag)); }
	} state;

	void notify() {}
	static cpu_thread* get_current() { return nullptr; }
	template <typename T>
	T* try_get() { return nullptr; }
};

static shared_mutex s_cpu_lock;
static atomic_t<void*> s_pushed;
static atomic_t<u128> s_cpu_bits;
static atomic_t<cpu_thread*> s_cpu_list[128]{};
EXTRACTED_CPU_STATE

namespace cpu_counter
{
	template <typename F>
	void for_all_cpu(u128 mask, F operation)
	{
		for (u128 bits = mask; bits; bits &= bits - 1)
			if (auto* cpu = s_cpu_list[utils::ctz128(bits)].load())
				operation(cpu);
	}
}

EXTRACTED_DECLARATIONS
EXTRACTED_CPU_GATE

enum class video_renderer { vulkan, other };
static struct { struct { video_renderer renderer = video_renderer::vulkan; } video; } g_cfg;
bool ppu_llvm_opcode_guard_enabled() { return true; }

namespace rsx
{
	struct thread
	{
		struct { std::array<atomic_t<u32>, 4096> io; } iomap_table;
		thread()
		{
			for (auto& entry : iomap_table.io)
				entry.release(static_cast<u32>(umax));
		}
	};
}

static struct fxo
{
	rsx::thread renderer;
	template <typename T>
	T* try_get() { return &renderer; }
} environment;
[[maybe_unused]] static auto* g_fxo = &environment;

namespace vk
{
	constexpr int VK_TRUE = 1;
	enum VkResult { VK_SUCCESS, VK_TIMEOUT, VK_ERROR_DEVICE_LOST };
	struct fence
	{
		int owner = 0;
		std::atomic<VkResult>* handle;
	};
	VkResult vkWaitForFences(int, int, std::atomic<VkResult>* const* handle, int, int)
	{
		return (*handle)->load();
	}
	struct guest_dma_write_scope { guest_dma_write_scope(); ~guest_dma_write_scope(); };
	EXTRACTED_VK_GATE
}

namespace vm
{
	struct writer_lock {};
	enum : u8
	{
		page_readable = 1,
		page_writable = 2,
		page_fault_notification = 8,
		page_64k_size = 32,
		page_1m_size = 64,
		page_allocated = 128,
	};
	static std::array<atomic_t<u8>, 0x100000000ull / 4096> g_pages;
	static std::array<atomic_t<u64>, 65536> g_shmem;
	static atomic_t<u64, 128> topology;
	static auto& get_range_lock_bits(bool exclusive)
	{
		ensure(exclusive);
		return topology;
	}
	EXTRACTED_HOST_GATE
	EXTRACTED_VM_GATE
}

using result = vm::guest_snapshot_result;

static bool check(bool ok, const char* label)
{
	std::cout << (ok ? "PASS " : "FAIL ") << label << '\n';
	return ok;
}

int main()
{
	constexpr vm::guest_snapshot_range span{0x20'0000, 8192};
	constexpr u8 readable = vm::page_readable | vm::page_allocated | vm::page_64k_size;
	auto& first = vm::g_pages[span.addr / 4096];
	auto& second = vm::g_pages[span.addr / 4096 + 1];
	auto& third = vm::g_pages[span.addr / 4096 + 2];
	auto& fourth = vm::g_pages[span.addr / 4096 + 3];
	first.release(readable);
	second.release(readable);
	third.release(readable);
	fourth.release(readable);
#if MAPPING_STAMPS
	vm::set_guest_snapshot_mapping(span.addr, 65536, readable, true);
#endif
	u32 calls = 0;
	auto count = [](void* opaque) noexcept { ++*static_cast<u32*>(opaque); };
	auto attempt = [&] { return vm::try_with_guest_snapshot(std::span(&span, 1), count, &calls); };

	bool ok = check(attempt() == result::ok && calls == 1, "read-only ordinary VM page admitted");
	second.release(0);
	ok &= check(attempt() == result::mapping_invalid && calls == 1, "missing tail page refused");
	second.release(readable | vm::page_writable);
	ok &= check(attempt() == result::ok && calls == 2, "writable guest pages admitted after writer rendezvous");
	second.release(readable);
	third.release(readable | vm::page_writable);
	ok &= check(attempt() == result::ok && calls == 3, "writable neighbor in same native page admitted");
	third.release(readable);
	vm::g_shmem[span.addr >> 16].release(0x1000'0020'0000);
	ok &= check(attempt() == result::ok && calls == 4, "registered shared backing admitted");
	constexpr vm::guest_snapshot_range user_span{0x3000'0000, 4096};
	vm::g_pages[user_span.addr / 4096].release(readable | vm::page_writable);
	vm::g_shmem[user_span.addr >> 16].release(vm::g_shmem[span.addr >> 16].load());
#if MAPPING_STAMPS
	vm::set_guest_snapshot_mapping(user_span.addr, 65536, readable, true);
#endif
	ok &= check(vm::try_with_guest_snapshot(std::span(&user_span, 1), count, &calls) == result::ok,
		"sys_mmapper address space with a shared backing admitted");

	vm::topology.release(umax);
	ok &= check(attempt() == result::writer_busy, "VM writer active");
	vm::topology.release(0);
	{
		const vm::guest_snapshot_write_scope writer;
		ok &= check(attempt() == result::writer_busy, "host writer active");
	}
	std::atomic<vk::VkResult> completion = vk::VK_TIMEOUT;
	vk::fence queued{0, &completion};
	vk::acquire_global_submit_lock();
	vk::record_guest_dma_submit(queued, vk::VK_SUCCESS);
	vk::release_global_submit_lock();
	ok &= check(attempt() == result::writer_busy, "Vulkan DMA pending");
	completion = vk::VK_SUCCESS;
	ok &= check(attempt() == result::ok, "Vulkan DMA visible after proven fence completion");
	{
		const vk::guest_dma_write_scope writer;
		ok &= check(attempt() == result::writer_busy, "Vulkan staging copy excludes capture");
	}

	s_guest_snapshot_registry_failed.release(true);
	ok &= check(attempt() == result::unsupported, "CPU registration failure latched");
	s_guest_snapshot_registry_failed.release(false);

	cpu_thread cpu;
	s_cpu_list[0].release(&cpu);
	s_cpu_bits.release(1);
	cpu.state += cpu_flag::wait;
	const auto began = std::chrono::steady_clock::now();
	ok &= check(attempt() == result::writer_busy
		&& std::chrono::steady_clock::now() - began < std::chrono::seconds{1}, "ordinary CPU wait requires a real park");

	auto* backing = std::tmpfile();
	ensure(backing && ftruncate(fileno(backing), 65536) == 0);
	auto* sudo_view = static_cast<u32*>(mmap(nullptr, 65536, PROT_READ, MAP_SHARED, fileno(backing), 0));
	auto* dma_alias = static_cast<u32*>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(backing), 0));
	ensure(sudo_view != MAP_FAILED && dma_alias != MAP_FAILED && sudo_view != dma_alias);
	std::atomic<bool> running = true;
	std::atomic<u32> writer_ticks = 0;
	std::thread writer([&]
	{
		s_tls_thread_slot = 0;
		while (running)
		{
			EXTRACTED_CPU_PARK
			const u32 word = writer_ticks.load() + 1;
			dma_alias[0] = word;
			std::this_thread::yield();
			dma_alias[1024] = word;
			++writer_ticks;
			std::this_thread::yield();
		}
	});
	while (!writer_ticks.load())
		std::this_thread::yield();

	struct { std::atomic<u32>& ticks; const u32* bytes; bool parked; } capture{writer_ticks, sudo_view, false};
	const auto sample = +[](void* opaque) noexcept
	{
		auto& sample = *static_cast<decltype(capture)*>(opaque);
		const auto before = sample.ticks.load();
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
		sample.parked = sample.ticks.load() == before && sample.bytes[0] == before && sample.bytes[1024] == before;
	};
	ok &= check(vm::try_with_guest_snapshot(std::span(&span, 1), sample, &capture) == result::ok && capture.parked,
		"acknowledged SPU-style writer exposes coherent bytes across two pages via real DMA alias");
	running = false;
	writer.join();
	s_cpu_bits.release(0);
	s_cpu_list[0].release(nullptr);

	struct
	{
		std::atomic<bool> entered{false};
		std::atomic<bool> submit_attempted{false};
		std::atomic<bool> submit_entered{false};
		bool excluded = false;
	} ordering;
	std::thread submitter([&]
	{
		while (!ordering.entered)
			std::this_thread::yield();
		ordering.submit_attempted = true;
		vk::acquire_global_submit_lock();
		ordering.submit_entered = true;
		vk::release_global_submit_lock();
	});
	const auto sample_submit = +[](void* opaque) noexcept
	{
		auto& sample = *static_cast<decltype(ordering)*>(opaque);
		sample.entered = true;
		while (!sample.submit_attempted)
			std::this_thread::yield();
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
		sample.excluded = !sample.submit_entered;
	};
	const auto submit_status = vm::try_with_guest_snapshot(std::span(&span, 1), sample_submit, &ordering);
	ordering.entered = true;
	submitter.join();
	ok &= check(submit_status == result::ok && ordering.excluded && ordering.submit_entered, "new Vulkan submit waits until the capture is finished");
	ordering.entered = false;
	ordering.submit_attempted = false;
	ordering.submit_entered = false;
	ordering.excluded = false;
	std::thread async_writer([&]
	{
		while (!ordering.entered)
			std::this_thread::yield();
		ordering.submit_attempted = true;
		const vm::guest_snapshot_write_scope writer;
		ordering.submit_entered = true;
		dma_alias[0] = 42;
		dma_alias[1024] = 42;
	});
	const auto writer_status = vm::try_with_guest_snapshot(std::span(&span, 1), sample_submit, &ordering);
	ordering.entered = true;
	async_writer.join();
	ok &= check(writer_status == result::ok && ordering.excluded && sudo_view[0] == 42 && sudo_view[1024] == 42,
		"host writer starts after the snapshot and updates both pages through the writable alias");

	environment.renderer.iomap_table.io[span.addr >> 20].release(0);
	ok &= check(attempt() == result::ok, "RSX exposure admitted after device writers are fenced");
	ok &= check(vm::guest_snapshot_retryable(result::writer_busy) &&
		!vm::guest_snapshot_retryable(result::unsupported), "retry only requested for writer contention");
#if MAPPING_STAMPS
	vm::guest_snapshot_stamp stamp{};
	auto stamped = [&] { return vm::try_with_guest_snapshot(std::span(&span, 1), count, &calls, &stamp); };
	ok &= check(stamped() == result::ok && stamp.count == 1, "snapshot records the mapped allocation identity");
	vm::set_guest_snapshot_mapping(span.addr + 65536, 65536, readable, true);
	ok &= check(stamped() == result::ok, "unrelated allocations leave the pending snapshot valid");
	const u32 before_remap = calls;
	vm::set_guest_snapshot_mapping(span.addr, 65536, readable, false);
	ok &= check(stamped() == result::mapping_invalid && calls == before_remap, "unmap prevents snapshot publication");
	vm::set_guest_snapshot_mapping(span.addr, 65536, readable, true);
	ok &= check(stamped() == result::mapping_invalid && calls == before_remap, "identical-byte remap cannot publish a retired snapshot");
#endif
	vk::acquire_global_submit_lock();
	vk::record_guest_dma_submit(queued, vk::VK_ERROR_DEVICE_LOST);
	vk::release_global_submit_lock();
	ok &= check(attempt() == result::writer_busy, "uncertain Vulkan completion prevents publication");
	ensure(munmap(sudo_view, 65536) == 0 && munmap(dma_alias, 65536) == 0);
	std::fclose(backing);
	return !ok;
}
