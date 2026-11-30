#include "stdafx.h"
#include "VKCommandStream.h"
#include "VKGSRender.h"
#include "recompiler_frame_cadence.h"
#include "vkutils/buffer_object.h"
#include "vkutils/memory.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_debug_overlay.h"
#include "Emu/Cell/Modules/cellVideoOut.h"
#include "Emu/Io/openxr/openxr_thread.h"

#include "upscalers/bilinear_pass.hpp"
#include "upscalers/fsr_pass.h"
#include "upscalers/nearest_pass.hpp"
#include "util/asm.hpp"
#include "util/video_provider.h"

#include <chrono>
#ifdef RPCS3_PS5
#include "../rsx_phase_profile.h"
#include "../Common/recompiler_draw_setup.h"
#include "recompiler_queue_timing.h"
extern "C" void radv_ps5_read_report_submit_stats(std::uint64_t stats[4]) __attribute__((weak));
#include "../recompiler_zcull_timing.h"
extern "C" void radv_ps5_read_occlusion_poll(bool enable, u64* pending_ns, u64* blocked_slots) __attribute__((weak));
#include "recompiler_shader_timing.h"
#endif

#include "Emu/RSX/NV47/HW/context_accessors.define.h"

extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;

namespace
{
	using frame_clock = std::chrono::steady_clock;
	thread_local s64 frame_present_max_us = 0;
	thread_local s64 frame_submit_wait_us = 0;
	thread_local recompiler::frame_cadence display_cadence;

	constexpr bool slow_guest_frame(s64 gap_us, s64 acquire_us, s64 queue_us, s64 present_us)
	{
		return gap_us >= 50'000 || acquire_us >= 12'000 || queue_us >= 20'000 || present_us >= 12'000;
	}

	s64 frame_elapsed_us(frame_clock::time_point begin, frame_clock::time_point end)
	{
		return std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();
	}

	VkFormat RSX_display_format_to_vk_format(u8 format)
	{
		switch (format)
		{
		default:
			rsx_log.error("Unhandled video output format 0x%x", static_cast<s32>(format));
			[[fallthrough]];
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8:
			return VK_FORMAT_B8G8R8A8_UNORM;
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8B8G8R8:
			return VK_FORMAT_R8G8B8A8_UNORM;
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_R16G16B16X16_FLOAT:
			return VK_FORMAT_R16G16B16A16_SFLOAT;
		}
	}
}

bool VKGSRender::reinitialize_swapchain()
{
	m_swapchain_dims.width = m_frame->client_width();
	m_swapchain_dims.height = m_frame->client_height();

	// Reject requests to acquire new swapchain if the window is minimized
	// The NVIDIA driver will spam VK_ERROR_OUT_OF_DATE_KHR if you try to acquire an image from the swapchain and the window is minimized
	// However, any attempt to actually renew the swapchain will crash the driver with VK_ERROR_DEVICE_LOST while the window is in this state
	if (m_swapchain_dims.width == 0 || m_swapchain_dims.height == 0)
	{
		swapchain_unavailable = true;
		return false;
	}

	// NOTE: This operation will create a hard sync point
	close_and_submit_command_buffer();
	m_current_command_buffer->reset();
	m_current_command_buffer->begin();

	for (auto &ctx : m_frame_context_storage)
	{
		if (ctx.present_image == umax)
			continue;

		// Release present image by presenting it
		frame_context_cleanup(&ctx);
	}

	// NOTE: frame_context_cleanup alters the queued_frames structure.
	while (!m_queued_frames.empty())
	{
		auto& frame = m_queued_frames.front();
		if (!frame->swap_command_buffer)
		{
			// Drop it
			m_queued_frames.pop_front();
			continue;
		}

		frame_context_cleanup(frame);
	}
	ensure(m_queued_frames.empty());

	// Discard the current upscaling pipeline if any
	m_upscaler.reset();

	// Drain all the queues
	vkDeviceWaitIdle(*m_device);

	// Clean the FBO caches
	for (u32 i = 0; i < m_swapchain->get_swap_image_count(); ++i)
	{
		vk::remove_framebuffers_with_image(m_swapchain->get_image(i));
	}

	// Reset frame context storage
	for (auto& ctx : m_frame_context_storage)
	{
		ctx.destroy(*m_device);
	}
	m_current_frame = nullptr;
	m_max_async_frames = 0;
	m_current_queue_index = 0;
	m_frame_context_storage.clear();

	// Rebuild swapchain. Old swapchain destruction is handled by the init_swapchain call
	if (!m_swapchain->init(m_swapchain_dims.width, m_swapchain_dims.height))
	{
		rsx_log.warning("Swapchain initialization failed. Request ignored [%dx%d]", m_swapchain_dims.width, m_swapchain_dims.height);
		swapchain_unavailable = true;
		return false;
	}

	// Re-initialize CPU frame contexts
	m_max_async_frames = m_swapchain->get_swap_image_count();
	m_frame_context_storage.resize(m_max_async_frames);
	for (auto& ctx : m_frame_context_storage)
	{
		ctx.init(*m_device);
	}
	m_current_queue_index = 0;
	m_current_frame = &m_frame_context_storage[0];

	// Prepare new swapchain images for use
	for (u32 i = 0; i < m_swapchain->get_swap_image_count(); ++i)
	{
		const auto target_layout = m_swapchain->get_optimal_present_layout();
		const auto target_image = m_swapchain->get_image(i);
		VkClearColorValue clear_color{};
		VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

		vk::change_image_layout(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, range);
		vkCmdClearColorImage(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_color, 1, &range);
		vk::change_image_layout(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, target_layout, range);
	}

	// Will have to block until rendering is completed
	vk::fence resize_fence(*m_device);

	// Flush the command buffer
	close_and_submit_command_buffer(&resize_fence);
	vk::wait_for_fence(&resize_fence);

	m_current_command_buffer->reset();
	m_current_command_buffer->begin();

	swapchain_unavailable = false;
	should_reinitialize_swapchain = false;
	m_vsync_mode = g_cfg.video.vsync;
	return true;
}

