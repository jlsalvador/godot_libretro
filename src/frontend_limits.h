#pragma once

#include <cstdint>

namespace godot_libretro_host {

// The largest content either frontend hands to a core in memory. Past it the
// core gets the path alone, so both sides have to decide with the same number.
constexpr uint64_t MAX_CONTENT_BYTES = 64ull * 1024ull * 1024ull;

} // namespace godot_libretro_host
