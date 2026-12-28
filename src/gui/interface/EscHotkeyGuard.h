#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace WindowSystem
{
	inline uint64_t MonotonicNowMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count());
	}

	inline void ExtendEscapeSuppressionUntil(std::atomic<uint64_t>& untilMs,
	                                         uint64_t nowMs,
	                                         uint64_t windowMs = 450u) noexcept
	{
		const uint64_t target = nowMs + windowMs;
		uint64_t prev = untilMs.load(std::memory_order_relaxed);
		while (prev < target &&
		       !untilMs.compare_exchange_weak(prev, target, std::memory_order_release, std::memory_order_relaxed))
		{
		}
	}

	// Guards MainWindow::OnKeyUp so pressing Escape to dismiss Chat, Code Prompts,
	// With Friends modal, or swkbd on KeyDown never leaks its KeyUp to HotkeySettings
	// (which would trigger Escape close/exit hotkeys).
	inline bool ShouldSuppressEscapeHotkeyOnKeyUp(bool isEscapeKey,
	                                              bool swkbdActive,
	                                              bool chatTyping,
	                                              bool& suppressNextEscKeyUpInOut,
	                                              uint64_t nowMs,
	                                              uint64_t suppressUntilMs) noexcept
	{
		if (swkbdActive || chatTyping)
		{
			if (isEscapeKey)
				suppressNextEscKeyUpInOut = false;
			return true;
		}
		if (!isEscapeKey)
			return false;
		const bool latched = suppressNextEscKeyUpInOut;
		suppressNextEscKeyUpInOut = false;
		return latched || (suppressUntilMs != 0u && nowMs < suppressUntilMs);
	}
} // namespace WindowSystem
