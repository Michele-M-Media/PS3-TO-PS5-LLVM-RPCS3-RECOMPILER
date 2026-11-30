#pragma once

#include "recompiler_shader_warmup_cache.h"
#include "recompiler_feedback_pass.h"
#include "rpcs3_shader_preload_catalog.h"
#include "Emu/cache_utils.hpp"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"

#include <bit>
#include <cmath>

namespace vk::recompiler_warmup
{
	using enum program_common::interpreter::compiler_option;
	using recompiler_shader_warmup::profile;

	// Vulkan structs are copied individually and all process pointers are excluded.
	struct record
	{
		u64 options;
		u64 renderpass;
		VkPipelineInputAssemblyStateCreateInfo input;
		VkPipelineDepthStencilStateCreateInfo depth;
		VkPipelineColorBlendAttachmentState attachments[4];
		VkPipelineColorBlendStateCreateInfo blend;
		VkPipelineRasterizationStateCreateInfo raster;
		VkPipelineMultisampleStateCreateInfo multisample;
		VkSampleMask sample_mask;

		vk::pipeline_props properties() const
		{
			vk::pipeline_props result{};
			result.renderpass_key = renderpass;
			result.state.ia = input;
			result.state.ds = depth;
			std::copy(std::begin(attachments), std::end(attachments), std::begin(result.state.att_state));
			result.state.cs = blend;
			result.state.cs.pAttachments = result.state.att_state;
			result.state.rs = raster;
			result.state.ms = multisample;
			result.state.temp_storage.msaa_sample_mask = sample_mask;
			return result;
		}

		bool operator==(const record& other) const
		{
			if (std::memcmp(this, &other, sizeof(record)) == 0)
				return true;
			return options == other.options && properties() == other.properties();
		}
	};
	static_assert(std::is_trivially_copyable_v<record>);

	inline bool is_rsx_color_target(VkFormat format)
	{
		// These surface formats are produced by VKGSRender but are not startup presets.
		switch (format)
		{
		case VK_FORMAT_R5G6B5_UNORM_PACK16:
		case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
		case VK_FORMAT_R32G32B32A32_SFLOAT:
			return true;
		default:
			return std::find(std::begin(shader_preload_catalog::source_formats),
				std::end(shader_preload_catalog::source_formats), format) !=
				std::end(shader_preload_catalog::source_formats);
		}
	}

