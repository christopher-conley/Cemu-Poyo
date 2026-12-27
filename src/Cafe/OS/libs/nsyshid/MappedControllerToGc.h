#pragma once

#include "Cafe/Rollback/RollbackInputPolicy.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#endif
#include "input/api/GameCube/GCPadStatus.h"
#include "input/emulated/ClassicController.h"
#include "input/emulated/EmulatedController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nsyshid
{
	inline void MapNormalizedStickToGcBytes(float vx, float vy, int effMax, int maxRadius, int deadzone,
	                                        uint8_t& outX, uint8_t& outY) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		wiiunet::smash4::map_normalized_stick_to_gc_bytes(vx, vy, effMax, maxRadius, deadzone, outX, outY);
#else
		const float fx = std::isfinite(vx) ? std::clamp(vx, -1.0f, 1.0f) : 0.0f;
		const float fy = std::isfinite(vy) ? std::clamp(vy, -1.0f, 1.0f) : 0.0f;
		int ix = static_cast<int>(std::lround(fx * static_cast<float>(effMax)));
		int iy = static_cast<int>(std::lround(fy * static_cast<float>(effMax)));
		if (std::fabs(fx) >= 0.995f && iy == 0)
			ix = (fx > 0.0f) ? maxRadius : -maxRadius;
		else if (std::fabs(fy) >= 0.995f && ix == 0)
			iy = (fy > 0.0f) ? maxRadius : -maxRadius;
		int8_t sx = static_cast<int8_t>(std::clamp(ix, -maxRadius, maxRadius));
		int8_t sy = static_cast<int8_t>(std::clamp(iy, -maxRadius, maxRadius));
		const int r2 = static_cast<int>(sx) * static_cast<int>(sx) + static_cast<int>(sy) * static_cast<int>(sy);
		if (maxRadius * maxRadius < r2)
		{
			const int len = static_cast<int>(std::sqrt(static_cast<float>(r2)));
			if (len > 0)
			{
				sx = static_cast<int8_t>(std::clamp((static_cast<int>(sx) * maxRadius) / len, -maxRadius, maxRadius));
				sy = static_cast<int8_t>(std::clamp((static_cast<int>(sy) * maxRadius) / len, -maxRadius, maxRadius));
			}
		}
		auto unclampAxis = [deadzone](int8_t v) noexcept -> uint8_t {
			if (v == 0) return 128u;
			const int raw = (v > 0) ? (128 + static_cast<int>(v) + deadzone) : (128 + static_cast<int>(v) - deadzone);
			return static_cast<uint8_t>(std::clamp(raw, 0, 255));
		};
		outX = unclampAxis(sx);
		outY = unclampAxis(sy);
#endif
	}

	inline void FinalizeMappedGcPad(GameCube::PadStatus& pad, uint16_t btns,
	                                float lx, float ly, float rx, float ry,
	                                bool gcTriggerFixEffective, uint8_t gcTriggerFixThreshold) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		constexpr int kEffStickMax = wiiunet::smash4::kSmash4EffectiveStickMax;
		constexpr int kMaxStickRad = wiiunet::smash4::kStickMax;
		constexpr int kStickDz = wiiunet::smash4::kStickDeadzone;
		constexpr int kEffSubMax = wiiunet::smash4::kSmash4EffectiveSubstickMax;
		constexpr int kMaxSubRad = wiiunet::smash4::kSubstickMax;
		constexpr int kSubDz = wiiunet::smash4::kSubstickDeadzone;
#else
		constexpr int kEffStickMax = 51;
		constexpr int kMaxStickRad = 56;
		constexpr int kStickDz = 15;
		constexpr int kEffSubMax = 41;
		constexpr int kMaxSubRad = 44;
		constexpr int kSubDz = 15;
		(void)gcTriggerFixEffective;
		(void)gcTriggerFixThreshold;
