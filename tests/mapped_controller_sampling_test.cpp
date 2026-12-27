// Regression test for live mapped controller polling during rollback matches
// when guest VPADRead/KPADRead are suppressed and Input Settings is closed (#175).

#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/OS/libs/nsyshid/MappedControllerToGc.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "WindowSystem.h"
#include "input/api/Controller.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

// Minimal host stubs required by Controller.cpp / VPADController.cpp in this headless test binary.
namespace WindowSystem
{
	void CaptureInput(const ControllerState&, const ControllerState&) {}
	void GetWindowPhysSize(int& w, int& h) { w = 1280; h = 720; }
	void GetPadWindowPhysSize(int& w, int& h) { w = 854; h = 480; }
}

namespace CafeSystem
{
	bool IsTitleRunning() { return false; }
}

void LatteRenderTarget_getScreenImageArea(sint32* x, sint32* y, sint32* w, sint32* h,
                                          sint32* ax, sint32* ay, bool)
{
	if (x) *x = 0;
	if (y) *y = 0;
	if (w) *w = 1280;
	if (h) *h = 720;
	if (ax) *ax = 1280;
	if (ay) *ay = 720;
}

std::string_view& ltrim(std::string_view& s, const std::string& chars)
{
	const auto pos = s.find_first_not_of(chars);
	s = (pos == std::string_view::npos) ? std::string_view{} : s.substr(pos);
	return s;
}

