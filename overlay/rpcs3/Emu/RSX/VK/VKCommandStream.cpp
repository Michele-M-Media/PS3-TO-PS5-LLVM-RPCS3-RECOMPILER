#include "stdafx.h"
#include "VKCommandStream.h"
#include "VKResourceManager.h"
#include "vkutils/descriptors.h"
#include "vkutils/sync.h"

#include "Emu/IdManager.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"
#include <chrono>
#include <mutex>
#include <unordered_set>

extern bool ppu_llvm_opcode_guard_enabled();

#ifdef RPCS3_PS5
#include "recompiler_queue_timing.h"
extern "C" void radv_ps5_begin_submit_profile() __attribute__((weak));
extern "C" bool radv_ps5_end_submit_profile(char* buffer, size_t size) __attribute__((weak));
#endif

namespace vk
{
	// global submit guard to prevent race condition on queue submit
	shared_mutex g_submit_mutex;
	static std::unordered_set<fence*> s_guest_dma_pending;
	static atomic_t<u32> s_guest_dma_host_writers{0};
	// Once a queue error or premature fence reset obscures completion, the
	// current process cannot certify that GPU writes to this VM have stopped.
	static bool s_guest_dma_uncertain = false;

	static bool guest_dma_fence_complete(const fence& submitted)
	{
		if (!submitted.handle)
		{
			s_guest_dma_uncertain = true;
			return false;
		}

		switch (vkWaitForFences(submitted.owner, 1, &submitted.handle, VK_TRUE, 0))
		{
		case VK_SUCCESS:
			return true;
		case VK_TIMEOUT:
			return false;
		default:
			s_guest_dma_uncertain = true;
			return false;
		}
	}

	static void record_guest_dma_submit(fence& submitted, VkResult result)
	{
		if (result != VK_SUCCESS || !s_guest_dma_pending.insert(&submitted).second)
			s_guest_dma_uncertain = true;
	}

	void retire_guest_dma_fence(fence& completed)
	{
		if (!ppu_llvm_opcode_guard_enabled())
			return;
		std::lock_guard lock(g_submit_mutex);
		if (s_guest_dma_pending.erase(&completed) && !guest_dma_fence_complete(completed))
			s_guest_dma_uncertain = true;
	}

	guest_dma_write_scope::guest_dma_write_scope()
	{
		if (ppu_llvm_opcode_guard_enabled())
		{
			std::lock_guard lock(g_submit_mutex);
			++s_guest_dma_host_writers;
		}
	}

	guest_dma_write_scope::~guest_dma_write_scope()
	{
		if (ppu_llvm_opcode_guard_enabled())
			--s_guest_dma_host_writers;
	}

	bool try_with_guest_dma_fence(void (*capture)(void*), void* state)
	{
		if (!ppu_llvm_opcode_guard_enabled() || !capture)
			return false;
		std::unique_lock lock(g_submit_mutex, std::try_to_lock);
		if (!lock || s_guest_dma_uncertain || s_guest_dma_host_writers.load())
			return false;

		std::erase_if(s_guest_dma_pending, [](const fence* submitted) { return guest_dma_fence_complete(*submitted); });
		if (s_guest_dma_uncertain || !s_guest_dma_pending.empty())
			return false;

		capture(state);
		return true;
	}

	void acquire_global_submit_lock()
	{
		g_submit_mutex.lock();
	}

	void release_global_submit_lock()
	{
		g_submit_mutex.unlock();
	}

	using queue_clock = std::chrono::steady_clock;

	static s64 elapsed_us(queue_clock::time_point begin, queue_clock::time_point end)
	{
		return std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();
	}

	FORCE_INLINE
	static void queue_submit_impl(const queue_submit_t& submit_info)
	{
		ensure(submit_info.pfence);
		const auto start = queue_clock::now();
		acquire_global_submit_lock();
		const auto locked = queue_clock::now();
		VkSubmitInfo info
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.pNext = nullptr,
			.waitSemaphoreCount = submit_info.wait_semaphores_count,
			.pWaitSemaphores = submit_info.wait_semaphores.data(),
			.pWaitDstStageMask = submit_info.wait_stages.data(),
			.commandBufferCount = 1,
			.pCommandBuffers = &submit_info.commands,
			.signalSemaphoreCount = submit_info.signal_semaphores_count,
			.pSignalSemaphores = submit_info.signal_semaphores.data()
		};

#ifdef RPCS3_PS5
		const bool native_profile = radv_ps5_begin_submit_profile && radv_ps5_end_submit_profile;
		if (native_profile)
			radv_ps5_begin_submit_profile();
		const auto driver_start = queue_clock::now();
#endif
		const VkResult result = vkQueueSubmit(submit_info.queue, 1, &info, submit_info.pfence->handle);
#ifdef RPCS3_PS5
		const auto driver_end = queue_clock::now();
#endif
		if (ppu_llvm_opcode_guard_enabled())
			record_guest_dma_submit(*submit_info.pfence, result);
		const auto submitted = queue_clock::now();
		release_global_submit_lock();

