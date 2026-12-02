#pragma once

#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/variant.hpp>

#include "input_flags.h"

namespace godot {

// The buttons of one light gun, taken from the dictionary a caller hands to
// set_lightgun(). Every key is a button name, so a caller names what it presses
// instead of counting positional booleans, and a missing key means released.
inline godot_libretro_host::LightgunButtons lightgun_buttons_from(const Dictionary &p_buttons) {
	godot_libretro_host::LightgunButtons buttons;
	buttons.offscreen = p_buttons.get("offscreen", false);
	buttons.trigger = p_buttons.get("trigger", false);
	buttons.reload = p_buttons.get("reload", false);
	buttons.aux_a = p_buttons.get("aux_a", false);
	buttons.aux_b = p_buttons.get("aux_b", false);
	buttons.aux_c = p_buttons.get("aux_c", false);
	buttons.start = p_buttons.get("start", false);
	buttons.select = p_buttons.get("select", false);
	buttons.dpad_up = p_buttons.get("dpad_up", false);
	buttons.dpad_down = p_buttons.get("dpad_down", false);
	buttons.dpad_left = p_buttons.get("dpad_left", false);
	buttons.dpad_right = p_buttons.get("dpad_right", false);
	return buttons;
}

} // namespace godot