#include "input/InputManager.h"
// Minimal InputManager stubs referenced by VPADController::VPADRead (never called in this test).
InputManager::InputManager() = default;
InputManager::~InputManager() = default;
glm::ivec2 InputManager::get_mouse_position(bool) const { return {0, 0}; }
std::optional<glm::ivec2> InputManager::get_left_down_mouse_info(bool*) { return std::nullopt; }
std::optional<glm::ivec2> InputManager::get_right_down_mouse_info(bool*) { return std::nullopt; }

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(x) Check((x), #x, __LINE__)

	struct RawSnapshot
	{
		std::vector<uint32> pressedButtons;
		glm::vec2 axis{};
		glm::vec2 rotation{};
		glm::vec2 trigger{};
	};

	// Concrete hardware controller stub simulating live host button/stick changes
	// (Keyboard, SDL/DualSense, XInput, Wiimote) with a poll counter.
	class LiveMockController final : public ControllerBase
	{
	public:
		LiveMockController(InputAPI::Type api, std::string_view uuid, std::string_view name, bool analog)
			: ControllerBase(uuid, name), m_api(api), m_analog(analog)
		{
			Settings s{};
			s.axis.deadzone = 0.05f;
			s.axis.range = 1.0f;
			s.rotation.deadzone = 0.05f;
			s.rotation.range = 1.0f;
			s.trigger.deadzone = 0.05f;
			s.trigger.range = 1.0f;
			set_settings(s);
		}

		std::string_view api_name() const override { return "Mock"; }
		InputAPI::Type api() const override { return m_api; }
		bool is_connected() override { return true; }
		bool has_axis() const override { return m_analog; }

		void set_live_state(RawSnapshot st)
		{
			std::scoped_lock lk(m_mock_mutex);
			m_live = std::move(st);
		}

		uint32_t raw_poll_count() const noexcept
		{
			return m_raw_polls.load(std::memory_order_acquire);
		}

		ControllerState raw_state() override
		{
			m_raw_polls.fetch_add(1u, std::memory_order_acq_rel);
			RawSnapshot snap{};
			{
				std::scoped_lock lk(m_mock_mutex);
				snap = m_live;
			}
			ControllerState out{};
			for (uint32 b : snap.pressedButtons)
				out.buttons.SetButtonState(b, true);
			out.axis = snap.axis;
			out.rotation = snap.rotation;
			out.trigger = snap.trigger;
			return out;
		}

	private:
		InputAPI::Type m_api;
		bool m_analog;
		mutable std::mutex m_mock_mutex;
		RawSnapshot m_live{};
		std::atomic<uint32_t> m_raw_polls{0u};
	};

	// Verify rollback input suppression preconditions match in-match GC crossplay state.
	void TestRollbackSuppressionPreconditions()
	{
		CHECK(Rollback::ShouldSuppressLiveKpadInRollback(
			/*isSessionRunning=*/true,
			/*isNetConnected=*/true,
			/*isGameplayRollbackEligible=*/true,
			/*isGcMode=*/true,
			/*isVirtualRollbackPro=*/false,
			/*hasRollbackInput=*/false));
		CHECK(Rollback::ShouldPreferMappedOverPhysicalGc(
			/*allowMappedFallback=*/true,
			/*isNetOrGameplayRollback=*/true,
			Rollback::kLocalPadSourceVpad));
		CHECK(Rollback::ShouldPreferMappedOverPhysicalGc(
			/*allowMappedFallback=*/true,
			/*isNetOrGameplayRollback=*/true,
			Rollback::kLocalPadSourceKpad));
	}

	// 1. Keyboard mapped onto Wii U GamePad (VPAD) - Input Settings CLOSED, VPADRead NEVER called.
	void TestKeyboardOnVpadLivePolling()
	{
		auto kb = std::make_shared<LiveMockController>(InputAPI::Keyboard, "keyboard", "Keyboard", false);
		VPADController vpad(0);
		vpad.add_controller(kb);
		vpad.set_mapping(VPADController::kButtonId_A, kb, 10);
		vpad.set_mapping(VPADController::kButtonId_B, kb, 11);
		vpad.set_mapping(VPADController::kButtonId_R, kb, 12);
		vpad.set_mapping(VPADController::kButtonId_StickL_Right, kb, 20);
		vpad.set_mapping(VPADController::kButtonId_StickL_Up, kb, 21);

		// Frame 0: neutral
		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & (GameCube::BTN_A | GameCube::BTN_B | GameCube::BTN_R)) == 0u);
		CHECK(pad.stickX == 128u && pad.stickY == 128u);

		// Frame 1: user presses A + R + Right + Up on Keyboard (Input Settings CLOSED!)
		RawSnapshot live{};
		live.pressedButtons = {10u, 12u, 20u, 21u};
		kb->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
		CHECK((pad.buttons & GameCube::BTN_R) != 0u);
		CHECK(pad.triggerR == Rollback::ToDigitalMappedTriggerByte(true));
		CHECK(pad.stickX > 150u);
		CHECK(pad.stickY > 150u);

		// Frame 2: user releases everything -> must return to neutral immediately
		kb->set_live_state(RawSnapshot{});
		CHECK(nsyshid::SampleMappedEmulatedController(
			vpad, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & (GameCube::BTN_A | GameCube::BTN_R)) == 0u);
		CHECK(pad.triggerR == 0u);
		CHECK(pad.stickX == 128u && pad.stickY == 128u);
	}

	// 2. SDL/DualSense/XInput analog controller mapped onto Wii U Pro Controller (KPAD suppressed!).
	void TestProControllerAnalogLivePolling()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "dualsense-0", "DualSense", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton1);
		pro.set_mapping(ProController::kButtonId_X, dev, kButton3);
		pro.set_mapping(ProController::kButtonId_ZL, dev, kTriggerXP);
		pro.set_mapping(ProController::kButtonId_ZR, dev, kTriggerYP);
		pro.set_mapping(ProController::kButtonId_StickL_Left, dev, kAxisXN);
		pro.set_mapping(ProController::kButtonId_StickL_Right, dev, kAxisXP);
		pro.set_mapping(ProController::kButtonId_StickL_Up, dev, kAxisYN);
		pro.set_mapping(ProController::kButtonId_StickL_Down, dev, kAxisYP);
		pro.set_mapping(ProController::kButtonId_StickR_Left, dev, kRotationXN);
		pro.set_mapping(ProController::kButtonId_StickR_Right, dev, kRotationXP);
		pro.set_mapping(ProController::kButtonId_StickR_Up, dev, kRotationYN);
		pro.set_mapping(ProController::kButtonId_StickR_Down, dev, kRotationYP);

		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(pad.buttons == 0u && pad.stickX == 128u && pad.cStickX == 128u);

		// Press A, X, full left stick left, right stick up, and ZL trigger
		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton1), static_cast<uint32>(kButton3)};
		live.axis.x = -0.85f;
		live.axis.y = 0.0f;
		live.rotation.x = 0.0f;
		live.rotation.y = -0.90f; // kRotationYN maps to StickR_Up
		live.trigger.x = 0.90f;   // kTriggerXP maps to ZL -> GC Z (default routing)
		dev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
		CHECK((pad.buttons & GameCube::BTN_X) != 0u);
		CHECK((pad.buttons & GameCube::BTN_Z) != 0u);
		CHECK(pad.stickX < 90u);
		CHECK(pad.cStickY > 160u);
	}

	// 3. Classic Controller & Wii U GamePad analog live polling (XInput-style).
	void TestClassicAndVpadAnalogLivePolling()
	{
		auto xdev = std::make_shared<LiveMockController>(InputAPI::XInput, "xinput-0", "XInput Pad", true);
		ClassicController cl(0);
		cl.add_controller(xdev);
		cl.set_mapping(ClassicController::kButtonId_B, xdev, kButton12);
		cl.set_mapping(ClassicController::kButtonId_Y, xdev, kButton14);
		cl.set_mapping(ClassicController::kButtonId_StickL_Right, xdev, kAxisXP);
		cl.set_mapping(ClassicController::kButtonId_StickL_Left, xdev, kAxisXN);

		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			cl, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(pad.buttons == 0u);

		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton12), static_cast<uint32>(kButton14)};
		live.axis.x = 0.80f;
		xdev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			cl, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_B) != 0u);
		CHECK((pad.buttons & GameCube::BTN_Y) != 0u);
		CHECK(pad.stickX > 160u);
	}

	// 4. Wii Remote (Sideways AND Nunchuk/Freestyle) live polling with Input Settings CLOSED.
	void TestWiimoteAndNunchukLivePolling()
	{
		// Sideways Wii Remote
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::Keyboard, "wii-side", "Wiimote", false);
			WiimoteController wii(0);
			wii.set_device_type(kWAPDevCore);
			wii.add_controller(dev);
			wii.set_mapping(WiimoteController::kButtonId_2, dev, 1);    // GC A
			wii.set_mapping(WiimoteController::kButtonId_Down, dev, 2); // Sideways Right

			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_A) == 0u && pad.stickX == 128u);

			RawSnapshot live{};
			live.pressedButtons = {1u, 2u};
			dev->set_live_state(live);

			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_A) != 0u);
			CHECK(pad.stickX > 170u);
		}

		// Wii Remote + Nunchuk (Freestyle)
		{
			auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "wii-nun", "Nunchuk", true);
			WiimoteController wii(0);
			wii.set_device_type(kWAPDevFreestyle);
			wii.add_controller(dev);
			wii.set_mapping(WiimoteController::kButtonId_A, dev, kButton0);
			wii.set_mapping(WiimoteController::kButtonId_Nunchuck_Z, dev, kButton1);
			wii.set_mapping(WiimoteController::kButtonId_Nunchuck_Right, dev, kAxisXP);

			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_Z) == 0u && pad.stickX == 128u);

			// A + Z chord -> Grab (BTN_Z), stick right
			RawSnapshot live{};
			live.pressedButtons = {static_cast<uint32>(kButton0), static_cast<uint32>(kButton1)};
			live.axis.x = 0.90f;
			dev->set_live_state(live);

			CHECK(nsyshid::SampleMappedEmulatedController(
				wii, false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			CHECK((pad.buttons & GameCube::BTN_Z) != 0u);
			CHECK(pad.stickX > 170u);
		}
	}

	// 5. InputConfigWindowHasFocus guard: when Input Settings IS open, SampleMappedEmulatedController
	// must NOT call controllers_update_states() itself (InputPanel timer owns polling), while still
	// reading the latest cached state without racing.
	void TestInputConfigWindowFocusSkipsDoublePoll()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "focus-test", "FocusPad", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton0);

		// First sample with Input Settings CLOSED calibrates + polls.
		GameCube::PadStatus pad{};
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		const uint32_t pollsAfterClosed = dev->raw_poll_count();
		CHECK(pollsAfterClosed >= 1u);

		// Now open Input Settings: SampleMappedEmulatedController must NOT increment raw_poll_count.
		RawSnapshot live{};
		live.pressedButtons = {static_cast<uint32>(kButton0)};
		dev->set_live_state(live);

		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/true, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK(dev->raw_poll_count() == pollsAfterClosed);

		// Simulate InputPanel 25ms timer calling update_state() -> now pad sees A.
		dev->update_state();
		CHECK(nsyshid::SampleMappedEmulatedController(
			pro, /*inputConfigWindowHasFocus=*/true, Rollback::MappedShoulderRouting{}, false, 0u, pad));
		CHECK((pad.buttons & GameCube::BTN_A) != 0u);
	}

	// 6. Concurrent stress test: CPU rollback thread sampling while UI/HID thread calls update_state().
	void TestConcurrentUpdateAndSampleSafety()
	{
		auto dev = std::make_shared<LiveMockController>(InputAPI::SDLController, "mt-pad", "MTPad", true);
		ProController pro(0);
		pro.add_controller(dev);
		pro.set_mapping(ProController::kButtonId_A, dev, kButton0);
		pro.set_mapping(ProController::kButtonId_StickL_Right, dev, kAxisXP);
		pro.set_mapping(ProController::kButtonId_StickL_Left, dev, kAxisXN);
		dev->calibrate();

		std::atomic<bool> stop{false};
		std::thread writer([&]() {
			for (int i = 0; i < 4000; ++i)
			{
				RawSnapshot st{};
				if ((i & 1) != 0)
				{
					st.pressedButtons = {static_cast<uint32>(kButton0)};
					st.axis.x = 0.85f;
				}
				else
				{
					st.axis.x = -0.85f;
				}
				dev->set_live_state(st);
				dev->update_state();
			}
			stop.store(true, std::memory_order_release);
		});

		uint32_t sawA = 0u;
		uint32_t sawRight = 0u;
		uint32_t sawLeft = 0u;
		while (!stop.load(std::memory_order_acquire))
		{
			GameCube::PadStatus pad{};
			CHECK(nsyshid::SampleMappedEmulatedController(
				pro, /*inputConfigWindowHasFocus=*/false, Rollback::MappedShoulderRouting{}, false, 0u, pad));
			if ((pad.buttons & GameCube::BTN_A) != 0u) ++sawA;
			if (pad.stickX > 150u) ++sawRight;
			if (pad.stickX < 100u) ++sawLeft;
		}
		writer.join();
		CHECK(sawA > 0u);
		CHECK(sawRight > 0u);
		CHECK(sawLeft > 0u);
	}

	// 7. Bug #201: VPAD -> GC HPAD shoulder projection (ZL/L never mirrored) & 4-bit packing
	void TestVpadShoulderRoutingNoZlLMirror()
	{
		// Default retail Smash 4 Pro/GamePad parity: L -> BTN_L, R -> BTN_R, ZL -> BTN_Z, ZR -> BTN_Z
		const Rollback::MappedShoulderRouting def{};
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0020u, def) == GameCube::BTN_L); // L
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0010u, def) == GameCube::BTN_R); // R
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0080u, def) == GameCube::BTN_Z); // ZL != L!
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0040u, def) == GameCube::BTN_Z); // ZR
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0004u, def) == GameCube::BTN_Z); // Minus

		// Reverse mapping round-trip keeps L, R, and ZR distinct (no R/ZR swap)
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_L) == 0x0020u);
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_R) == 0x0010u);
		CHECK(Rollback::MapGcButtonsToVpadDefault(GameCube::BTN_Z) == 0x0040u);

		// Custom 4-shoulder routing (including 4th distinct shoulder routed to a face/D-pad button)
		Rollback::MappedShoulderRouting fourWay{};
		fourWay.gcBitForL = GameCube::BTN_X;
		fourWay.gcBitForR = GameCube::BTN_R;
		fourWay.gcBitForZL = GameCube::BTN_L;
		fourWay.gcBitForZR = GameCube::BTN_Z;
		const uint16_t packed = Rollback::PackMappedShoulderRouting(fourWay);
		CHECK(Rollback::UnpackMappedShoulderRouting(packed) == fourWay);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0020u, fourWay) == GameCube::BTN_X);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0080u, fourWay) == GameCube::BTN_L);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0010u, fourWay) == GameCube::BTN_R);
		CHECK(Rollback::MapVpadButtonsToGcWithRouting(0x0040u, fourWay) == GameCube::BTN_Z);
	}

	// 8. Ranked Bo3 / Rematch / Room NameTag settle window preserves custom controls across CSS init resets
	void TestCssNameTagSettleWindowPreservesControls()
	{
		using namespace ForGloryOnline::Hygiene;
		std::array<uint8_t, 60> customKc{};
		customKc[0x00u] = 0x02u; // L = Jump
		customKc[0x0Bu] = 0x00u; // Tap Jump OFF
		std::array<uint8_t, 60> altKc{};
		altKc[0x00u] = 0x04u; // L = Grab

		auto lookup = [&](uint8_t prefIdx, const std::string& expName,
		                  uint8_t& outIdx, std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
			if (prefIdx == 3u || expName == "TOPE")
			{
				outIdx = 3u;
				outKc = customKc;
				outName = "TOPE";
				return true;
			}
			if (prefIdx == 7u)
			{
				outIdx = 7u;
				outKc = altKc;
				outName = "ALT";
				return true;
			}
			return false;
		};

		RememberedNameTagState rem{};
		rem.idx = 3u;
		rem.hasKeyConfig = true;
		rem.keyConfig = customKc;
		rem.nameTag = "TOPE";
		rem.restoredThisCssVisit = false;

		// Frame 2: restored into guest RAM, but restoredThisCssVisit stays false until settleFrame (22).
		// ShouldCommitCssNameTagSync MUST return true on pre-settle restores so g_cssMsbtRefreshPending
		// and shared state update immediately on frame 2 without waiting for frame 22.
		uint8_t liveIdx = kNoNameTagIdx;
		const bool restoredF2 = SyncCssNameTagFrame(liveIdx, 2u, rem, false, lookup, kCssNameTagSettleFrame);
		CHECK(restoredF2);
		CHECK(liveIdx == 3u);
		CHECK(!rem.restoredThisCssVisit);
		CHECK(rem.hasKeyConfig && rem.keyConfig == customKc);
		CHECK(ShouldCommitCssNameTagSync(true, false, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));
		CHECK(!ShouldCommitCssNameTagSync(false, false, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));
		CHECK(!ShouldCommitCssNameTagSync(true, true, rem.restoredThisCssVisit, restoredF2, liveIdx, rem.idx));

		// Frame 6 (pre-settle): player deliberately switches to another valid tag (< 120, slot 7 "ALT").
		// SyncCssNameTagFrame adopts slot 7 without flipping restoredThisCssVisit, and
		// ShouldCommitCssNameTagSync MUST commit immediately so a subsequent tryJoinAllPads 120 reset
		// on frame 10 restores the newly chosen slot 7 ("ALT") instead of reverting to old slot 3 ("TOPE").
		{
			RememberedNameTagState remPreSwitch = rem;
			uint8_t switchIdx = 7u;
			const bool rSwitch = SyncCssNameTagFrame(switchIdx, 6u, remPreSwitch, false, lookup, kCssNameTagSettleFrame);
			CHECK(!rSwitch);
			CHECK(!remPreSwitch.restoredThisCssVisit);
			CHECK(remPreSwitch.idx == 7u && remPreSwitch.keyConfig == altKc && remPreSwitch.nameTag == "ALT");
			CHECK(ShouldCommitCssNameTagSync(true, false, remPreSwitch.restoredThisCssVisit, rSwitch, switchIdx, remPreSwitch.idx));
			// Pre-settle unbacked "No Name" (120) with no restore MUST NOT commit (blocks premature clear).
			CHECK(!ShouldCommitCssNameTagSync(true, false, false, false, kNoNameTagIdx, kNoNameTagIdx));
			// Subsequent pre-settle tryJoinAllPads reset to 120 restores newly adopted slot 7!
			uint8_t resetIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(resetIdx, 10u, remPreSwitch, false, lookup, kCssNameTagSettleFrame));
			CHECK(resetIdx == 7u && remPreSwitch.nameTag == "ALT");
		}

		// Frames 5, 10, 21: retail CSS tryJoinAllPads resets appState+0xB58+1 -> 120; MUST re-restore, NOT wipe!
		for (uint32_t f : { 5u, 10u, 21u })
		{
			liveIdx = kNoNameTagIdx;
			CHECK(SyncCssNameTagFrame(liveIdx, f, rem, false, lookup, kCssNameTagSettleFrame));
			CHECK(liveIdx == 3u);
			CHECK(!rem.restoredThisCssVisit);
			CHECK(rem.idx == 3u && rem.hasKeyConfig && rem.nameTag == "TOPE");
		}

		// Frame 22: CSS settles -> final restore sets restoredThisCssVisit = true.
		liveIdx = kNoNameTagIdx;
		CHECK(SyncCssNameTagFrame(liveIdx, kCssNameTagSettleFrame, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(liveIdx == 3u);
		CHECK(rem.restoredThisCssVisit);

		// Frame 23: explicit user pick of another valid tag (< 120) updates immediately.
		liveIdx = 7u;
		CHECK(!SyncCssNameTagFrame(liveIdx, 23u, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(rem.idx == 7u && rem.hasKeyConfig && rem.keyConfig == altKc && rem.nameTag == "ALT");

		// Frame 24: explicit user selection of "No Name" (120) post-settle cleanly clears remembered state.
		liveIdx = kNoNameTagIdx;
		CHECK(!SyncCssNameTagFrame(liveIdx, 24u, rem, false, lookup, kCssNameTagSettleFrame));
		CHECK(rem.idx == kNoNameTagIdx && !rem.hasKeyConfig && rem.nameTag.empty());
	}

	// 9. Custom Mii rematch preservation (BRAWLER1232 -> BRAWLER1232, never default BRAWLER1111)
	void TestCustomMiiRematchEntry92Restoration()
	{
		using namespace ForGloryOnline::Hygiene;
		// Synthetic SaveData buffer covering Mii table [0x26FC20 .. 0x26FC20 + 99 * 0x298]
		constexpr size_t kTableOff = 0x26FC20u;
		constexpr size_t kStride = 0x298u;
		std::vector<uint8_t> sys(kTableOff + 16u * kStride, 0u);

		auto seedMii = [&](uint32_t slot, uint16_t cls, uint16_t hat, uint16_t outfit, uint8_t favCol,
		                   std::array<uint16_t, 4> sp, const char* asciiName) {
			uint8_t* e = sys.data() + kTableOff + static_cast<size_t>(slot) * kStride;
			e[0x0B0u] = 0x01u; // active flag
			// FFLStoreData +0x18 (u16 LE): bits 10..13 = favColor
			const uint16_t info = static_cast<uint16_t>((favCol & 0x0Fu) << 10u);
			e[0x18u] = static_cast<uint8_t>(info & 0xFFu);
			e[0x19u] = static_cast<uint8_t>((info >> 8u) & 0xFFu);
			e[0x082u] = static_cast<uint8_t>((cls >> 8u) & 0xFFu);
			e[0x083u] = static_cast<uint8_t>(cls & 0xFFu);
			e[0x084u] = static_cast<uint8_t>((hat >> 8u) & 0xFFu);
			e[0x085u] = static_cast<uint8_t>(hat & 0xFFu);
			e[0x086u] = static_cast<uint8_t>((outfit >> 8u) & 0xFFu);
			e[0x087u] = static_cast<uint8_t>(outfit & 0xFFu);
			for (size_t i = 0u; i < 4u; ++i)
			{
				e[0x092u + i * 2u] = static_cast<uint8_t>((sp[i] >> 8u) & 0xFFu);
				e[0x093u + i * 2u] = static_cast<uint8_t>(sp[i] & 0xFFu);
			}
			for (size_t i = 0u; i < 10u && asciiName[i] != '\0'; ++i)
			{
				e[0x06Cu + i * 2u] = 0u;
				e[0x06Du + i * 2u] = static_cast<uint8_t>(asciiName[i]);
			}
		};

		// Slot 0 = default Brawler 1111; Slot 7 = custom BRAWLER1232 (specials 0,1,2,1); Slot 12 = Swordfighter
		seedMii(0u, 0u, 0u, 0u, 0u, { 0u, 0u, 0u, 0u }, "BRAWLER");
		seedMii(7u, 0u, 42u, 17u, 5u, { 0u, 1u, 2u, 1u }, "BRAWL1232");
		seedMii(12u, 1u, 9u, 22u, 3u, { 2u, 0u, 1u, 2u }, "SWORD3123");

		auto classCheck = [&](uint32_t s, uint8_t cls) noexcept {
			return IsSystemDataMiiEntryMatchingClass(sys.data(), sys.size(), s, cls);
		};

		// Post-match CSS return: remembered custom slot 7 MUST beat stale default slot 0 in LocalCssBlock!
		CHECK(ResolvePostMatchCssMiiSaveSlot(1u, /*rem=*/7u, /*live=*/0u, classCheck) == 7u);
		// Cross-class mismatch (remembered Brawler slot 7 when fighter is Swordfighter=2): picks live Swordfighter slot 12!
		CHECK(ResolvePostMatchCssMiiSaveSlot(2u, /*rem=*/7u, /*live=*/12u, classCheck) == 12u);
		// Non-Mii fighter returns kInvalidMiiSaveSlot.
		CHECK(ResolvePostMatchCssMiiSaveSlot(4u, 7u, 0u, classCheck) == kInvalidMiiSaveSlot);

		// Extract and apply all retail 0x0290A66C fields into entry92 (PrepareSlotEntry92 / LocalCssBlock+0x18).
		CssMiiSelectionFields fields{};
		CHECK(ExtractCssMiiSelectionFieldsFromSystemData(sys.data(), sys.size(), 1u, /*cssSlot=*/1u, 7u, fields));
		uint8_t entry92[92]{};
		ApplyCssMiiSelectionFieldsToEntry92(entry92, fields);
		CHECK(entry92[0x0Cu] == 0u && entry92[0x0Du] == 1u && entry92[0x0Eu] == 2u && entry92[0x0Fu] == 1u); // 1232!
		CHECK(((static_cast<uint16_t>(entry92[0x1Au]) << 8u) | entry92[0x1Bu]) == 17u); // outfit_id
		CHECK(((static_cast<uint16_t>(entry92[0x1Cu]) << 8u) | entry92[0x1Du]) == 42u); // hat_id
		CHECK(entry92[0x1Eu] == 5u); // fav_color
		CHECK(entry92[0x21u] == 'B' && entry92[0x2Bu] == '1' && entry92[0x2Du] == '2' && entry92[0x2Fu] == '3' && entry92[0x31u] == '2');
		CHECK(entry92[0x3Fu] == 1u); // playerSlotId = 1
		CHECK(entry92[0x43u] == 7u); // miiSaveSlot = 7

		// Observed CSS poll guard: transient 0xFFFFFFFF / default 0 before settle (or START auto-drop cssF=0) preserves slot 7.
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, kInvalidMiiSaveSlot, 1u, 7u, 0u) == 7u);
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, 0u, 1u, 7u, 5u) == 7u);
		// Deliberate post-settle switch to default Mii (slot 0) or non-Mii updates cleanly.
		CHECK(ResolveObservedCssRememberedMiiSlot(1u, 0u, 1u, 7u, kCssNameTagSettleFrame) == 0u);
		CHECK(ResolveObservedCssRememberedMiiSlot(4u, kInvalidMiiSaveSlot, 1u, 7u, 5u) == kInvalidMiiSaveSlot);
	}

	// 10. Offline 8P & Online 5-8P Physical GameCube Adapter #2 policy
	void TestOfflineAndOnlineEightPortAdapter2Policy()
	{
		// Offline local 8P Smash: Adapter #2 activates whenever emulationEnabled && physicalAdapter1Connected!
		CHECK(Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, true, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, false, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, false, true, false));

		// Online CSS / Stage Strike / Online Modals / Practice waiting room (!rollbackTopologyActive,
		// blockSecondaryAdapter == true): physical Adapter #2 MUST be blocked so ports 4..7 never leak!
		CHECK(!Rollback::EvaluateHpadAdapter1Active(false, 0u, 0u, true, true, true));

		// Online 2P-4P rollback: physical Adapter #2 MUST stay disabled (zero leak into 2P-4P matches!).
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0x0Fu, 0x0Fu, true, true, false));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0x0Fu, 0x0Fu, true, true, true));

		// Online 5P-8P rollback: Adapter #2 activates strictly from rollback GC slots 4..7 even if
		// blockSecondaryAdapter is set!
		CHECK(Rollback::EvaluateHpadAdapter1Active(true, 0x3Fu, 0x3Fu, true, false, true));
		CHECK(Rollback::EvaluateHpadAdapter1Active(true, 0xFFu, 0xFFu, true, true, true));
		CHECK(!Rollback::EvaluateHpadAdapter1Active(true, 0xFFu, 0x0Fu, true, true, false)); // slots 4..7 non-GC

		// Pre-Frame-0 rollback GC port isolation for Adapter 0 (0..3) and Adapter 1 (4..7)
		std::array<GameCube::PadStatus, GameCube::kNumPorts> a0{};
		std::array<GameCube::PadStatus, GameCube::kNumPorts> a1{};
		// Offline local Smash: returns false (live physical adapters 0 & 1 both sample freely!)
		CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, false, false, 0u, 0u, a0, false));
		CHECK(!Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, false, false, 0u, 0u, a1, false));

		// Online 6P match (slots 0..5 GC = 0x3F): Adapter 0 ports 0..3 neutral, Adapter 1 ports 0..1 neutral, 2..3 disconnected!
		CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(0u, false, true, true, 0x3Fu, 0x3Fu, a0, true));
		CHECK(Rollback::FillPreFrameZeroRollbackAdapterGcPorts(1u, false, true, true, 0x3Fu, 0x3Fu, a1, true));
		CHECK(a0[0].IsConnected() && a0[1].IsConnected() && a0[2].IsConnected() && a0[3].IsConnected());
		CHECK(a1[0].IsConnected() && a1[1].IsConnected() && !a1[2].IsConnected() && !a1[3].IsConnected());
	}
} // namespace

int main()
{
	TestRollbackSuppressionPreconditions();
	TestKeyboardOnVpadLivePolling();
	TestProControllerAnalogLivePolling();
	TestClassicAndVpadAnalogLivePolling();
	TestWiimoteAndNunchukLivePolling();
	TestInputConfigWindowFocusSkipsDoublePoll();
	TestConcurrentUpdateAndSampleSafety();
	TestVpadShoulderRoutingNoZlLMirror();
	TestCssNameTagSettleWindowPreservesControls();
	TestCustomMiiRematchEntry92Restoration();
	TestOfflineAndOnlineEightPortAdapter2Policy();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuMappedControllerSamplingTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuMappedControllerSamplingTest PASSED (all mapped controller live-polling suites)\n");
	return 0;
}