		// Signal fence
		submit_info.pfence->signal_flushed();
#ifdef RPCS3_PS5
		recompiler::queue_timing::submitted(elapsed_us(start, locked), elapsed_us(driver_start, driver_end));
#endif

		static thread_local queue_clock::time_point last_report;
		const bool report = result != VK_SUCCESS ||
			(elapsed_us(start, submitted) >= 4000 && submitted - last_report >= std::chrono::milliseconds{250});
#ifdef RPCS3_PS5
		char detail[512]{};
		const bool have_native_profile = native_profile &&
			radv_ps5_end_submit_profile(detail, report ? sizeof(detail) : 0);
#endif
		if (report)
		{
			last_report = submitted;
			rsx_log.notice("RECOMPILER_VK_QUEUE: lock_us=%lld driver_us=%lld result=%d",
				elapsed_us(start, locked), elapsed_us(locked, submitted), static_cast<int>(result));
#ifdef RPCS3_PS5
			if (have_native_profile)
				rsx_log.notice("RECOMPILER_VK_NATIVE_PHASES: %s", detail);
#endif
		}
	}

	void queue_submit(const queue_submit_t& submit_info, VkBool32 flush)
	{
		rsx::get_current_renderer()->get_stats().submit_count++;

		// Access to this method must be externally synchronized.
		// Offloader is guaranteed to never call this for async flushes.
		const auto descriptor_begin = queue_clock::now();
		vk::descriptors::flush();
		const auto descriptor_end = queue_clock::now();
		const auto descriptor_us = elapsed_us(descriptor_begin, descriptor_end);
		static thread_local queue_clock::time_point last_descriptor_report;
		if (descriptor_us >= 4000 && descriptor_end - last_descriptor_report >= std::chrono::milliseconds{250})
		{
			last_descriptor_report = descriptor_end;
			rsx_log.notice("RECOMPILER_VK_DESCRIPTORS: flush_us=%lld", descriptor_us);
		}

		if (!flush && g_cfg.video.multithreaded_rsx)
		{
			// The packet owns the writer until submission records its fence, or
			// until the offloader discards it without submitting.
			struct deferred_submit
			{
				queue_submit_t packet;
				guest_dma_write_scope writer;

				explicit deferred_submit(const queue_submit_t& source) : packet(source) {}
			};
			auto deferred = std::make_shared<deferred_submit>(submit_info);
			auto* packet = &deferred->packet;
			g_fxo->get<rsx::dma_manager>().backend_ctrl(rctrl_queue_submit, std::shared_ptr<void>{std::move(deferred), packet});
		}
		else
		{
			queue_submit_impl(submit_info);
		}
	}

	void queue_submit(const queue_submit_t* packet)
	{
		// Flush-only version used by asynchronous submit processing (MTRSX)
		queue_submit_impl(*packet);
	}

	void driver_manager_t::operator()()
	{
		while (thread_ctrl::state() != thread_state::aborting)
		{
			const auto wake_token = m_wake_event.observe();
			const auto last_eid = m_last_completed_eid.load();

			if (auto eid = m_eid_ctr.load(); eid != last_eid)
			{
				vk::get_resource_manager()->eid_completed(eid);

				m_last_completed_eid.store(eid);
				m_completed_signal++;
				m_completed_signal.notify_all();
			}

			thread_ctrl::wait_on(m_wake_event, wake_token);
		}
	}

	void driver_manager_t::notify_completed(u64 eid)
	{
		if (!m_enabled)
		{
			// Do not wake
			return;
		}

		m_eid_ctr.atomic_op([eid](u64& value)
		{
			value = std::max(value, eid);
		});

		m_wake_event++;
		m_wake_event.notify_one();
	}

	void driver_manager_t::drain()
	{
		const u64 target_eid = m_eid_ctr.load(); //<- Last request at time of calling

		// Now, we spam queue wake until our EID is reached
		while (true)
		{
			const u32 completion_token = m_completed_signal.observe();
			if (m_last_completed_eid.load() >= target_eid)
			{
				// Abort, watermark reached.
				break;
			}

			if (thread_ctrl::state() == thread_state::aborting)
			{
				// Abort, emulation state changed.
				break;
			}

			// Wake the worker thread.
			m_wake_event++;
			m_wake_event.notify_one();

			// Wait for worker thread.
			thread_ctrl::wait_on(m_completed_signal, completion_token);
		}
	}

	void driver_manager_t::set_enabled(bool state)
	{
		m_enabled.store(state);
	}
}