void VKGSRender::present(vk::frame_context_t *ctx)
{
	ensure(ctx->present_image != umax);

	// The offloader must submit the semaphore signal before presenting this image.
	const auto submit_wait_start = frame_clock::now();
	ctx->swap_command_buffer->flush();
	frame_submit_wait_us = frame_elapsed_us(submit_wait_start, frame_clock::now());

	if (!swapchain_unavailable)
	{
		const auto present_begin = frame_clock::now();
		const VkResult error = m_swapchain->present(ctx->present_wait_semaphore, ctx->present_image);
		frame_present_max_us = std::max(frame_present_max_us, frame_elapsed_us(present_begin, frame_clock::now()));
		if (!m_swapchain->is_headless())
			display_cadence.present(error == VK_SUCCESS || error == VK_SUBOPTIMAL_KHR);
		switch (error)
		{
		case VK_SUCCESS:
			break;
		case VK_SUBOPTIMAL_KHR:
#ifndef ANDROID
			should_reinitialize_swapchain = true;
#endif
			break;
		case VK_ERROR_OUT_OF_DATE_KHR:
			swapchain_unavailable = true;
			break;
		default:
			// Other errors not part of rpcs3. This can be caused by 3rd party injectors with bad code, of which we have no control over.
			// Let the application attempt to recover instead of crashing outright.
			rsx_log.error("VkPresent returned unexpected error code %lld. Will attempt to recreate the swapchain. Please disable 3rd party injector tools.", static_cast<s64>(error));
			swapchain_unavailable = true;
			break;
		}
	}

	// Presentation image released; reset value
	ctx->present_image = -1;
}

void VKGSRender::advance_queued_frames()
{
	// Check all other frames for completion and clear resources
	check_present_status();

	// Run video memory balancer
	m_device->rebalance_memory_type_usage();
	vk::vmm_check_memory_usage();

	if (const auto resources = res())
	{
		// Surface storage is double buffered and should be safe to tag on frame boundary
		resources->surface_cache.trim(*m_current_command_buffer, vk::vmm_determine_memory_load_severity());

		// Texture cache is also double buffered to prevent use-after-free
		resources->texture_cache.on_frame_end();
	}
	m_samplers_dirty.store(true);

	vk::remove_unused_framebuffers();

	if (const auto resources = res())
	{
		resources->vertex_cache->purge();
	}
	m_current_frame->tag_frame_end();

	m_queued_frames.push_back(m_current_frame);
	ensure(m_queued_frames.size() <= m_max_async_frames);

	m_current_queue_index = (m_current_queue_index + 1) % m_max_async_frames;
	m_current_frame = &m_frame_context_storage[m_current_queue_index];
	m_current_frame->flags |= frame_context_state::dirty;

	vk::advance_frame_counter();
}

