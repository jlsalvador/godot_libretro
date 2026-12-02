#pragma once

#include <cmath>
#include <cstdint>

#include <libretro.h>

// What a frontend reports through a device besides its aim or axes. Both
// frontends share this vocabulary: the in-process session packs it from the
// caller and answers the core, and the core host carries the same bits over
// the wire, in this order.
namespace godot_libretro_host {

// The buttons a light gun reports besides its aim. A frontend with one
// trigger and one reload input sets both of the former; a core reads only
// the ids its own gun defines.
enum LightgunFlag : uint32_t {
	LIGHTGUN_OFFSCREEN = 1u << 0,
	LIGHTGUN_TRIGGER = 1u << 1,
	LIGHTGUN_RELOAD = 1u << 2,
	LIGHTGUN_AUX_A = 1u << 3,
	LIGHTGUN_AUX_B = 1u << 4,
	LIGHTGUN_START = 1u << 5,
	LIGHTGUN_SELECT = 1u << 6,
	LIGHTGUN_DPAD_UP = 1u << 7,
	LIGHTGUN_DPAD_DOWN = 1u << 8,
	LIGHTGUN_DPAD_LEFT = 1u << 9,
	LIGHTGUN_DPAD_RIGHT = 1u << 10,
	LIGHTGUN_AUX_C = 1u << 11,
};

// The buttons of one gun, as a caller hands them over. Both frontends receive
// them as separate arguments and pack them here, so the bit assignment above
// is written once and a new button cannot drift between the two sides.
struct LightgunButtons {
	bool offscreen = false;
	bool trigger = false;
	bool reload = false;
	bool aux_a = false;
	bool aux_b = false;
	bool aux_c = false;
	bool start = false;
	bool select = false;
	bool dpad_up = false;
	bool dpad_down = false;
	bool dpad_left = false;
	bool dpad_right = false;
};

inline uint32_t pack_lightgun_flags(const LightgunButtons &p_buttons) {
	uint32_t flags = 0;
	flags |= p_buttons.offscreen ? LIGHTGUN_OFFSCREEN : 0u;
	flags |= p_buttons.trigger ? LIGHTGUN_TRIGGER : 0u;
	flags |= p_buttons.reload ? LIGHTGUN_RELOAD : 0u;
	flags |= p_buttons.aux_a ? LIGHTGUN_AUX_A : 0u;
	flags |= p_buttons.aux_b ? LIGHTGUN_AUX_B : 0u;
	flags |= p_buttons.aux_c ? LIGHTGUN_AUX_C : 0u;
	flags |= p_buttons.start ? LIGHTGUN_START : 0u;
	flags |= p_buttons.select ? LIGHTGUN_SELECT : 0u;
	flags |= p_buttons.dpad_up ? LIGHTGUN_DPAD_UP : 0u;
	flags |= p_buttons.dpad_down ? LIGHTGUN_DPAD_DOWN : 0u;
	flags |= p_buttons.dpad_left ? LIGHTGUN_DPAD_LEFT : 0u;
	flags |= p_buttons.dpad_right ? LIGHTGUN_DPAD_RIGHT : 0u;
	return flags;
}

// A caller aims in -1..1 and a device reports absolute axes in [-0x7fff, 0x7fff]:
// the pointer, the analog sticks and the light gun on screen all use that range.
// The gun reserves -0x8000 for an off-screen aim, so the far edge of the screen
// must not land on it: only the frontends' offscreen path sends that point, and a
// core reading the coordinate alone still sees the difference.
inline int16_t scale_absolute_axis(float p_value) {
	// A caller can hand over a NaN (a lerp or a division gone wrong); it must
	// leave the device centered instead of reaching a core as an undefined
	// conversion. An infinite value is a saturated axis, so the clamp below
	// takes it to the end of its travel.
	if (std::isnan(p_value)) {
		return 0;
	}
	const float clamped = p_value < -1.0f ? -1.0f : (p_value > 1.0f ? 1.0f : p_value);
	return static_cast<int16_t>(clamped * 32767.0f);
}

// The value a light gun device reports for one libretro id, so both frontends
// answer the same table: an id added here reaches the two at once. The relative,
// obsolete ids (X, Y) are not answered: a frontend that aims at a screen has no
// motion to report.
inline int16_t lightgun_value(int16_t p_x, int16_t p_y, uint32_t p_flags, unsigned p_id) {
	switch (p_id) {
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X: return p_x;
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y: return p_y;
		case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN: return (p_flags & LIGHTGUN_OFFSCREEN) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER: return (p_flags & LIGHTGUN_TRIGGER) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_RELOAD: return (p_flags & LIGHTGUN_RELOAD) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_A: return (p_flags & LIGHTGUN_AUX_A) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_B: return (p_flags & LIGHTGUN_AUX_B) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_C: return (p_flags & LIGHTGUN_AUX_C) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_START:
		// PAUSE is a separate, obsolete id that libretro tells cores to replace
		// with START, so it answers with the same button.
		case RETRO_DEVICE_ID_LIGHTGUN_PAUSE: return (p_flags & LIGHTGUN_START) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_SELECT: return (p_flags & LIGHTGUN_SELECT) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP: return (p_flags & LIGHTGUN_DPAD_UP) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN: return (p_flags & LIGHTGUN_DPAD_DOWN) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT: return (p_flags & LIGHTGUN_DPAD_LEFT) ? 1 : 0;
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT: return (p_flags & LIGHTGUN_DPAD_RIGHT) ? 1 : 0;
		default: return 0;
	}
}

} // namespace godot_libretro_host