#endif
		pad = GameCube::PadStatus::Neutral();
		pad.buttons = btns;
		MapNormalizedStickToGcBytes(lx, ly, kEffStickMax, kMaxStickRad, kStickDz, pad.stickX, pad.stickY);
		MapNormalizedStickToGcBytes(rx, ry, kEffSubMax, kMaxSubRad, kSubDz, pad.cStickX, pad.cStickY);
		// Wii U GamePad (VPAD), ProController, Classic, and Wiimote have digital-only triggers
		// offline; gate mapped GC trigger bytes strictly on digital activation so partial
		// analog pulls on XInput/ProGCC triggers never fire ghost shields online.
		const bool lDown = (btns & GameCube::BTN_L) != 0u;
		const bool rDown = (btns & GameCube::BTN_R) != 0u;
		pad.triggerL = Rollback::ToDigitalMappedTriggerByte(lDown);
		pad.triggerR = Rollback::ToDigitalMappedTriggerByte(rDown);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (gcTriggerFixEffective)
		{
			wiiunet::smash4::Smash4Pad s4 = wiiunet::smash4::map_raw_gc_to_smash4_pad(
				pad.buttons, pad.stickX, pad.stickY, pad.cStickX, pad.cStickY,
				pad.triggerL, pad.triggerR, wiiunet::smash4::RectangleProfile::Off);
			wiiunet::smash4::apply_local_gc_trigger_fix(s4, true, gcTriggerFixThreshold);
			pad.buttons = s4.buttons;
			pad.triggerL = wiiunet::smash4::unclamp_retail_trigger(s4.tl);
			pad.triggerR = wiiunet::smash4::unclamp_retail_trigger(s4.tr);
		}
		pad.preProcessed = true;