void VKGSRender::queue_swap_request()
{
	const auto queue_start = frame_clock::now();
	ensure(!m_current_frame->swap_command_buffer);
	m_current_frame->swap_command_buffer = m_current_command_buffer;

	if (m_swapchain->is_headless())
	{
		m_swapchain->end_frame(*m_current_command_buffer, m_current_frame->present_image);
		close_and_submit_command_buffer();
	}
	else
	{
		close_and_submit_command_buffer(nullptr,
			m_current_frame->acquire_signal_semaphore,
			m_current_frame->present_wait_semaphore,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
	}

	// Set up a present request for this frame as well
	const auto submit_end = frame_clock::now();
	present(m_current_frame);
	const auto present_end = frame_clock::now();

	// Grab next cb in line and make it usable
	m_current_command_buffer = m_primary_cb_list.next();
	m_current_command_buffer->reset();
	m_current_command_buffer->begin();
	const auto recycle_end = frame_clock::now();

	// Set up new pointers for the next frame
	advance_queued_frames();
	const auto retire_end = frame_clock::now();
	if (frame_elapsed_us(queue_start, retire_end) >= 20'000)
	{
		rsx_log.notice("RECOMPILER_FRAME_QUEUE: submit_us=%lld present_phase_us=%lld recycle_us=%lld retire_us=%lld submit_wait_us=%lld",
			frame_elapsed_us(queue_start, submit_end), frame_elapsed_us(submit_end, present_end),
			frame_elapsed_us(present_end, recycle_end), frame_elapsed_us(recycle_end, retire_end), frame_submit_wait_us);
	}
}

void VKGSRender::frame_context_cleanup(vk::frame_context_t *ctx)
{
	ensure(ctx->swap_command_buffer);

	// Perform hard swap here
	const bool frame_finished = ctx->swap_command_buffer->wait(FRAME_PRESENT_TIMEOUT) == VK_SUCCESS;
	if (!frame_finished)
	{
		// Lost surface/device, release swapchain
		swapchain_unavailable = true;
	}

#ifdef HAVE_OPENXR
	// The GPU finished the copy for the headset, so the OpenXR handler can use it now
	m_openxr_share.on_frame_finished(std::exchange(ctx->openxr_frame, {}), frame_finished);
#endif

	// Resource cleanup.
	{
		const auto overlay_manager = RSX(m_ctx)->overlay_manager();
		if (overlay_manager && overlay_manager->has_dirty())
		{
			auto ui_renderer = vk::get_overlay_pass<vk::ui_overlay_renderer>();
			overlay_manager->lock_shared();

			std::vector<u32> uids_to_dispose;
			uids_to_dispose.reserve(overlay_manager->get_dirty().size());

			for (const auto& view : overlay_manager->get_dirty())
			{
				ui_renderer->remove_temp_resources(view->uid);
				uids_to_dispose.push_back(view->uid);
			}

			overlay_manager->unlock_shared();
			overlay_manager->dispose(uids_to_dispose);
		}

		vk::get_resource_manager()->trim();

		vk::reset_global_resources();

		if (ctx->last_frame_sync_time > m_last_heap_sync_time)
		{
			m_last_heap_sync_time = ctx->last_frame_sync_time;

			// Heap cleanup; deallocates memory consumed by the frame if it is still held
			vk::data_heap_manager::restore_snapshot(ctx->heap_snapshot);
		}
	}

	ctx->swap_command_buffer = nullptr;

	// Remove from queued list
	while (!m_queued_frames.empty())
	{
		auto frame = m_queued_frames.front();
		m_queued_frames.pop_front();

		if (frame == ctx)
		{
			break;
		}
	}

	vk::advance_completed_frame_counter();
}

vk::viewable_image* VKGSRender::get_present_source(/* inout */ vk::present_surface_info* info, const rsx::avconf& avconfig)
{
	vk::viewable_image* image_to_flip = nullptr;

	// @FIXME: This entire function needs to be rewritten to go through the texture cache's "upload_texture" routine.
	// That method is not a 1:1 replacement due to handling of insets that is done differently here.

	// Check the surface store first
	const auto format_bpp = rsx::get_format_block_size_in_bytes(info->format);
	const auto overlap_info = res()->surface_cache.get_merged_texture_memory_region(*m_current_command_buffer,
		info->address, info->width, info->height, info->pitch, format_bpp, rsx::surface_access::transfer_read);

	if (!overlap_info.empty())
	{
		const auto& section = overlap_info.back();
		auto surface = vk::as_rtt(section.surface);
		bool viable = false;

		if (section.base_address >= info->address)
		{
			const auto surface_width = surface->get_surface_width<rsx::surface_metrics::samples>();
			const auto surface_height = surface->get_surface_height<rsx::surface_metrics::samples>();

			if (section.base_address == info->address)
			{
				// Check for fit or crop
				viable = (surface_width >= info->width && surface_height >= info->height);
			}
			else
			{
				// Check for borders and letterboxing
				const u32 inset_offset = section.base_address - info->address;
				const u32 inset_y = inset_offset / info->pitch;
				const u32 inset_x = (inset_offset % info->pitch) / format_bpp;

				const u32 full_width = surface_width + inset_x + inset_x;
				const u32 full_height = surface_height + inset_y + inset_y;

				viable = (full_width == info->width && full_height == info->height);
			}

			if (viable)
			{
				image_to_flip = section.surface->get_surface(rsx::surface_access::transfer_read);

				std::tie(info->width, info->height) = rsx::apply_resolution_scale<true>(
					RSX(m_ctx)->resolution_scaling_config,
					std::min(surface_width, info->width),
					std::min(surface_height, info->height));
			}
		}
	}
	else if (auto surface = res()->texture_cache.find_texture_from_dimensions<true>(info->address, info->format);
			 surface && surface->get_width() >= info->width && surface->get_height() >= info->height)
	{
		// Hack - this should be the first location to check for output
		// The render might have been done offscreen or in software and a blit used to display
		image_to_flip = dynamic_cast<vk::viewable_image*>(surface->get_raw_texture());
	}

	// The correct output format is determined by the AV configuration set in CellVideoOutConfigure by the game.
	// 99.9% of the time, this will match the backbuffer fbo format used in rendering/compositing the output.
	// But in some cases, let's just say some devs are creative.
	const auto expected_format = RSX_display_format_to_vk_format(avconfig.format);

	if (!image_to_flip) [[ unlikely ]]
	{
		// Read from cell
		const auto range = utils::address_range32::start_length(info->address, info->pitch * info->height);
		const u32  lookup_mask = rsx::texture_upload_context::blit_engine_dst | rsx::texture_upload_context::framebuffer_storage;
		const auto overlap = res()->texture_cache.find_texture_from_range<true>(range, 0, lookup_mask);

		for (const auto & section : overlap)
		{
			if (!section->is_synchronized())
			{
				section->copy_texture(*m_current_command_buffer, true);
			}
		}

		if (m_current_command_buffer->flags & vk::command_buffer::cb_has_dma_transfer)
		{
			// Submit for processing to lower hard fault penalty
			flush_command_queue();
		}

		res()->texture_cache.invalidate_range(*m_current_command_buffer, range, rsx::invalidation_cause::read);
		image_to_flip = res()->texture_cache.upload_image_simple(*m_current_command_buffer, expected_format, info->address, info->width, info->height, info->pitch);
	}
	else if (image_to_flip->format() != expected_format)
	{
		// Devs are being creative. Force-cast this to the proper pixel layout.
		auto dst_img = res()->texture_cache.create_temporary_subresource_storage(
			RSX_FORMAT_CLASS_COLOR, expected_format, info->width, info->height, 1, 1, 1,
			VK_IMAGE_TYPE_2D, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

		if (dst_img)
		{
			const areai src_rect = { 0, 0, static_cast<int>(info->width), static_cast<int>(info->height) };
			const areai dst_rect = src_rect;

			dst_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

			if (vk::formats_are_bitcast_compatible(dst_img.get(), image_to_flip))
			{
				vk::copy_image(*m_current_command_buffer, image_to_flip, dst_img.get(), src_rect, dst_rect);
			}
			else
			{
				vk::copy_image_typeless(*m_current_command_buffer, image_to_flip, dst_img.get(), src_rect, dst_rect);
			}

			image_to_flip = dst_img.get();
			res()->texture_cache.dispose_reusable_image(dst_img);
		}
	}

	return image_to_flip;
}

bool VKGSRender::present_frame(const rsx::display_flip_info_t& info)
{
	if (m_device->is_lost())
	{
		// A lost device presents nothing. The core replaces the renderer.
		return false;
	}

	if (!info.emu_flip)
	{
		// Native UI flips are requested from the local task. Submit outstanding work first.
		flush_command_queue(true);
	}

	const auto frame_begin = frame_clock::now();
	const s64 now_us = std::chrono::duration_cast<std::chrono::microseconds>(frame_begin.time_since_epoch()).count();
	if (const auto window = display_cadence.flip(now_us, info.emu_flip, info.skip_frame))
	{
		rsx_log.notice("RECOMPILER_CADENCE: end_us=%lld window_us=%lld guest_flips=%u skipped=%u "
			"guest_vk_presents=%u other_vk_presents=%u vk_present_errors=%u max_guest_gap_us=%lld",
			now_us, window->elapsed_us, window->guest_flips, window->skipped, window->guest_presents,
			window->other_presents, window->failed_presents, window->max_guest_gap_us);
	}
	thread_local frame_clock::time_point previous_guest_flip{};
	thread_local frame_clock::time_point previous_frame_report{};
	const bool guest_frame = info.emu_flip && !info.skip_frame;
#ifdef RPCS3_PS5
	thread_local s64 previous_cpu_us = -1;
	s64 frame_cpu_us = -1;
	recompiler::queue_timing::interval draw_interval{};
	u64 zcull_pending_ns = 0;
	u64 zcull_blocked_slots = 0;
	u64 zcull_wait_sources[4]{};
	rsx::draw_setup_timing::interval setup_interval{};
	if (guest_frame)
	{
		draw_interval = recompiler::queue_timing::next_frame(m_profiler.enabled);
		if (radv_ps5_read_occlusion_poll)
			radv_ps5_read_occlusion_poll(m_profiler.enabled, &zcull_pending_ns, &zcull_blocked_slots);
		if (radv_ps5_read_occlusion_poll_sources)
			radv_ps5_read_occlusion_poll_sources(zcull_wait_sources);
		const auto semaphore = std::exchange(rsx::zcull_timing::semaphore, {});
		if (draw_interval.valid && semaphore.drains)
		{
			rsx_log.notice("RECOMPILER_ZCULL_SEMAPHORE: drains=%u inline_flushes=%u pending_us=%llu sync_us=%llu queue_calls=%lld",
				semaphore.drains, semaphore.inline_flushes, semaphore.pending_ns / 1000, semaphore.sync_us, draw_interval.worker.calls);
		}
		if (draw_interval.valid && radv_ps5_read_report_submit_stats && semaphore.drains)
		{
			u64 report_queue[4]{};
			radv_ps5_read_report_submit_stats(report_queue);
			rsx_log.notice("RECOMPILER_ZCULL_NATIVE: batches=%llu direct_avoided_handoff=%llu worker_started=%llu worker_wait_ns=%llu",
				report_queue[0], report_queue[1], report_queue[2], report_queue[3]);
		}
		setup_interval = rsx::draw_setup_timing::take();
		const auto shader = vk::shader_timing::frames.next_frame(m_profiler.enabled);
		if (shader.completed || shader.rejected)
		{
			rsx_log.notice("RECOMPILER_SHADER_SETUP: frontend_us=%llu pipeline_us=%llu upload_us=%llu binding_us=%llu program_env_us=%lld completed=%u rejected=%u draws=%u frame_id=%llu",
				shader.frontend, shader.pipeline, shader.upload, shader.binding, setup_interval.program_env,
				shader.completed, shader.rejected, info.stats.draw_calls, vk::shader_timing::frames.sequence - 1);
			const auto& detail = shader.detail;
			rsx_log.notice("RECOMPILER_PIPELINE_SETUP: decode_us=%llu lookup_us=%llu other_us=%llu decoded=%u lookups=%u pending=%u reused=%u frame_id=%llu",
				detail.state_decode, detail.cache_lookup, shader.pipeline - detail.state_decode - detail.cache_lookup,
				detail.decoded, detail.lookups, detail.pending, detail.reused, vk::shader_timing::frames.sequence - 1);
			rsx_log.notice("RECOMPILER_PIPELINE_REUSE: ready_hits=%u ready_us=%llu frame_id=%llu",
				detail.ready_hits, detail.ready_time, vk::shader_timing::frames.sequence - 1);
			const auto& [vs, fs] = detail.shader_resolution;
			rsx_log.notice("RECOMPILER_SHADER_RESOLUTION: vp_us=%llu fp_us=%llu vp_hints=%u fp_hints=%u vp_recent=%u fp_recent=%u vp_shared=%u fp_shared=%u frame_id=%llu",
				vs.elapsed, fs.elapsed, vs.hint_hits, fs.hint_hits, vs.recent_hits, fs.recent_hits, vs.shared_searches, fs.shared_searches,
				vk::shader_timing::frames.sequence - 1);
		}
		namespace phases = rsx::phase_profile;
		const s64 cpu_us = m_profiler.enabled ? phases::thread_cpu_us() : -1;
		thread_local unsigned window_frames{};
		thread_local s64 window_start = -1;
		thread_local s64 wall_start{};
		thread_local bool requested{};
		thread_local std::optional<phases::observer> observer;
		if (m_profiler.enabled && observer && ++window_frames == 24)
		{
			const auto w = observer->take();
			const auto batch_calls = std::exchange(recompiler::queue_timing::batch_calls, 0);
			const auto batch_slots = std::exchange(recompiler::queue_timing::batch_slots, 0);
			rsx_log.notice("RECOMPILER_QUERY_BATCH: frames=%u calls=%lld slots=%lld", window_frames, batch_calls, batch_slots);
			const s64 budget = window_start >= 0 && cpu_us >= window_start ? cpu_us - window_start : -1;
			const auto& h = w.hits;
			const u32 retries = h[phases::empty_retry] + h[phases::put_retry] + h[phases::argument_retry] + h[phases::word_retry];
			const u32 yields = h[phases::empty_yield] + h[phases::put_yield] + h[phases::argument_yield] + h[phases::word_yield];
			const u32 control_hits = h[phases::control] + retries + yields +
				h[phases::nop] + h[phases::jump] + h[phases::call] + h[phases::ret] + h[phases::busy];
			const auto actions = std::exchange(phases::empty_actions, {});
			rsx_log.notice("RECOMPILER_FIFO_SOURCE: frames=%u put_hits=%u argument_hits=%u word_hits=%u other_hits=%u coalesced=%u",
				window_frames, h[phases::put_retry] + h[phases::put_yield], h[phases::argument_retry] + h[phases::argument_yield],
				h[phases::word_retry] + h[phases::word_yield], h[phases::empty_retry] + h[phases::empty_yield], actions.coalesced);
			rsx_log.notice("RECOMPILER_FIFO_WAIT: frames=%u retry_hits=%u yield_hits=%u nop_hits=%u jump_hits=%u call_hits=%u ret_hits=%u busy_hits=%u other_control_hits=%u retries=%u yields=%u quick_resumes=%u late_resumes=%u",
				window_frames, retries, yields, h[phases::nop],
				h[phases::jump], h[phases::call], h[phases::ret], h[phases::busy], h[phases::control],
				actions.retries, actions.yields, actions.quick_resumes, actions.late_resumes);
			rsx_log.notice("RECOMPILER_RSX_PHASE_WINDOW: frames=%u wall_us=%lld thread_us=%lld decode_hits=%u draw_hits=%u method_hits=%u control_hits=%u outside_hits=%u max_gap_us=%lld",
				window_frames, now_us - wall_start, budget, w.hits[phases::decode], w.hits[phases::draw],
				w.hits[phases::method], control_hits, w.hits[phases::outside], w.max_gap_us);
			window_frames = 0;
			window_start = cpu_us;
			wall_start = now_us;
		}
		if (requested != m_profiler.enabled)
		{
			requested = m_profiler.enabled;
			phases::empty_actions = {};
			if (requested)
			{
				observer.emplace();
				if (const int error = observer->start())
				{
					observer.reset();
					rsx_log.error("RSX phase observer unavailable: %d", error);
				}
				else phases::fifo.tag = &observer->tag;
			}
			else
			{
				phases::fifo.tag = nullptr;
				observer.reset();
			}
			recompiler::queue_timing::batch_calls = recompiler::queue_timing::batch_slots = 0;
			window_start = cpu_us;
			wall_start = now_us;
			window_frames = 0;
		}
		if (previous_cpu_us >= 0 && cpu_us >= previous_cpu_us)
			frame_cpu_us = cpu_us - previous_cpu_us;
		previous_cpu_us = cpu_us;
	}
#endif
	const s64 frame_gap_us = guest_frame && previous_guest_flip != frame_clock::time_point{}
		? frame_elapsed_us(previous_guest_flip, frame_begin) : 0;
	if (guest_frame)
		previous_guest_flip = frame_begin;
	frame_present_max_us = 0;

	// Check swapchain condition/status
	if (!m_swapchain->supports_automatic_wm_reports())
	{
		if (m_swapchain_dims.width != m_frame->client_width() + 0u ||
			m_swapchain_dims.height != m_frame->client_height() + 0u)
		{
			swapchain_unavailable = true;
		}
	}

	if (m_vsync_mode != g_cfg.video.vsync)
	{
		swapchain_unavailable = true;
	}

	if (swapchain_unavailable || should_reinitialize_swapchain)
	{
		// Reinitializing the swapchain is a failable operation. However, not all failures are fatal (e.g minimized window).
		// In the worst case, we can have the driver refuse to create the swapchain while we already deleted the previous one.
		// In such scenarios, we have to retry a few times before giving up as we cannot proceed without a swapchain.
		for (int i = 0; i < 10; ++i)
		{
			if (reinitialize_swapchain() || m_current_frame)
			{
				// If m_current_frame exists, then the initialization failure is non-fatal. Proceed as usual.
				break;
			}

			if (Emu.IsStopped())
			{
				m_frame->flip(m_context);
				return false;
			}

			std::this_thread::sleep_for(100ms);
		}
	}

	m_profiler.start();

	ensure(m_current_frame, "Invalid swapchain setup. Resizing the game window failed.");

	if (m_current_frame == &m_aux_frame_context)
	{
		m_current_frame = &m_frame_context_storage[m_current_queue_index];
		if (m_current_frame->swap_command_buffer)
		{
			// Its possible this flip request is triggered by overlays and the flip queue is in undefined state
			frame_context_cleanup(m_current_frame);
		}

		// Swap aux storage and current frame; aux storage should always be ready for use at all times
		m_current_frame->grab_resources(m_aux_frame_context);
	}
	else if (m_current_frame->swap_command_buffer)
	{
		if (info.stats.draw_calls > 0)
		{
			// This can be 'legal' if the window was being resized and no polling happened because of swapchain_unavailable flag
			rsx_log.error("Possible data corruption on frame context storage detected");
		}

		// There were no draws and back-to-back flips happened
		frame_context_cleanup(m_current_frame);
	}

	if (info.skip_frame || swapchain_unavailable)
	{
		if (!info.skip_frame)
		{
			ensure(swapchain_unavailable);

			// Perform a mini-flip here without invoking present code
			m_current_frame->swap_command_buffer = m_current_command_buffer;
			flush_command_queue(true);
			vk::advance_frame_counter();
			frame_context_cleanup(m_current_frame);
		}

		m_frame->flip(m_context);
		return false;
	}

	const auto& display_buffer = m_ctx->display_buffers[info.buffer];
	u32 buffer_width = display_buffer.width;
	u32 buffer_height = display_buffer.height;
	u32 buffer_pitch = display_buffer.pitch;

	u32 av_format;
	const auto& avconfig = g_fxo->get<rsx::avconf>();

	if (!buffer_width)
	{
		buffer_width = avconfig.resolution_x;
		buffer_height = avconfig.resolution_y;
	}

	if (avconfig.state)
	{
		av_format = avconfig.get_compatible_gcm_format();
		if (!buffer_pitch)
			buffer_pitch = buffer_width * avconfig.get_bpp();

		const size2u video_frame_size = avconfig.video_frame_size();
		buffer_width = std::min(buffer_width, video_frame_size.width);
		buffer_height = std::min(buffer_height, video_frame_size.height);
	}
	else
	{
		av_format = CELL_GCM_TEXTURE_A8R8G8B8;
		if (!buffer_pitch)
			buffer_pitch = buffer_width * 4;
	}

	// Scan memory for required data. This is done early to optimize waiting for the driver image acquire below.
	vk::viewable_image* image_to_flip = nullptr;
	vk::viewable_image* image_to_flip2 = nullptr;

	if (res() && info.buffer < m_ctx->display_buffers_count && buffer_width && buffer_height)
	{
		vk::present_surface_info present_info
		{
			.address = rsx::get_address(m_ctx, display_buffer.offset, CELL_GCM_LOCATION_LOCAL),
			.format = av_format,
			.width = buffer_width,
			.height = buffer_height,
			.pitch = buffer_pitch,
			.eye = 0
		};
		image_to_flip = get_present_source(&present_info, avconfig);

		if (avconfig.stereo_enabled) [[unlikely]]
		{
			const auto [unused, min_expected_height] = rsx::apply_resolution_scale<true>(RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, buffer_height + 30);
			if (image_to_flip->height() < min_expected_height)
			{
				// Get image for second eye
				const u32 image_offset = (buffer_height + 30) * buffer_pitch + display_buffer.offset;
				present_info.width = buffer_width;
				present_info.height = buffer_height;
				present_info.address = rsx::get_address(m_ctx, image_offset, CELL_GCM_LOCATION_LOCAL);
				present_info.eye = 1;

				image_to_flip2 = get_present_source(&present_info, avconfig);
			}
			else
			{
				// Account for possible insets
				const auto [unused2, scaled_buffer_height] = rsx::apply_resolution_scale<true>(RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, buffer_height);
				buffer_height = std::min<u32>(image_to_flip->height() - min_expected_height, scaled_buffer_height);
			}
		}

		buffer_width = present_info.width;
		buffer_height = present_info.height;
	}

	if (info.emu_flip)
	{
		RSX(m_ctx)->display_ctrl().evaluate_cpu_usage_reduction_limits();
	}

	// Prepare surface for new frame. Set no timeout here so that we wait for the next image if need be
	ensure(m_current_frame->present_image == umax);
	ensure(m_current_frame->swap_command_buffer == nullptr);

	const auto acquire_begin = frame_clock::now();
	u64 timeout = m_swapchain->get_swap_image_count() <= 2? 0ull: 100000000ull;
	while (VkResult status = m_swapchain->acquire_next_swapchain_image(m_current_frame->acquire_signal_semaphore, timeout, &m_current_frame->present_image))
	{
		switch (status)
		{
		case VK_TIMEOUT:
		case VK_NOT_READY:
		{
			// In some cases, after a fullscreen switch, the driver only allows N-1 images to be acquirable, where N = number of available swap images.
			// This means that any acquired images have to be released
			// before acquireNextImage can return successfully. This is despite the driver reporting 2 swap chain images available
			// This makes fullscreen performance slower than windowed performance as throughput is lowered due to losing one presentable image
			// Found on AMD Crimson 17.7.2


			// Whatever returned from status, this is now a spin
			timeout = 0ull;
			check_present_status();
			continue;
		}
		case VK_SUBOPTIMAL_KHR:
			should_reinitialize_swapchain = true;
			break;
		case VK_ERROR_OUT_OF_DATE_KHR:
			rsx_log.warning("vkAcquireNextImageKHR failed with VK_ERROR_OUT_OF_DATE_KHR. Flip request ignored until surface is recreated.");
			swapchain_unavailable = true;
#ifdef RPCS3_PS5
			if (!reinitialize_swapchain())
			{
				m_frame->flip(m_context);
				return false;
			}
#else
			reinitialize_swapchain();
			ensure(m_current_frame, "Could not reinitialize swapchain after VK_ERROR_OUT_OF_DATE_KHR signal!");
#endif
			continue;
		default:
			if (vk::die_with_error(status))
				return false;
		}

		if (should_reinitialize_swapchain)
		{
			// Image is valid, new swapchain will be generated later
			break;
		}
	}

	const auto acquire_end = frame_clock::now();

	// Confirm that the driver did not silently fail
	ensure(m_current_frame->present_image != umax);

	auto present_dims = m_swapchain_dims;
#ifdef RPCS3_PS5
	// The active VideoOut mode may have changed since the acquired image was created.
	if (auto* wsi = dynamic_cast<vk::swapchain_WSI*>(m_swapchain.get()))
	{
		const auto extent = wsi->get_image_extent();
		present_dims.width = extent.width;
		present_dims.height = extent.height;
	}
#endif
	// Calculate output dimensions. Done after swapchain acquisition in case it was recreated.
	areai aspect_ratio;
	if (!g_cfg.video.stretch_to_display_area)
	{
		const auto converted = avconfig.aspect_convert_region({ buffer_width, buffer_height }, present_dims);
		aspect_ratio = static_cast<areai>(converted);
	}
	else
	{
		aspect_ratio = { 0, 0, s32(present_dims.width), s32(present_dims.height) };
	}

	// Blit contents to screen..
	VkImage target_image = m_swapchain->get_image(m_current_frame->present_image);
	const auto present_layout = m_swapchain->get_optimal_present_layout();

	const VkImageSubresourceRange subresource_range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkImageLayout target_layout = present_layout;

	VkRenderPass single_target_pass = VK_NULL_HANDLE;
	vk::framebuffer_holder* direct_fbo = nullptr;
	rsx::simple_array<vk::viewable_image*> calibration_src;

	const auto overlay_manager = RSX(m_ctx)->overlay_manager();
	const bool has_overlay = (overlay_manager && overlay_manager->has_visible());
	const bool user_asked_for_screenshot = g_user_asked_for_screenshot.exchange(false);
	const bool user_is_recording = (g_recording_mode != recording_mode::stopped && m_frame->can_consume_frame());
	const bool need_media_capture = user_asked_for_screenshot || user_is_recording;

	const auto render_overlays = [&](vk::framebuffer_holder* fbo, const areau& area, const areau& display_area)
	{
		if (!has_overlay) return;

		// Lock to avoid modification during run-update chain
		auto ui_renderer = vk::get_overlay_pass<vk::ui_overlay_renderer>();
		std::lock_guard lock(*overlay_manager);

		for (const auto& view : overlay_manager->get_views())
		{
			const areau render_area = view->use_window_space ? display_area : area;
			ui_renderer->run(*m_current_command_buffer, render_area, fbo, single_target_pass, m_texture_upload_buffer_ring_info, *view.get());
		}
	};

	// WARNING: We have to do this here. We cannot touch the acquired image on the CB and then do a hard sync on it before it is submitted to the presentation engine.
	// That introduces a WRITE_AFTER_PRESENT (from the previous present) when we later try to present on a different CB
	if (image_to_flip && need_media_capture)
	{
		const usz sshot_size = buffer_height * buffer_width * 4;

		vk::buffer sshot_vkbuf(*m_device, utils::align(sshot_size, 0x100000), m_device->get_memory_mapping().host_visible_coherent,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, VMM_ALLOCATION_POOL_UNDEFINED);

		VkBufferImageCopy copy_info{};
		copy_info.bufferOffset = 0;
		copy_info.bufferRowLength = 0;
		copy_info.bufferImageHeight = 0;
		copy_info.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy_info.imageSubresource.baseArrayLayer = 0;
		copy_info.imageSubresource.layerCount = 1;
		copy_info.imageSubresource.mipLevel = 0;
		copy_info.imageOffset.x = 0;
		copy_info.imageOffset.y = 0;
		copy_info.imageOffset.z = 0;
		copy_info.imageExtent.width = buffer_width;
		copy_info.imageExtent.height = buffer_height;
		copy_info.imageExtent.depth = 1;

		vk::image* image_to_copy = image_to_flip;

		if (g_cfg.video.record_with_overlays && has_overlay)
		{
			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			const areai rect = areai(0, 0, buffer_width, buffer_height);
			image_to_copy = vk::copy_image_with_overlays(*m_device, *m_current_command_buffer, m_overlay_recording_img, image_to_flip, rect, single_target_pass, [&](vk::framebuffer_holder* fbo)
			{
				render_overlays(fbo, areau(rect), areau(rect));
			});
		}

		image_to_copy->push_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vk::copy_image_to_buffer(*m_current_command_buffer, image_to_copy, &sshot_vkbuf, copy_info);
		image_to_copy->pop_layout(*m_current_command_buffer);

		// We need to disable the driver manager temporarily as this next section is out of sequence.
		// We're not supposed to be halting the GPU here and we certainly do not want to run driver management as we will end up deleting temp resources too early.
		auto& driver_manager = g_fxo->get<vk::driver_manager_thread>();
		driver_manager.set_enabled(false);

		flush_command_queue(true);
		const auto src = sshot_vkbuf.map(0, sshot_size);
		std::vector<u8> sshot_frame(sshot_size);
		memcpy(sshot_frame.data(), src, sshot_size);
		sshot_vkbuf.unmap();

		// Restore the driver manager state to keep things from crashing...
		driver_manager.set_enabled(true);

		const bool is_bgra = image_to_copy->format() == VK_FORMAT_B8G8R8A8_UNORM;
		if (user_asked_for_screenshot)
		{
			m_frame->take_screenshot(std::move(sshot_frame), buffer_width, buffer_height, is_bgra);
		}
		else
		{
			m_frame->present_frame(std::move(sshot_frame), buffer_width * 4, buffer_width, buffer_height, is_bgra);
		}
	}

#ifdef HAVE_OPENXR
	// Keeps the OpenXR thread running while headset rendering is enabled. The setting can change at any time.
	openxr::set_consumer(openxr::consumer::headset_rendering, openxr::is_rendering_enabled());

	// Copy the frame for the headset. It is handed over in frame_context_cleanup once the GPU finished it.
	// Without a frame (e.g. while the progress dialogs are shown before the game presents anything) we only show the overlays.
	if (openxr::is_rendering_enabled() && (image_to_flip || has_overlay))
	{
		vk::image* left_image = image_to_flip;
		vk::image* right_image = image_to_flip2;
		openxr::eye_layout eyes{};

		if (image_to_flip)
		{
			eyes = openxr::get_eye_layout(buffer_width, buffer_height, image_to_flip->height(), avconfig.stereo_enabled, image_to_flip2 != nullptr);
		}
		else
		{
			const u32 width = buffer_width ? buffer_width : 1280;
			const u32 height = buffer_height ? buffer_height : 720;

			left_image = m_openxr_share.get_blank_image(*m_current_command_buffer, width, height);
			right_image = nullptr;
			eyes = openxr::get_eye_layout(width, height, height, false, false);
		}

		// The overlays are drawn directly to the window, so the share helper draws them into copies of the images
		vk::openxr_frame_share::overlay_callback draw_overlays;
		if (has_overlay)
		{
			draw_overlays = [&](vk::framebuffer_holder* fbo, VkRenderPass pass, const areau& area)
			{
				single_target_pass = pass; // Used by render_overlays
				render_overlays(fbo, area, area);
			};
		}

		m_current_frame->openxr_frame = m_openxr_share.present(*m_current_command_buffer, left_image, right_image, eyes, draw_overlays);
	}
#endif

	if (!image_to_flip || aspect_ratio.x1 || aspect_ratio.y1)
	{
		// Clear the window background to black
		target_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		VkClearColorValue clear_black {};

		vk::change_image_layout(*m_current_command_buffer, target_image, present_layout, target_layout, subresource_range);
		vkCmdClearColorImage(*m_current_command_buffer, target_image, target_layout, &clear_black, 1, &subresource_range);

		// Prevent WAW on transfer writes
		vk::insert_image_memory_barrier(
			*m_current_command_buffer,
			target_image,
			target_layout,
			target_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT,
			subresource_range
		);
	}

	const output_scaling_mode output_scaling = g_cfg.video.output_scaling.get();

	if (!m_upscaler || m_output_scaling != output_scaling)
	{
		m_output_scaling = output_scaling;

		if (m_output_scaling == output_scaling_mode::nearest)
		{
			m_upscaler = std::make_unique<vk::nearest_upscale_pass>();
		}
		else if (m_output_scaling == output_scaling_mode::fsr)
		{
			m_upscaler = std::make_unique<vk::fsr_upscale_pass>();
		}
		else
		{
			m_upscaler = std::make_unique<vk::bilinear_upscale_pass>();
		}
	}

	if (image_to_flip)
	{
		const bool use_full_rgb_range_output = g_cfg.video.full_rgb_range_output.get();

		if (!use_full_rgb_range_output || !rsx::fcmp(avconfig.gamma, 1.f) || avconfig.stereo_enabled) [[unlikely]]
		{
			if (image_to_flip) calibration_src.push_back(image_to_flip);
			if (image_to_flip2) calibration_src.push_back(image_to_flip2);

			if (m_output_scaling == output_scaling_mode::fsr && !avconfig.stereo_enabled) // 3D will be implemented later
			{
				// Run upscaling pass before the rest of the output effects pipeline
				// This can be done with all upscalers but we already get bilinear upscaling for free if we just out the filters directly
				VkImageBlit request = {};
				request.srcSubresource = { image_to_flip->aspect(), 0, 0, 1 };
				request.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				request.srcOffsets[0] = { 0, 0, 0 };
				request.srcOffsets[1] = { s32(buffer_width), s32(buffer_height), 1 };
				request.dstOffsets[0] = { 0, 0, 0 };
				request.dstOffsets[1] = { aspect_ratio.width(), aspect_ratio.height(), 1 };

				for (unsigned i = 0; i < calibration_src.size(); ++i)
				{
					const rsx::flags32_t mode = (i == 0) ? UPSCALE_LEFT_VIEW : UPSCALE_RIGHT_VIEW;
					calibration_src[i] = m_upscaler->scale_output(*m_current_command_buffer, image_to_flip, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, request, mode);
				}
			}

			vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, subresource_range);
			target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			direct_fbo = vk::get_framebuffer(*m_device, present_dims.width, present_dims.height, VK_FALSE, single_target_pass, m_swapchain->get_surface_format(), target_image);
			direct_fbo->add_ref();

			vk::get_overlay_pass<vk::video_out_calibration_pass>()->run(
				*m_current_command_buffer, areau(aspect_ratio), direct_fbo, calibration_src,
				avconfig.gamma, !use_full_rgb_range_output, avconfig.stereo_enabled, single_target_pass);

			direct_fbo->release();
		}
		else
		{
			// Do raw transfer here as there is no image object associated with textures owned by the driver (TODO)
			VkImageBlit rgn = {};
			rgn.srcSubresource = { image_to_flip->aspect(), 0, 0, 1 };
			rgn.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			rgn.srcOffsets[0] = { 0, 0, 0 };
			rgn.srcOffsets[1] = { s32(buffer_width), s32(buffer_height), 1 };
			rgn.dstOffsets[0] = { aspect_ratio.x1, aspect_ratio.y1, 0 };
			rgn.dstOffsets[1] = { aspect_ratio.x2, aspect_ratio.y2, 1 };

			if (target_layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
			{
				vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, subresource_range);
				target_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}

			m_upscaler->scale_output(*m_current_command_buffer, image_to_flip, target_image, target_layout, rgn, UPSCALE_AND_COMMIT | UPSCALE_DEFAULT_VIEW);
		}
	}

	if (g_cfg.video.debug_overlay || has_overlay)
	{
		if (target_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
		{
			// Change the image layout whilst setting up a dependency on waiting for the blit op to finish before we start writing
			VkImageMemoryBarrier barrier = {};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			barrier.oldLayout = target_layout;
			barrier.image = target_image;
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.subresourceRange = subresource_range;
			vkCmdPipelineBarrier(*m_current_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_DEPENDENCY_BY_REGION_BIT, 0, nullptr, 0, nullptr, 1, &barrier);

			target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}

		if (!direct_fbo)
		{
			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			direct_fbo = vk::get_framebuffer(*m_device, present_dims.width, present_dims.height, VK_FALSE, single_target_pass, m_swapchain->get_surface_format(), target_image);
		}

		direct_fbo->add_ref();

		const areau display_area = {0, 0, static_cast<u32>(present_dims.width), static_cast<u32>(present_dims.height)};
		render_overlays(direct_fbo, areau(aspect_ratio), display_area);

		if (g_cfg.video.debug_overlay && res())
		{
			const auto num_dirty_textures = res()->texture_cache.get_unreleased_textures_count();
			const auto texture_memory_size = res()->texture_cache.get_texture_memory_in_use() / (1024 * 1024);
			const auto tmp_texture_memory_size = res()->texture_cache.get_temporary_memory_in_use() / (1024 * 1024);
			const auto num_flushes = res()->texture_cache.get_num_flush_requests();
			const auto num_mispredict = res()->texture_cache.get_num_cache_mispredictions();
			const auto num_speculate = res()->texture_cache.get_num_cache_speculative_writes();
			const auto num_misses = res()->texture_cache.get_num_cache_misses();
			const auto num_unavoidable = res()->texture_cache.get_num_unavoidable_hard_faults();
			const auto cache_miss_ratio = static_cast<u32>(ceil(res()->texture_cache.get_cache_miss_ratio() * 100));
			const auto num_texture_upload = res()->texture_cache.get_texture_upload_calls_this_frame();
			const auto num_texture_upload_miss = res()->texture_cache.get_texture_upload_misses_this_frame();
			const auto texture_upload_miss_ratio = res()->texture_cache.get_texture_upload_miss_percentage();
			const auto texture_copies_ellided = res()->texture_cache.get_texture_copies_ellided_this_frame();
			const auto vertex_cache_hit_count = (info.stats.vertex_cache_request_count - info.stats.vertex_cache_miss_count);
			const auto vertex_cache_hit_ratio = info.stats.vertex_cache_request_count
				? (vertex_cache_hit_count * 100) / info.stats.vertex_cache_request_count
				: 0;
			const auto program_cache_lookups = info.stats.program_cache_lookups_total;
			const auto program_cache_ellided = info.stats.program_cache_lookups_ellided;
			const auto program_cache_ellision_rate = program_cache_lookups
				? (program_cache_ellided * 100) / program_cache_lookups
				: 0;

			rsx::overlays::set_debug_overlay_text(fmt::format(
				"Internal Resolution:      %s\n"
				"RSX Load:                 %3d%%\n"
				"draw calls: %17d\n"
				"submits: %20d\n"
				"draw call setup: %12dus\n"
				"vertex upload time: %9dus\n"
				"texture upload time: %8dus\n"
				"draw call execution: %8dus\n"
				"submit and flip: %12dus\n"
				"Unreleased textures: %8d\n"
				"Texture cache memory: %7dM\n"
				"Temporary texture memory: %3dM\n"
				"Flush requests: %13d  = %2d (%3d%%) hard faults, %2d unavoidable, %2d misprediction(s), %2d speculation(s)\n"
				"Texture uploads: %12u (%u from CPU - %02u%%, %u copies avoided)\n"
				"Vertex cache hits: %10u/%u (%u%%)\n"
				"Program cache lookup ellision: %u/%u (%u%%)",
				info.stats.framebuffer_stats.to_string(RSX(m_ctx)->resolution_scaling_config, !m_config.supports_hw_msaa),
				RSX(m_ctx)->get_load(), info.stats.draw_calls, info.stats.submit_count, info.stats.setup_time, info.stats.vertex_upload_time,
				info.stats.textures_upload_time, info.stats.draw_exec_time, info.stats.flip_time,
				num_dirty_textures, texture_memory_size, tmp_texture_memory_size,
				num_flushes, num_misses, cache_miss_ratio, num_unavoidable, num_mispredict, num_speculate,
				num_texture_upload, num_texture_upload_miss, texture_upload_miss_ratio, texture_copies_ellided,
				vertex_cache_hit_count, info.stats.vertex_cache_request_count, vertex_cache_hit_ratio,
				program_cache_ellided, program_cache_lookups, program_cache_ellision_rate)
			);
		}

		direct_fbo->release();
	}

	if (target_layout != present_layout)
	{
		vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, present_layout, subresource_range);
	}

	const auto queue_begin = frame_clock::now();
	queue_swap_request();
	const auto queue_end = frame_clock::now();

	m_ctx->stats.flip_time = m_profiler.duration();

	if (guest_frame)
	{
		const s64 acquire_us = frame_elapsed_us(acquire_begin, acquire_end);
		const s64 queue_us = frame_elapsed_us(queue_begin, queue_end);
		if (slow_guest_frame(frame_gap_us, acquire_us, queue_us, frame_present_max_us) &&
			(previous_frame_report == frame_clock::time_point{} || frame_elapsed_us(previous_frame_report, queue_end) >= 250'000))
		{
			previous_frame_report = queue_end;
			rsx_log.notice("RECOMPILER_FRAME: gap_us=%lld acquire_us=%lld queue_us=%lld present_max_us=%lld draws=%u buffer=%u",
				frame_gap_us, acquire_us, queue_us, frame_present_max_us, info.stats.draw_calls, info.buffer);
			if (m_profiler.enabled)
			{
				const auto& stats = info.stats;
#ifdef RPCS3_PS5
				rsx_log.notice("RECOMPILER_RSX_INTERVAL: gap_us=%lld thread_cpu_us=%lld", frame_gap_us, frame_cpu_us);
				if (draw_interval.valid)
				{
					const auto& r = draw_interval.rsx;
					const auto& q = draw_interval.worker;
					rsx_log.notice("RECOMPILER_DRAW_SETUP: analysis_us=%lld program_env_us=%lld surfaces_us=%lld dynamic_state_us=%lld bind_tail_us=%lld before_state_us=%lld commands_requested=%llu commands_skipped=%llu",
						setup_interval.analysis, setup_interval.program_env, setup_interval.surfaces, setup_interval.dynamic_state,
						setup_interval.bind_tail, setup_interval.before_state, setup_interval.commands_requested, setup_interval.commands_skipped);
					rsx_log.notice("RECOMPILER_DRAW_TIMES: publish_us=%lld fence_us=%lld event_us=%lld query_us=%lld exact_reads=%lld cached_checks=%lld queue_calls=%lld lock_us=%lld driver_us=%lld reused_draw_scopes=%lld",
						r.publish / 1000, r.fence / 1000, r.event / 1000, r.query / 1000, r.exact_reads, r.cached_checks, q.calls, q.lock_us, q.driver_us, r.reused_draw_scopes);
					if (radv_ps5_read_occlusion_poll)
						rsx_log.notice("RECOMPILER_ZCULL_AVAILABILITY: pending_us=%llu blocked_slots=%llu early_hints=%u",
							zcull_pending_ns / 1000, zcull_blocked_slots, 0u);
					if (radv_ps5_read_occlusion_poll_sources)
						rsx_log.notice("RECOMPILER_ZCULL_SOURCE: other_us=%llu sync_us=%llu read_barrier_us=%llu background_us=%llu",
							zcull_wait_sources[0] / 1000, zcull_wait_sources[1] / 1000,
							zcull_wait_sources[2] / 1000, zcull_wait_sources[3] / 1000);
				}
#endif
				rsx_log.notice("RECOMPILER_RSX_PROFILE: setup_us=%lld vertex_us=%lld texture_us=%lld draw_us=%lld flip_us=%lld submits=%u",
					stats.setup_time, stats.vertex_upload_time, stats.textures_upload_time, stats.draw_exec_time,
					m_ctx->stats.flip_time, stats.submit_count);
			}
		}
	}

	m_frame->flip(m_context);
	return true;
}

void VKGSRender::post_present()
{
	// Data sync
	const rsx::surface_scaling_config_t active_res_scaling_config =
	{
		.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
		.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
	};

	if (res() && active_res_scaling_config != res()->surface_cache.scaling_config())
	{
		// First, try to reclaim any memory since the res scale upgrade is so memory intensive
		if (const auto severity = vk::vmm_determine_memory_load_severity();
			severity > rsx::problem_severity::low && res()->surface_cache.handle_memory_pressure(*m_current_command_buffer, severity))
		{
			flush_command_queue(true);
		}

		// Then apply the change
		res()->surface_cache.sync_scaling_config(*m_current_command_buffer, active_res_scaling_config);
		RSX(m_ctx)->resolution_scaling_config = active_res_scaling_config;

		// Finally reclaim any unused resources
		if (const auto severity = vk::vmm_determine_memory_load_severity();
			severity > rsx::problem_severity::low && res()->surface_cache.handle_memory_pressure(*m_current_command_buffer, severity))
		{
			flush_command_queue(true);
		}
	}
}
