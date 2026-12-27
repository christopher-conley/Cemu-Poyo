#pragma once

// Pure C++17 wall-clock AX tick pacer for rollback-free audio mode.
//
// In single-core deterministic rollback, all 3 Wii U PPC cores serialize onto one
// virtual cycle counter (`g_virtualCycles`), so heavy live frames (e.g. Lylat Cruise,
// particle bursts, 3P/4P) can exceed 1 virtual VSync (20.72M cycles = 16.67 ms) and
// advance 2 virtual VSyncs (33.33 ms = 11 AX ticks) inside a single 16.67 ms real frame.
// When rollback-free audio is active (AX RAM & AXIst excluded from rollback snapshots),
// gating live-frame AX ticks by host wall-clock credit (3.0 ms nominal = exact 48 kHz,
// 2.9 ms gentle refill when the host audio ring needs additional blocks) eliminates
// virtual-clock audio overrun storms while preserving a fence safety valve for guest
// audio-stop spin loops.

#include <algorithm>
#include <cstdint>

class RollbackAudioClockPacer
{
public:
	static constexpr uint64_t kAxTickNominalNs = 3'000'000ULL;    // 3.0 ms -> exact 48,000 Hz
	static constexpr uint64_t kAxTickFastNs = 2'940'000ULL;       // 2.94 ms (+2.0% gentle refill; avoids fighting PI skew)
	static constexpr uint64_t kSteadyMaxCreditNs = 21'000'000ULL; // <= 21 ms bank in steady state (absorbs 1-frame jitter, blocks 2-VSync 33 ms burst)
	static constexpr uint64_t kRefillMaxCreditNs = 30'000'000ULL; // <= 30 ms bank while host ring actively needs refill (<= 2.5 blocks, stays below hardMax)
	static constexpr uint64_t kInitialCreditNs = 18'000'000ULL;   // 6 ticks ready at Frame 0 start

	void Reset(uint64_t nowNs) noexcept
	{
		m_lastWallNs = nowNs;
		m_creditNs = kInitialCreditNs;
		m_initialized = true;
		m_ticksAllowed = 0u;
		m_ticksSuppressed = 0u;
		m_fenceOverrides = 0u;
	}

	void Disarm() noexcept
	{
		m_initialized = false;
		m_lastWallNs = 0u;
		m_creditNs = 0u;
	}

	void TopUp(uint64_t nowNs, bool needRefill = false) noexcept
	{
		if (!m_initialized)
		{
			Reset(nowNs);
			return;
		}
		const uint64_t capNs = needRefill ? kRefillMaxCreditNs : kSteadyMaxCreditNs;
		if (nowNs > m_lastWallNs)
		{
			const uint64_t elapsedNs = nowNs - m_lastWallNs;
			m_lastWallNs = nowNs;
			const uint64_t boundedAdd = std::min<uint64_t>(elapsedNs, capNs);
			m_creditNs = std::min<uint64_t>(capNs, m_creditNs + boundedAdd);
		}
		else if (m_creditNs > capNs)
		{
			m_creditNs = capNs;
		}
	}

	bool TryConsumeTick(bool needAdditionalBlocks, bool fenceFallback) noexcept
	{
		if (!m_initialized)
			return true;
		const uint64_t costNs = needAdditionalBlocks ? kAxTickFastNs : kAxTickNominalNs;
		if (m_creditNs >= costNs)
		{
			m_creditNs -= costNs;
			++m_ticksAllowed;
			return true;
		}
		if (fenceFallback)
		{
			++m_ticksAllowed;
			++m_fenceOverrides;
			return true;
		}
		++m_ticksSuppressed;
		return false;
	}

	uint64_t CreditNs() const noexcept { return m_creditNs; }
	uint64_t TicksAllowed() const noexcept { return m_ticksAllowed; }
	uint64_t TicksSuppressed() const noexcept { return m_ticksSuppressed; }
	uint64_t FenceOverrides() const noexcept { return m_fenceOverrides; }
	bool IsInitialized() const noexcept { return m_initialized; }

private:
	bool m_initialized = false;
	uint64_t m_lastWallNs = 0u;
	uint64_t m_creditNs = 0u;
	uint64_t m_ticksAllowed = 0u;
	uint64_t m_ticksSuppressed = 0u;
	uint64_t m_fenceOverrides = 0u;
};
