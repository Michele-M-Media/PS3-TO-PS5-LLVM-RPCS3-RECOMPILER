#pragma once

#include <cstdint>
#include <limits>
#include <atomic>

#if defined(RPCS3_PS5) && defined(ARCH_X64)
#include "Utilities/File.h"
#include <cstdlib>
#include <string>
#endif

namespace recompiler::spu_async
{
	enum class mode { standard, hybrid, background };

	constexpr mode select(bool async, bool hybrid)
	{
		if (async)
			return mode::background;
		return hybrid ? mode::hybrid : mode::standard;
	}

	constexpr unsigned workers(mode current, unsigned usual)
	{
		return current == mode::background ? 1 : usual;
	}

	constexpr bool valid_redirect(std::int64_t rel)
	{
		return rel >= std::numeric_limits<std::int32_t>::min() && rel <= std::numeric_limits<std::int32_t>::max();
	}

	// Background mode has one worker. Allow one running and one queued request.
	class promotion_slots
	{
		std::atomic<unsigned> m_count{0};

	public:
		bool reserve()
		{
			auto count = m_count.load();
			while (count < 2)
			{
				if (m_count.compare_exchange_weak(count, count + 1))
					return true;
			}
			return false;
		}

		void release()
		{
			m_count.fetch_sub(1);
		}
	};

#if defined(RPCS3_PS5) && defined(ARCH_X64)
	inline mode ps5_mode()
	{
		static const mode selected = []
		{
			const char* app_root = std::getenv("RPCS3_PS5_APP_ROOT");
			if (!app_root || !*app_root)
				return mode::standard;
			const std::string root(app_root);
			return select(fs::is_file(root + "/spu-async.enable"), fs::is_file(root + "/spu-hybrid.enable"));
		}();
		return selected;
	}
#endif
}
