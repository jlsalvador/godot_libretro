#pragma once

#include <cstdint>

#include "input_flags.h"

// Wire format shared by the core host and the client that spawns it: fixed
// little-endian structs; variable payloads follow the header and are
// length-prefixed. Both ends always come from the same build, the host
// travelling inside the extension library, so the format carries no version:
// changing a command or a payload needs no negotiation, only rebuilding both.
namespace godot_libretro_host {

// Largest single message both sides accept. A save state can be large: one
// from a disc-based core measured 116 MB, so 64 MB was too small and the
// host dropped the restore.
constexpr uint32_t MAX_MESSAGE_SIZE = 512u * 1024u * 1024u;

enum Command : uint32_t {
	CMD_HELLO = 1,
	CMD_LOAD_CORE,
	CMD_LOAD_GAME,
	CMD_SET_OPTION,
	CMD_INPUT,
	CMD_GET_FRAME,
	CMD_GET_AUDIO,
	CMD_SAVE_STATE,
	CMD_RESTORE_STATE,
	CMD_GET_INFO,
	CMD_GET_RUMBLE,
	CMD_SET_PORT_DEVICE,
	CMD_STOP,
	CMD_QUIT,
	CMD_SENSOR,
	CMD_GET_OPTIONS,
	CMD_POINTER,
	CMD_GET_DEVICES,
	CMD_LIGHTGUN,
	CMD_SET_DISK_EJECTED,
	CMD_REPLACE_DISK,
	CMD_SET_DISK_INDEX,
	CMD_GET_DISK_INFO,
};

enum Status : int32_t {
	STATUS_OK = 0,
	STATUS_ERROR = -1,
	STATUS_NO_FRAME = 1,
};

#pragma pack(push, 1)
struct Message {
	uint32_t command;
	uint32_t size;
};

struct Reply {
	uint32_t command;
	int32_t status;
	uint32_t size;
};

struct InputState {
	uint32_t buttons[4];
	int16_t axes[4][4];
};

// One controller's motion, in the libretro sensor units: acceleration in g
// (gravity included) and angular velocity in radians per second, both in the
// controller's local frame.
struct SensorState {
	uint32_t port;
	float accel[3];
	float gyro[3];
};

// One controller's pointer, as a frontend that aims at a screen reports it:
// x right and y down, both -32767..32767, and pressed false when the aim is
// off the screen.
struct PointerState {
	uint32_t port;
	int16_t x;
	int16_t y;
	uint8_t pressed;
};

// One controller's light gun, as a frontend that aims at a screen reports it:
// x right and y down, both -32768..32767, plus a LightgunFlag mask. -0x8000 in
// both axes is the device's out-of-bounds point, which is what an off-screen
// aim carries; the edge of the screen is -0x7fff, not -0x8000.
struct LightgunState {
	uint32_t port;
	int16_t x;
	int16_t y;
	uint32_t flags;
};

// The emulated tray: an ejection flag, so both ends agree on the payload.
struct DiskEject {
	uint32_t ejected;
};

// The slot a client asks the core to insert, the payload of CMD_SET_DISK_INDEX.
struct DiskIndex {
	uint32_t index;
};

// The tray state, index and image count a client asks for before offering a
// disc menu. The index follows the interface: an empty tray reports the count
// or more (that is how libretro says "no disc inserted"), and -1 only appears
// when the core does not report an index at all.
struct DiskInfo {
	uint32_t ejected;
	int32_t index;
	uint32_t count;
};

struct CoreInfo {
	double frames_per_second;
	double audio_sample_rate;
	uint32_t width;
	uint32_t height;
	uint32_t frame_id;
};

struct PortDevice {
	uint32_t port;
	uint32_t device;
};

struct RumbleState {
	uint16_t strong[4];
	uint16_t weak[4];
};
#pragma pack(pop)

} // namespace godot_libretro_host