	inline bool valid_record(const record& data, const vk::render_device& device)
	{
		constexpr u64 valid_options = COMPILER_OPT_ALL_VS_MASK | COMPILER_OPT_ALL_FS_MASK;
		// VKRenderPass encodes raster-only passes with bit 63, and input attachments in 37-41.
		// Input attachment and reserved bits still use the normal draw-time path.
		constexpr u64 no_attachments_flag = u64{1} << 63;
		const bool no_attachments = (data.renderpass & no_attachments_flag) != 0;
		const auto samples = data.multisample.rasterizationSamples;
		if ((data.options & ~valid_options) || std::popcount(data.options & COMPILER_OPT_ALPHA_TEST_MASK) > 1 ||
			data.blend.attachmentCount > 4 || data.input.pNext || data.depth.pNext || data.blend.pNext ||
			data.raster.pNext || data.multisample.pNext || data.blend.pAttachments || data.multisample.pSampleMask ||
			data.input.sType != VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO ||
			data.depth.sType != VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO ||
			data.blend.sType != VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO ||
			data.raster.sType != VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO ||
			data.multisample.sType != VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO ||
			!recompiler_shader_warmup::sample_count_matches(data.renderpass, samples) ||
			((data.renderpass & ~no_attachments_flag) >> 37) ||
			(data.depth.depthBoundsTestEnable && !device.get_depth_bounds_support()))
		{
			return false;
		}

		// Validate render states before creating Vulkan pipelines from the journal.
		const auto color = static_cast<VkFormat>(data.renderpass & 0xff);
		const auto depth = static_cast<VkFormat>((data.renderpass >> 8) & 0xff);
		const bool has_stencil = depth == VK_FORMAT_D24_UNORM_S8_UINT || depth == VK_FORMAT_D32_SFLOAT_S8_UINT;
		if (color != VK_FORMAT_UNDEFINED && !is_rsx_color_target(color))
			return false;
		if (depth != VK_FORMAT_UNDEFINED && depth != VK_FORMAT_D16_UNORM && depth != VK_FORMAT_D32_SFLOAT && !has_stencil)
			return false;
		if ((data.blend.attachmentCount > 0) != (color != VK_FORMAT_UNDEFINED) ||
			no_attachments != (color == VK_FORMAT_UNDEFINED && depth == VK_FORMAT_UNDEFINED))
			return false;
		const auto& gpu = device.gpu();
		const auto& limits = gpu.get_limits();
		if (data.blend.attachmentCount > std::min(limits.maxColorAttachments, limits.maxFragmentOutputAttachments) ||
			(no_attachments && !(limits.framebufferNoAttachmentsSampleCounts & samples)))
			return false;
		const bool multisampling_enabled = g_cfg.video.antialiasing_level != msaa_level::none;
		if ((data.multisample.alphaToOneEnable && (!multisampling_enabled || !device.get_alpha_to_one_support())) ||
			!std::isfinite(data.multisample.minSampleShading) || data.multisample.minSampleShading < 0.f ||
			data.multisample.minSampleShading > 1.f)
			return false;
		if (data.multisample.sampleShadingEnable)
		{
			VkPhysicalDeviceFeatures features{};
			vkGetPhysicalDeviceFeatures(gpu, &features);
			if (!multisampling_enabled || !features.sampleRateShading)
				return false;
		}
		if (samples != VK_SAMPLE_COUNT_1_BIT)
		{
			if (!multisampling_enabled ||
				(color != VK_FORMAT_UNDEFINED && !(limits.framebufferColorSampleCounts & samples)) ||
				(depth != VK_FORMAT_UNDEFINED && !(limits.framebufferDepthSampleCounts & samples)) ||
				(has_stencil && !(limits.framebufferStencilSampleCounts & samples)))
				return false;
		}
		const auto attachment_count = data.blend.attachmentCount + (depth != VK_FORMAT_UNDEFINED);
		for (unsigned i = 0; i < 5; ++i)
		{
			const u64 layout = (data.renderpass >> (22 + 3 * i)) & 7;
			if (i >= attachment_count)
			{
				if (layout)
					return false;
				continue;
			}
			const auto ordinary_layout = i < data.blend.attachmentCount ?
				VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			if (layout != VK_IMAGE_LAYOUT_GENERAL && layout != static_cast<u64>(ordinary_layout) &&
				(layout != recompiler_feedback::feedback_layout || !device.get_framebuffer_loops_support()))
				return false;
		}
		const auto supports_attachment_samples = [&](VkFormat format, VkImageUsageFlags usage)
		{
			VkImageFormatProperties properties{};
			return vkGetPhysicalDeviceImageFormatProperties(gpu, format, VK_IMAGE_TYPE_2D,
				VK_IMAGE_TILING_OPTIMAL, usage, 0, &properties) == VK_SUCCESS &&
				(properties.sampleCounts & samples);
		};
		if (color != VK_FORMAT_UNDEFINED)
		{
			const auto color_features = device.get_format_properties(color).optimalTilingFeatures;
			if (!(color_features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
				!supports_attachment_samples(color, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
				(!(color_features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) &&
					std::any_of(data.attachments, data.attachments + data.blend.attachmentCount,
						[](const auto& attachment) { return attachment.blendEnable; })))
				return false;
		}
		return depth == VK_FORMAT_UNDEFINED ||
			((device.get_format_properties(depth).optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
				supports_attachment_samples(depth, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
	}

	inline record from_pipeline(u64 options, const vk::pipeline_props& props)
	{
		record data{};
		data.options = options;
		data.renderpass = props.renderpass_key;
		data.input = props.state.ia;
		data.depth = props.state.ds;
		std::copy(std::begin(props.state.att_state), std::end(props.state.att_state), std::begin(data.attachments));
		data.blend = props.state.cs;
		data.blend.pAttachments = nullptr;
		data.raster = props.state.rs;
		data.multisample = props.state.ms;
		data.multisample.pSampleMask = nullptr;
		data.sample_mask = props.state.temp_storage.msaa_sample_mask;
		return data;
	}

	struct journal
	{
		std::string path;
		profile device_profile{};
		std::vector<record> records;
		std::vector<record> warmed;

		void open(const vk::render_device& device)
		{
			*this = {};
			if (Emu.GetTitleID().empty() || g_cfg.video.disable_on_disk_shader_cache)
				return;
			const std::string cache = rpcs3::cache::get_ppu_cache();
			if (cache.empty())
				return;
			path = cache + "recompiler-rsx-warmup-v2.bin";
			VkPhysicalDeviceProperties properties{};
			vkGetPhysicalDeviceProperties(device.gpu(), &properties);
			device_profile = {properties.vendorID, properties.deviceID, properties.driverVersion, properties.apiVersion};
			static_assert(VK_UUID_SIZE == 4 * sizeof(std::uint32_t));
			std::memcpy(device_profile.data() + 4, properties.pipelineCacheUUID, VK_UUID_SIZE);
			fs::file file(path);
			const bool legacy = !file;
			if (legacy)
			{
				const auto legacy_path = cache + "recompiler-rsx-warmup-v1.bin";
				if (fs::is_file(legacy_path + ".in-progress"))
				{
					rsx_log.warning("RECOMPILER_SHADER_WARMUP: retained legacy journal after interrupted preload");
					return;
				}
				file = fs::file(legacy_path);
			}
			if (!file)
				return;
			const auto size = file.size();
			constexpr auto limit = sizeof(recompiler_shader_warmup::file_header) + sizeof(record) * recompiler_shader_warmup::capacity;
			if (size > limit)
			{
				rsx_log.warning("RECOMPILER_SHADER_WARMUP: journal too large");
				return;
			}
			std::vector<std::byte> bytes(size);
			if (file.read(bytes.data(), size) != size)
				return;
			if (auto decoded = recompiler_shader_warmup::decode<record>(device_profile, bytes))
			{
				for (auto& item : *decoded)
				{
					if (legacy)
					{
						const auto options = recompiler_shader_warmup::migrate_v1_options(item.options);
						if (!options)
							continue;
						item.options = *options;
					}
					if (valid_record(item, device))
						records.push_back(item);
				}
			}
			else
			{
				rsx_log.warning("RECOMPILER_SHADER_WARMUP: incompatible or damaged journal");
			}
		}

		void learn(u64 options, const vk::pipeline_props& props, s64 elapsed_us, const vk::render_device& device)
		{
			if (path.empty() || elapsed_us < recompiler_shader_warmup::learn_threshold_us)
				return;
			const auto item = from_pipeline(options, props);
			if (!valid_record(item, device) || !recompiler_shader_warmup::remember(records, item, elapsed_us))
				return;
			Emu.CallFromMainThread([file_path = path, bytes = recompiler_shader_warmup::encode<record>(device_profile, records), options, key = item.renderpass]
			{
				fs::pending_file file(file_path);
				if (file.file && file.file.write(bytes.data(), bytes.size()) == bytes.size() && file.commit())
					rsx_log.notice("RECOMPILER_SHADER_WARMUP: saved flags=0x%llx renderpass=0x%llx", options, key);
				else
					rsx_log.warning("RECOMPILER_SHADER_WARMUP: journal write failed (%s)", fs::g_tls_error);
			}, nullptr, false);
		}

		bool begin_preload() const
		{
			const std::string marker = path + ".in-progress";
			if (fs::is_file(marker))
			{
				rsx_log.warning("RECOMPILER_SHADER_WARMUP: retained journal after interrupted preload");
				return false;
			}
			fs::pending_file file(marker);
			constexpr char pending = '1';
			if (file.file && file.file.write(&pending, sizeof(pending)) == sizeof(pending) && file.commit(false))
				return true;
			rsx_log.warning("RECOMPILER_SHADER_WARMUP: could not mark preload (%s)", fs::g_tls_error);
			return false;
		}

		void end_preload() const
		{
			if (!fs::remove_file(path + ".in-progress"))
				rsx_log.warning("RECOMPILER_SHADER_WARMUP: could not release preload marker (%s)", fs::g_tls_error);
		}

		void log_hit(u64 options, const vk::pipeline_props& props)
		{
			const auto found = std::find_if(warmed.begin(), warmed.end(), [&](const record& item)
			{
				return item.options == options && item.renderpass == props.renderpass_key && item.properties() == props;
			});
			if (found != warmed.end())
			{
				rsx_log.notice("RECOMPILER_SHADER_WARMUP: hit flags=0x%llx renderpass=0x%llx", options, props.renderpass_key);
				warmed.erase(found);
			}
		}
	};
}
