#pragma once

// Pure C++20 BrawlOnline-parity Slow-PC detection and player-facing warning engine.
//
// Mirrors BrawlOnline's GameplaySession.cpp UpdateSlowNotice() / ShowSlowNotice()
// (HARD_SYNC_UNTIL = 120, SLOW_CHECK_FRAMES = 300, SLOW_CHECKS = 2, SLOW_FPS = 58.0,
// LATE_MS = 2.0, OSD::Duration::VERY_LONG = 10000 ms, OSD::Color::YELLOW = 0xFFFFFF30)
// mapped cleanly onto libwiiunet's zero-extra-byte wire flags (behind_known, behind,
// 3-bit fps_hint, inferred_behind, observed_fps, own_late_frames):
//   - Self slow PC:  "Your PC can't keep up. Expect slowdowns."
//   - Peer slow PC:  "<name>'s PC can't keep up. Expect slowdowns."
//   - Blind/unnamed: "The other player's PC can't keep up. Expect slowdowns."
//   - Shown at most ONCE per match for self and ONCE per match per slow remote slot
//     in 2P/3P/4P, both on-screen (10 s yellow OSD, visible even when Chat is hidden)
//     and via BrawlOnlineCore::ChatAddNotice().
//   - Pure network lag / high ping / jitter never fires PC blame (neither side crosses
//     >50% non-rollback own_late). Single-window hitches (e.g. shader compiles) reset
//     the consecutive-window streak to 0.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace ForGloryOnline
{

class SlowPeerNoticeTracker
{
public:
	static constexpr int32_t kHardSyncUntilFrames = 120;
	static constexpr int32_t kSlowCheckFrames = 300;
	static constexpr int kSlowChecksRequired = 2;
	static constexpr double kSlowFpsThreshold = 58.0;
	static constexpr int32_t kPeerNoticeMinFrame =
		kHardSyncUntilFrames + kSlowCheckFrames * kSlowChecksRequired; // 720
	static constexpr double kLateThresholdMs = 2.0;
	static constexpr uint32_t kNoticeDurationMs = 10000u; // OSD::Duration::VERY_LONG
	static constexpr uint32_t kNoticeFadeOutMs = 1000u;
	static constexpr uint32_t kNoticeColorArgb = 0xFFFFFF30u; // OSD::Color::YELLOW
	static constexpr int kMaxSlots = 8;
	static constexpr size_t kMaxCleanNameBytes = 32u;

	struct PeerSample
	{
		bool connected = false;
		bool behindKnown = false;
		bool behind = false;
		bool inferredBehind = false;
		uint8_t fpsHint = 0u;
		double observedFps = 0.0;
		std::string_view name{};
	};

	struct FrameInput
	{
		int32_t simFrame = 0;
		uint64_t nowUs = 0u;
		uint64_t ownLateFrames = 0u;
		bool localBehind = false;
		int localSlot = 0;
		int numPlayers = 2;
		bool rankedBlindActive = false;
		std::array<PeerSample, kMaxSlots> peers{};
	};

	struct EmittedNotice
	{
		bool isSelf = false;
		int slot = -1;
		double fps = 0.0;
		std::string text;
		uint32_t durationMs = kNoticeDurationMs;
		uint32_t colorArgb = kNoticeColorArgb;
	};

	struct ActiveOsdNotice
	{
		std::string text;
		uint64_t createdAtUs = 0u;
		uint64_t expiresAtUs = 0u;
		uint32_t colorArgb = kNoticeColorArgb;

		float AlphaAt(uint64_t nowUs) const noexcept
		{
			if (nowUs >= expiresAtUs)
				return 0.0f;
			const uint64_t remUs = expiresAtUs - nowUs;
			const uint64_t fadeUs = static_cast<uint64_t>(kNoticeFadeOutMs) * 1000ULL;
			if (remUs >= fadeUs || fadeUs == 0u)
				return 1.0f;
			return std::clamp(static_cast<float>(remUs) / static_cast<float>(fadeUs), 0.0f, 1.0f);
		}
	};

	static double DecodeFpsHint(uint8_t hint) noexcept
	{
		static constexpr double kTable[8] = {0.0, 56.5, 53.0, 49.0, 45.0, 41.0, 37.0, 30.0};
		return kTable[hint & 0x07u];
	}

	static std::string SanitizePeerName(std::string_view raw)
	{
		std::string out;
		out.reserve(std::min(raw.size(), kMaxCleanNameBytes));
		bool lastWasSpace = true;
		for (unsigned char ch : raw)
		{
			if (ch < 0x20u || ch == 0x7Fu)
				continue;
			if (ch == ' ')
			{
				if (lastWasSpace)
					continue;
				lastWasSpace = true;
			}
			else
			{
				lastWasSpace = false;
			}
			if (out.size() >= kMaxCleanNameBytes)
				break;
			out.push_back(static_cast<char>(ch));
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	}

	static std::string FormatSlowNoticeText(bool isSelf, std::string_view peerName, bool rankedBlindActive)
	{
		if (isSelf)
			return "Your PC can't keep up. Expect slowdowns.";
		if (!rankedBlindActive)
		{
			const std::string clean = SanitizePeerName(peerName);
			if (!clean.empty())
				return clean + "'s PC can't keep up. Expect slowdowns.";
		}
		return "The other player's PC can't keep up. Expect slowdowns.";
	}

	static std::string FormatSlowNoticeLogLine(const EmittedNotice& notice)
	{
		const double safeFps = (std::isfinite(notice.fps) && notice.fps >= 0.0 && notice.fps <= 999.9)
			? notice.fps
			: 0.0;
		char buf[256]{};
		std::snprintf(buf, sizeof(buf), "notice: %s (%.1f frames a second)", notice.text.c_str(), safeFps);
		return std::string(buf);
	}

	void Reset() noexcept
	{
		m_lastSampledFrame = -1;
		m_localCheckFrame = -1;
		m_localCheckOwnLate = 0u;
		m_localCheckUs = 0u;
		m_localSlowChecks = 0;
		m_localSlowFps = 0.0;
		m_localSlowShown = false;
		for (auto& p : m_peers)
			p = PeerTracker{};
		m_activeOsd.clear();
	}

	void PruneExpiredOsd(uint64_t nowUs)
	{
		m_activeOsd.erase(
			std::remove_if(m_activeOsd.begin(), m_activeOsd.end(),
				[nowUs](const ActiveOsdNotice& n) noexcept { return nowUs >= n.expiresAtUs; }),
			m_activeOsd.end());
	}

	// Evaluates local and per-slot remote slow-PC state on displayed simulation frames.
	// Returns 0..N newly triggered notices (at most once per match per machine).
	std::vector<EmittedNotice> Update(const FrameInput& in)
	{
		std::vector<EmittedNotice> emitted;
		PruneExpiredOsd(in.nowUs);

		if (in.simFrame <= kHardSyncUntilFrames)
			return emitted;

		const int numPlayers = std::clamp(in.numPlayers, 0, kMaxSlots);

		// 1. Local slow-PC check (1:1 BrawlOnline UpdateSlowNotice):
		//    every 300 displayed frames after frame 120, check non-rollback own_late > 50%
		//    AND wall FPS < 58.0 for 2 consecutive windows (~10 s).
		if (m_localCheckFrame < 0)
		{
			m_localCheckFrame = in.simFrame;
			m_localCheckOwnLate = in.ownLateFrames;
			m_localCheckUs = in.nowUs;
		}
		else if (in.simFrame >= m_localCheckFrame + kSlowCheckFrames)
		{
			const double frames = static_cast<double>(in.simFrame - m_localCheckFrame);
			const double late = (in.ownLateFrames >= m_localCheckOwnLate)
				? static_cast<double>(in.ownLateFrames - m_localCheckOwnLate)
				: 0.0;
			const double dtSec = (in.nowUs > m_localCheckUs)
				? static_cast<double>(in.nowUs - m_localCheckUs) / 1e6
				: 0.0;
			const double fps = (dtSec > 0.0 && std::isfinite(dtSec)) ? (frames / dtSec) : 0.0;

			m_localCheckFrame = in.simFrame;
			m_localCheckOwnLate = in.ownLateFrames;
			m_localCheckUs = in.nowUs;

			const bool windowSlow = (late * 2.0 > frames) && (fps > 0.0) && (fps < kSlowFpsThreshold);
			m_localSlowChecks = windowSlow ? (m_localSlowChecks + 1) : 0;
			m_localSlowFps = (m_localSlowChecks >= kSlowChecksRequired) ? fps : 0.0;

			if (m_localSlowFps > 0.0 && !m_localSlowShown)
			{
				m_localSlowShown = true;
				EmittedNotice n{};
				n.isSelf = true;
				n.slot = in.localSlot;
				n.fps = m_localSlowFps;
				n.text = FormatSlowNoticeText(/*isSelf=*/true, {}, in.rankedBlindActive);
				PushOsd(n, in.nowUs);
				emitted.push_back(std::move(n));
			}
		}

		// 2. Per-slot remote slow-PC check (2P/3P/4P independent per peer slot).
		//    Samples once per newly displayed frame (ignoring duplicate ticks / rollbacks)
		//    and applies the same 2x300f debounce to wiiunet's 250ms wire behind+fps_hint
		//    (and legacy 0.3.19 inferred_behind fallback gated on !localBehind).
		const bool isNewFrame = (in.simFrame > m_lastSampledFrame);
		if (isNewFrame)
			m_lastSampledFrame = in.simFrame;

		for (int s = 0; s < numPlayers; ++s)
		{
			if (s == in.localSlot)
				continue;
			const PeerSample& ps = in.peers[static_cast<size_t>(s)];
			PeerTracker& pt = m_peers[static_cast<size_t>(s)];
			if (!ps.connected)
				continue;

			if (pt.windowStartFrame < 0)
			{
				pt.windowStartFrame = in.simFrame;
			}

			if (isNewFrame)
			{
				++pt.windowSamples;
				const double obsFps = (std::isfinite(ps.observedFps) && ps.observedFps > 0.0)
					? ps.observedFps
					: 0.0;
				const double hintFps = DecodeFpsHint(ps.fpsHint);

				// Explicit 0.3.20+ wire report: peer confirmed its own non-rollback own_late > 50%
				// and < 58.0 FPS (fpsHint > 0, or observedFps < 58.0 if hint was omitted).
				const bool explicitSlow = ps.behindKnown && ps.behind &&
					(hintFps > 0.0 || (obsFps > 0.0 && obsFps < kSlowFpsThreshold));

				// Legacy 0.3.19 peer fallback: strictly requires healthy local PC so our own
				// slow CPU/GPU never blames an innocent remote peer.
				const bool inferredSlow = !explicitSlow && !in.localBehind && !m_localSlowShown &&
					ps.inferredBehind && obsFps > 0.0 && obsFps < kSlowFpsThreshold;

				if (explicitSlow)
				{
					++pt.explicitSlowSamples;
					const double sampleFps = (hintFps > 0.0) ? hintFps : obsFps;
					if (sampleFps > 0.0)
					{
						pt.fpsSum += sampleFps;
						++pt.fpsCount;
					}
				}
				else if (inferredSlow)
				{
					++pt.inferredSlowSamples;
					pt.fpsSum += obsFps;
					++pt.fpsCount;
				}
			}

			if (in.simFrame >= pt.windowStartFrame + kSlowCheckFrames)
			{
				const bool explicitWindowSlow =
					(pt.windowSamples > 0u) && (pt.explicitSlowSamples * 2u > pt.windowSamples);
				const bool inferredWindowSlow =
					(pt.windowSamples > 0u) && !in.localBehind && !m_localSlowShown &&
					(pt.inferredSlowSamples * 2u > pt.windowSamples);

				if (explicitWindowSlow || inferredWindowSlow)
				{
					++pt.slowChecks;
					pt.slowFps = (pt.fpsCount > 0u)
						? (pt.fpsSum / static_cast<double>(pt.fpsCount))
						: 0.0;
				}
				else
				{
					pt.slowChecks = 0;
					pt.slowFps = 0.0;
				}

				pt.windowStartFrame = in.simFrame;
				pt.windowSamples = 0u;
				pt.explicitSlowSamples = 0u;
				pt.inferredSlowSamples = 0u;
				pt.fpsSum = 0.0;
				pt.fpsCount = 0u;
			}

			// Exact BrawlOnline guard: never emit a peer notice earlier than this machine
			// could have found one (simFrame > 120 + 300*2 = 720), blocking stale prior-match state.
			if (in.simFrame > kPeerNoticeMinFrame && pt.slowChecks >= kSlowChecksRequired && !pt.slowShown)
			{
				pt.slowShown = true;
				EmittedNotice n{};
				n.isSelf = false;
				n.slot = s;
				n.fps = pt.slowFps;
				n.text = FormatSlowNoticeText(/*isSelf=*/false, ps.name, in.rankedBlindActive);
				PushOsd(n, in.nowUs);
				emitted.push_back(std::move(n));
			}
		}

		return emitted;
	}

	const std::vector<ActiveOsdNotice>& ActiveOsdNotices() const noexcept { return m_activeOsd; }
	bool LocalSlowShown() const noexcept { return m_localSlowShown; }
	int LocalSlowChecks() const noexcept { return m_localSlowChecks; }
	double LocalSlowFps() const noexcept { return m_localSlowFps; }

	bool PeerSlowShown(int slot) const noexcept
	{
		if (slot < 0 || slot >= kMaxSlots)
			return false;
		return m_peers[static_cast<size_t>(slot)].slowShown;
	}

	int PeerSlowChecks(int slot) const noexcept
	{
		if (slot < 0 || slot >= kMaxSlots)
			return 0;
		return m_peers[static_cast<size_t>(slot)].slowChecks;
	}

private:
	struct PeerTracker
	{
		int32_t windowStartFrame = -1;
		uint32_t windowSamples = 0u;
		uint32_t explicitSlowSamples = 0u;
		uint32_t inferredSlowSamples = 0u;
		double fpsSum = 0.0;
		uint32_t fpsCount = 0u;
		int slowChecks = 0;
		double slowFps = 0.0;
		bool slowShown = false;
	};

	void PushOsd(const EmittedNotice& notice, uint64_t nowUs)
	{
		ActiveOsdNotice osd{};
		osd.text = notice.text;
		osd.createdAtUs = nowUs;
		osd.expiresAtUs = nowUs + static_cast<uint64_t>(notice.durationMs) * 1000ULL;
		osd.colorArgb = notice.colorArgb;
		m_activeOsd.push_back(std::move(osd));
	}

	int32_t m_lastSampledFrame = -1;
	int32_t m_localCheckFrame = -1;
	uint64_t m_localCheckOwnLate = 0u;
	uint64_t m_localCheckUs = 0u;
	int m_localSlowChecks = 0;
	double m_localSlowFps = 0.0;
	bool m_localSlowShown = false;
	std::array<PeerTracker, kMaxSlots> m_peers{};
	std::vector<ActiveOsdNotice> m_activeOsd;
};

} // namespace ForGloryOnline