#endif
	}

	// Samples a resolved Cemu EmulatedController (VPAD, Pro, Classic, or Wiimote/Nunchuk)
	// into a native 8-bit GameCube::PadStatus. Optionally emits the raw pre-projection
	// canonical VPAD hold bitmask (A/B/X/Y/D-pad/L/R/ZL/ZR/PLUS/MINUS) for VPAD/Pro/Classic
	// controllers so local-slot LRAS checks honor ZL+ZR+A+START regardless of shoulder remapping.
	inline bool SampleMappedEmulatedController(EmulatedController& ctrl,
	                                           bool inputConfigWindowHasFocus,
	                                           Rollback::MappedShoulderRouting routing,
	                                           bool gcTriggerFixEffective,
	                                           uint8_t gcTriggerFixThreshold,
	                                           GameCube::PadStatus& outPad,
	                                           uint32_t* outRawVpadButtons = nullptr)
	{
		// Refresh underlying host controller state (Keyboard/SDL/XInput/DirectInput/DSU/Wiimote)
		// when Input Settings is not open. During rollback matches guest VPADRead/KPADRead are
		// suppressed, so this is the sole poll site keeping m_last_state live in-match.
		if (!inputConfigWindowHasFocus)
			ctrl.controllers_update_states();

		if (outRawVpadButtons)
			*outRawVpadButtons = 0u;

		uint16_t btns = 0;

		if (ctrl.type() == EmulatedController::Type::VPAD)
		{
			auto* vpad = static_cast<VPADController*>(&ctrl);
			const bool aDown = vpad->is_mapping_down(VPADController::kButtonId_A);
			const bool bDown = vpad->is_mapping_down(VPADController::kButtonId_B);
			const bool xDown = vpad->is_mapping_down(VPADController::kButtonId_X);
			const bool yDown = vpad->is_mapping_down(VPADController::kButtonId_Y);
			const bool leftDown = vpad->is_mapping_down(VPADController::kButtonId_Left);
			const bool rightDown = vpad->is_mapping_down(VPADController::kButtonId_Right);
			const bool downDown = vpad->is_mapping_down(VPADController::kButtonId_Down);
			const bool upDown = vpad->is_mapping_down(VPADController::kButtonId_Up);
			const bool plusDown = vpad->is_mapping_down(VPADController::kButtonId_Plus);
			const bool minusDown = vpad->is_mapping_down(VPADController::kButtonId_Minus);
			const bool lDown = vpad->is_mapping_down(VPADController::kButtonId_L);
			const bool rDown = vpad->is_mapping_down(VPADController::kButtonId_R);
			const bool zlDown = vpad->is_mapping_down(VPADController::kButtonId_ZL);
			const bool zrDown = vpad->is_mapping_down(VPADController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = vpad->get_axis();
			const glm::vec2 cstick = vpad->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Pro)
		{
			auto* pro = static_cast<ProController*>(&ctrl);
			const bool aDown = pro->is_mapping_down(ProController::kButtonId_A);
			const bool bDown = pro->is_mapping_down(ProController::kButtonId_B);
			const bool xDown = pro->is_mapping_down(ProController::kButtonId_X);
			const bool yDown = pro->is_mapping_down(ProController::kButtonId_Y);
			const bool leftDown = pro->is_mapping_down(ProController::kButtonId_Left);
			const bool rightDown = pro->is_mapping_down(ProController::kButtonId_Right);
			const bool downDown = pro->is_mapping_down(ProController::kButtonId_Down);
			const bool upDown = pro->is_mapping_down(ProController::kButtonId_Up);
			const bool plusDown = pro->is_mapping_down(ProController::kButtonId_Plus);
			const bool minusDown = pro->is_mapping_down(ProController::kButtonId_Minus);
			const bool lDown = pro->is_mapping_down(ProController::kButtonId_L);
			const bool rDown = pro->is_mapping_down(ProController::kButtonId_R);
			const bool zlDown = pro->is_mapping_down(ProController::kButtonId_ZL);
			const bool zrDown = pro->is_mapping_down(ProController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = pro->get_axis();
			const glm::vec2 cstick = pro->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Classic)
		{
			auto* cl = static_cast<ClassicController*>(&ctrl);
			const bool aDown = cl->is_mapping_down(ClassicController::kButtonId_A);
			const bool bDown = cl->is_mapping_down(ClassicController::kButtonId_B);
			const bool xDown = cl->is_mapping_down(ClassicController::kButtonId_X);
			const bool yDown = cl->is_mapping_down(ClassicController::kButtonId_Y);
			const bool leftDown = cl->is_mapping_down(ClassicController::kButtonId_Left);
			const bool rightDown = cl->is_mapping_down(ClassicController::kButtonId_Right);
			const bool downDown = cl->is_mapping_down(ClassicController::kButtonId_Down);
			const bool upDown = cl->is_mapping_down(ClassicController::kButtonId_Up);
			const bool plusDown = cl->is_mapping_down(ClassicController::kButtonId_Plus);
			const bool minusDown = cl->is_mapping_down(ClassicController::kButtonId_Minus);
			const bool lDown = cl->is_mapping_down(ClassicController::kButtonId_L);
			const bool rDown = cl->is_mapping_down(ClassicController::kButtonId_R);
			const bool zlDown = cl->is_mapping_down(ClassicController::kButtonId_ZL);
			const bool zrDown = cl->is_mapping_down(ClassicController::kButtonId_ZR);

			uint32_t rawVpad = 0u;
			if (aDown)     { btns |= GameCube::BTN_A;     rawVpad |= 0x8000u; }
			if (bDown)     { btns |= GameCube::BTN_B;     rawVpad |= 0x4000u; }
			if (xDown)     { btns |= GameCube::BTN_X;     rawVpad |= 0x2000u; }
			if (yDown)     { btns |= GameCube::BTN_Y;     rawVpad |= 0x1000u; }
			if (leftDown)  { btns |= GameCube::BTN_LEFT;  rawVpad |= 0x0800u; }
			if (rightDown) { btns |= GameCube::BTN_RIGHT; rawVpad |= 0x0400u; }
			if (upDown)    { btns |= GameCube::BTN_UP;    rawVpad |= 0x0200u; }
			if (downDown)  { btns |= GameCube::BTN_DOWN;  rawVpad |= 0x0100u; }
			if (zlDown)    rawVpad |= 0x0080u;
			if (zrDown)    rawVpad |= 0x0040u;
			if (lDown)     rawVpad |= 0x0020u;
			if (rDown)     rawVpad |= 0x0010u;
			if (plusDown)  { btns |= GameCube::BTN_START; rawVpad |= 0x0008u; }
			if (minusDown) rawVpad |= 0x0004u;
			if (outRawVpadButtons)
				*outRawVpadButtons = rawVpad;

			btns |= Rollback::ApplyMappedShouldersToGcButtons(
				lDown, rDown, zlDown, zrDown, minusDown, routing);

			const glm::vec2 stick = cl->get_axis();
			const glm::vec2 cstick = cl->get_rotation();
			FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, cstick.x, cstick.y,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		if (ctrl.type() == EmulatedController::Type::Wiimote)
		{
			auto* wii = static_cast<WiimoteController*>(&ctrl);
			const WPADDeviceType dev = wii->get_device_type();
			const bool isFreestyle = (dev == kWAPDevFreestyle || dev == kWAPDevMPLSFreeStyle);
			if (isFreestyle)
			{
				const bool aDown = wii->is_mapping_down(WiimoteController::kButtonId_A);
				const bool zDown = wii->is_mapping_down(WiimoteController::kButtonId_Nunchuck_Z);
				if (aDown && zDown)
					btns |= GameCube::BTN_Z; // Shield + Attack chord -> Grab
				else
				{
					if (aDown) btns |= GameCube::BTN_A;
					if (zDown) btns |= GameCube::BTN_L;
				}
				if (wii->is_mapping_down(WiimoteController::kButtonId_B)) btns |= GameCube::BTN_B;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Nunchuck_C)) btns |= GameCube::BTN_X;
				if (wii->is_mapping_down(WiimoteController::kButtonId_1)) btns |= GameCube::BTN_Z;
				if (wii->is_mapping_down(WiimoteController::kButtonId_2)) btns |= GameCube::BTN_Y;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Plus)) btns |= GameCube::BTN_START;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Up)) btns |= GameCube::BTN_UP;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
				if (wii->is_mapping_down(WiimoteController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
				const glm::vec2 stick = wii->get_axis();
				FinalizeMappedGcPad(outPad, btns, stick.x, stick.y, 0.0f, 0.0f,
				                    gcTriggerFixEffective, gcTriggerFixThreshold);
				return true;
			}
			// Sideways Wii Remote (90-degree CCW D-pad orientation):
			//   Physical Up -> Left, Down -> Right, Left -> Down, Right -> Up
			const bool dLeft = wii->is_mapping_down(WiimoteController::kButtonId_Up);
			const bool dRight = wii->is_mapping_down(WiimoteController::kButtonId_Down);
			const bool dDown = wii->is_mapping_down(WiimoteController::kButtonId_Left);
			const bool dUp = wii->is_mapping_down(WiimoteController::kButtonId_Right);
			const float sx = (dLeft && !dRight) ? -1.0f : ((dRight && !dLeft) ? 1.0f : 0.0f);
			const float sy = (dUp && !dDown) ? 1.0f : ((dDown && !dUp) ? -1.0f : 0.0f);
			if (wii->is_mapping_down(WiimoteController::kButtonId_2)) btns |= GameCube::BTN_A;
			if (wii->is_mapping_down(WiimoteController::kButtonId_1)) btns |= GameCube::BTN_B;
			if (wii->is_mapping_down(WiimoteController::kButtonId_B)) btns |= GameCube::BTN_L;
			if (wii->is_mapping_down(WiimoteController::kButtonId_A)) btns |= GameCube::BTN_Z;
			if (wii->is_mapping_down(WiimoteController::kButtonId_Plus)) btns |= GameCube::BTN_START;
			if (wii->is_mapping_down(WiimoteController::kButtonId_Minus)) btns |= GameCube::BTN_UP;
			FinalizeMappedGcPad(outPad, btns, sx, sy, 0.0f, 0.0f,
			                    gcTriggerFixEffective, gcTriggerFixThreshold);
			return true;
		}
		return false;
	}
} // namespace nsyshid
