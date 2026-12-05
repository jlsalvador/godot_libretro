#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <godot_cpp/variant/vector2.hpp>
#include <array>
#include <atomic>
#include <future>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <libretro.h>

#include "frontend_limits.h"
#include "input_flags.h"
#include "vulkan_context.h"

namespace godot {

class LibretroSession : public RefCounted {
	GDCLASS(LibretroSession, RefCounted)

	using RetroApiVersion = unsigned (*)();
	using RetroSetEnvironment = void (*)(retro_environment_t);
	using RetroSetVideoRefresh = void (*)(retro_video_refresh_t);
	using RetroSetAudioSample = void (*)(retro_audio_sample_t);
	using RetroSetAudioSampleBatch = void (*)(retro_audio_sample_batch_t);
	using RetroSetInputPoll = void (*)(retro_input_poll_t);
	using RetroSetInputState = void (*)(retro_input_state_t);
	using RetroInit = void (*)();
	using RetroDeinit = void (*)();
	using RetroGetSystemInfo = void (*)(retro_system_info *);
	using RetroGetSystemAvInfo = void (*)(retro_system_av_info *);
	using RetroLoadGame = bool (*)(const retro_game_info *);
	using RetroUnloadGame = void (*)();
	using RetroRun = void (*)();
	using RetroGetMemoryData = void *(*)(unsigned);
	using RetroGetMemorySize = size_t (*)(unsigned);
	using RetroSerializeSize = size_t (*)();
	using RetroSerialize = bool (*)(void *, size_t);
	using RetroUnserialize = bool (*)(const void *, size_t);
	using RetroSetControllerPortDevice = void (*)(unsigned, unsigned);
	using RetroSetRumbleState = bool (*)(unsigned, retro_rumble_effect, uint16_t);

	void *core_handle = nullptr;
	std::atomic<bool> core_initialized{false};
	std::string core_path_key;

	// The core copy cache lives in the translation unit: it outlives every
	// session, so it is deliberately never destroyed.
	std::atomic<bool> game_loaded{false};
	// The content is copied into memory only for cores that do not declare
	// need_fullpath. Past the cap the load falls back to the path, so the cap
	// bounds the allocation instead of rejecting a load.
	static constexpr uint64_t ROM_DATA_CAP = godot_libretro_host::MAX_CONTENT_BYTES;
	// A save state larger than this is never captured nor handed to a core.
	static constexpr uint64_t SAVE_STATE_CAP = 1024 * 1024 * 1024;
	std::atomic<retro_pixel_format> pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
	RetroApiVersion api_version = nullptr;
	RetroSetEnvironment set_environment = nullptr;
	RetroSetVideoRefresh set_video_refresh = nullptr;
	RetroSetAudioSample set_audio_sample = nullptr;
	RetroSetAudioSampleBatch set_audio_sample_batch = nullptr;
	RetroSetInputPoll set_input_poll = nullptr;
	RetroSetInputState set_input_state = nullptr;
	RetroInit init_core = nullptr;
	RetroDeinit deinit_core = nullptr;
	RetroGetSystemInfo get_system_info = nullptr;
	RetroGetSystemAvInfo get_system_av_info = nullptr;
	RetroLoadGame core_load_game = nullptr;
	RetroUnloadGame core_unload_game = nullptr;
	RetroRun run_core = nullptr;
	RetroGetMemoryData get_memory_data = nullptr;
	RetroGetMemorySize get_memory_size = nullptr;
	RetroSerializeSize serialize_size = nullptr;
	RetroSerialize serialize = nullptr;
	RetroUnserialize unserialize = nullptr;
	RetroSetControllerPortDevice controller_port_device = nullptr;

	PackedByteArray rom_data;
	std::string rom_path;
	std::string core_id;
	std::string system_directory;
	std::string system_directory_override;
	std::string save_directory;
	std::string save_directory_override;
	std::string save_directory_core;
	std::string save_ram_path;
	// Guarded by core_mutex: every writer holds it, and the getter takes
	// it to copy.
	std::string last_error;
	std::string core_name;
	std::string core_version;
	std::string core_extensions;
	// retro_system_info.need_fullpath: when false, the API requires the
	// frontend to hand the content over in retro_game_info.data.
	bool core_needs_fullpath = false;
	// Guards the two output buffers: one thread may drive the session while
	// the caller reads the last frame or audio chunk from another.
	// Serializes every call into the core (run_frame, load, stop, save states,
	// port devices) so a dedicated emulation thread and the main thread can
	// share one session. Recursive because load_core() starts with stop().
	mutable std::recursive_mutex core_mutex;
	// The input snapshot the core reads during run_frame; the main thread
	// writes it every XR frame.
	mutable std::mutex input_mutex;
	mutable std::mutex output_mutex;
	std::vector<uint8_t> video_rgba;
	// The core produces a frame's audio in a burst; the frontend drains it at
	// its own cadence. A ring decouples both without losing or repeating
	// samples when the core runs heavy.
	std::deque<int16_t> audio_ring;
	mutable std::mutex audio_mutex;
	static constexpr unsigned MAX_PLAYERS = 4;
	// The device each port was wired to. libretro asks the frontend to declare
	// them, and a core polls a device only on the port it is wired to.
	std::array<unsigned, MAX_PLAYERS> port_wiring = { RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD };
	// The aim a light gun reports before the caller aims anywhere: the device's
	// out-of-bounds point, so a core never reads a fictional centre-of-screen
	// shot with the trigger released.
	static constexpr std::array<std::array<int16_t, 2>, MAX_PLAYERS> off_screen_lightgun() {
		std::array<std::array<int16_t, 2>, MAX_PLAYERS> aim = {};
		for (auto &port : aim) {
			port[0] = -32768;
			port[1] = -32768;
		}
		return aim;
	}
	static constexpr std::array<uint32_t, MAX_PLAYERS> off_screen_lightgun_flags() {
		std::array<uint32_t, MAX_PLAYERS> flags = {};
		for (auto &port : flags) {
			port = godot_libretro_host::LIGHTGUN_OFFSCREEN;
		}
		return flags;
	}
	// One RetroPad state per multiplayer port. GDScript routes the held
	// pad (or a future network source) into its cabled port; the core
	// polls each port independently.
	std::array<std::array<bool, 16>, MAX_PLAYERS> port_buttons = {};
	std::array<std::array<int16_t, 4>, MAX_PLAYERS> port_axes = {};
	// Absolute pointer per port, in libretro units (x right, y down).
	std::array<std::array<int16_t, 2>, MAX_PLAYERS> port_pointer = {};
	std::array<bool, MAX_PLAYERS> port_pointer_pressed = {};
	// Light gun aim and buttons per port, in the same absolute units. Until the
	// caller aims, the gun points off the screen: a core that checks the flag
	// must not be told the gun is aimed at the middle with the trigger released.
	std::array<std::array<int16_t, 2>, MAX_PLAYERS> port_lightgun = off_screen_lightgun();
	std::array<uint32_t, MAX_PLAYERS> port_lightgun_flags = off_screen_lightgun_flags();
	// The path and the bytes of the disc image the core was last handed. The
	// interface borrows retro_game_info for the duration of the call, but a core
	// may hold on to either (the ROM path and data are kept the same way), so
	// they live here until the next swap or the end of the session.
	std::string disk_image_path;
	PackedByteArray disk_image_data;
	// Every image handed over before it, kept alive until the core stops: a core
	// may still hold a pointer it was given, and an entry here is a few bytes for
	// a full-path core and the image itself for one that reads from memory.
	static constexpr size_t RETIRED_IMAGES_MAX = 4;
	std::vector<std::pair<std::string, PackedByteArray>> retired_disk_images;
	// The disk-control interface the core installed, if any. The extended one
	// only adds optional entries to the classic set, so both land in the same
	// set of pointers and the tray code never branches on which one arrived; the
	// entries this frontend does not use (adding images, initial image, labels)
	// are dropped. Its callbacks run on the caller's thread, like every other
	// core call.
	struct DiskControl {
		retro_set_eject_state_t set_eject_state = nullptr;
		retro_get_eject_state_t get_eject_state = nullptr;
		retro_get_image_index_t get_image_index = nullptr;
		retro_set_image_index_t set_image_index = nullptr;
		retro_get_num_images_t get_num_images = nullptr;
		retro_replace_image_index_t replace_image_index = nullptr;
	};
	// Both libretro interfaces carry the same tray entries, so both fold into the
	// same set of pointers; the extended one only adds entries this frontend does
	// not offer (initial image, image path, image label) and they are dropped.
	template <typename T>
	static DiskControl fold_disk_control(const T &p_callback) {
		DiskControl control;
		control.set_eject_state = p_callback.set_eject_state;
		control.get_eject_state = p_callback.get_eject_state;
		control.get_image_index = p_callback.get_image_index;
		control.set_image_index = p_callback.set_image_index;
		control.get_num_images = p_callback.get_num_images;
		control.replace_image_index = p_callback.replace_image_index;
		return control;
	}
	DiskControl disk_control;
	bool disk_control_taken = false;
	// True while retro_load_game runs, so a registration that arrives from there is
	// known to belong to this game and dropped when the game goes away.
	bool in_load_game_callback = false;
	bool disk_control_from_load = false;
	// Per-port rumble strength (0..1) set by the core through the rumble
	// interface: 0 = strong (large) motor, 1 = weak (small) motor.
	std::array<std::array<float, 2>, MAX_PLAYERS> port_rumble = {};

	std::mutex sensor_mutex;
	std::array<std::array<float, 3>, MAX_PLAYERS> sensor_accel = {};
	std::array<std::array<float, 3>, MAX_PLAYERS> sensor_gyro = {};
	// Separate from output_mutex: a rumble read should not wait behind a frame
	// conversion, and the Vulkan readback holds that lock for a whole copy.
	mutable std::mutex rumble_mutex;
	// Written from the core's thread when it takes the interface, read from
	// the caller's.
	std::atomic<bool> rumble_interface_taken = false;
	// Option maps shared with the core: the caller writes them through
	// set_core_option(), the core reads them from GET_VARIABLE while it runs.
	mutable std::mutex options_mutex;
	struct PortDeviceOption {
		unsigned id = 0;
		std::string label;
	};
	std::array<std::vector<PortDeviceOption>, MAX_PLAYERS> port_devices = {};
	struct CoreOptionValue {
		std::string value;
		std::string label;
	};
	struct CoreOptionCategory {
		int order = -1;
		std::string label;
	};
	struct CoreOptionDefinition {
		std::string description;
		std::string category_key;
		std::string category_label;
		int category_order = -1;
		std::vector<CoreOptionValue> values;
	};
	std::map<std::string, std::string> core_option_defaults;
	std::map<std::string, CoreOptionDefinition> core_option_definitions;
	// Categories the core declared with its v2 option set: key -> label and
	// the order the core wants them shown in.
	std::map<std::string, CoreOptionCategory> core_option_categories;
	std::map<std::string, std::string> core_option_overrides;
	// Value last resolved for GET_VARIABLE: a session-owned buffer, so the
	// pointer handed to the core outlives later option changes.
	std::string core_option_value;
	// Set by set_core_option(), consumed by GET_VARIABLE_UPDATE.
	std::atomic<bool> core_options_dirty = false;
	// Quirks the core declared, kept to know how strict a state must be.
	std::atomic<uint64_t> serialization_quirks = 0;
	// A core whose context_destroy never returned: this session (and the
	// Vulkan device it may still touch) is quarantined and never reused.
	bool core_context_zombie = false;
	bool being_destroyed = false;
	std::future<void> pending_context_destroy;
	// Tail of the core's log, as formatted by its log interface. The core
	// logs through a C varargs callback; the lines are kept for inspection
	// (a BIOS lookup report, a load error) without a live console.
	static constexpr size_t CORE_LOG_LINES_MAX = 1024;
	// Written from the core's thread, read from the caller's.
	mutable std::mutex log_mutex;
	std::deque<std::string> core_log_lines;
	// Opt-in trace of the environment calls the core makes: command, answer
	// and the payload of the hardware-render negotiation. Kept apart from
	// core_log_lines so a caller can tell the frontend's answers from the
	// core's own log. Enabled with set_environment_trace() or, by default,
	// the GODOT_LIBRETRO_TRACE_ENV environment variable.
	static constexpr size_t ENV_TRACE_LINES_MAX = 256;
	std::deque<std::string> env_trace_lines;
	bool environment_trace = false;
	// Trace-only audio counters: whether the core pushes samples at all and
	// whether they carry signal or silence.
	size_t audio_trace_frames = 0;
	unsigned audio_trace_batches = 0;
	bool audio_trace_nonzero = false;
	// Geometry and frame counter of the last presented frame: atomic scalars
	// rather than output_mutex, so a caller polling them never waits behind a
	// frame conversion or a slow Vulkan readback. Each read is coherent on its
	// own; a width/height pair can still straddle two frames, exactly as it can
	// between two getter calls.
	std::atomic<unsigned> video_width = 0;
	std::atomic<unsigned> video_height = 0;
	std::atomic<unsigned> video_frames_received = 0;
	std::atomic<double> frames_per_second = 60.0;
	std::atomic<double> audio_sample_rate = 48000.0;
	unsigned frames_since_save = 0;

	// Optional hardware rendering (Vulkan). Only used
	// when the core requests it; software cores never touch this path.
	VulkanContext vulkan_context;
	retro_hw_render_callback hw_render_request = {};
	retro_hw_render_context_negotiation_interface_vulkan hw_negotiation = {};
	bool hw_render_requested = false;
	bool has_hw_negotiation = false;
	// True between a context_reset this session ran and its context_destroy.
	bool hw_context_started = false;
	// Last readback failure, reported once instead of every frame.
	std::string hw_readback_error;

	static bool _environment_callback(unsigned command, void *data);
	static bool _environment_callback_impl(unsigned command, void *data);
	void _trace_environment(unsigned command, void *data, bool result);
	void _trace_line(const std::string &line);
	static void _log_callback(retro_log_level level, const char *format, ...);
	static bool _set_rumble_state(unsigned p_port, retro_rumble_effect p_effect, uint16_t p_strength);
	static bool _set_sensor_state(unsigned p_port, enum retro_sensor_action p_action, unsigned p_rate);
	static float _get_sensor_input(unsigned p_port, unsigned p_id);
	static void _video_refresh_callback(const void *data, unsigned width, unsigned height, size_t pitch);
	static void _audio_sample_callback(int16_t left, int16_t right);
	static size_t _audio_sample_batch_callback(const int16_t *data, size_t frames);
	static void _input_poll_callback();
	static int16_t _input_state_callback(unsigned port, unsigned device, unsigned index, unsigned id);

	bool _resolve_symbols();
	void *_acquire_core_copy(const std::string &path, std::string &error);
	void _release_core_copy();
	void _register_callbacks();
	void _unregister_callbacks();
	bool _configure_directories();
	void _store_core_option_variable(const retro_variable *variable);
	void _store_core_option_definition(const retro_core_option_definition *definition);
	void _store_core_option_v2_definition(const retro_core_option_v2_definition *definition);
	void _store_core_option_categories(const retro_core_option_v2_category *categories);
	void _store_core_option_values(const std::string &key, const std::string &description,
			const retro_core_option_value *values, const char *default_value,
			const char *category_key = nullptr);
	void _load_save_ram();
	void _save_save_ram();
	void _receive_video(const void *data, unsigned width, unsigned height, size_t pitch);
	void _receive_hw_video(unsigned width, unsigned height);
	void _receive_audio(int16_t left, int16_t right);
	void _receive_audio_batch(const int16_t *data, size_t frames);
	void trim_audio_ring();
	int16_t _read_input(unsigned port, unsigned device, unsigned index, unsigned id) const;
	// Closes the tray after a swap without replacing the reason it failed.
	void close_disk_tray();
	void _start_hw_render();
	bool _destroy_core_context();
	void _stop_hw_render();

protected:
	static void _bind_methods();

public:
	LibretroSession() = default;
	~LibretroSession();

	bool load_core(const String &path);
	void set_save_directory(const String &path);
	String get_save_directory() const;
	String get_save_ram_path() const;
	void set_system_directory(const String &path);
	String get_system_directory() const;
	PackedStringArray get_core_log_lines() const;
	void set_environment_trace(bool p_enabled);
	bool is_environment_trace_enabled() const;
	PackedStringArray get_environment_trace_lines() const;
	bool load_game(const String &path);
	void run_frame();
	void stop();

	void set_joypad_button(int port, int button_id, bool pressed);
	void set_analog_axis(int port, int axis_id, float value);
	// Acceleration in g (gravity included) and angular velocity in rad/s,
	// in the controller's local frame.
	void set_sensor(int port, const Vector3 &accel, const Vector3 &gyro);
	void set_pointer(int port, const Vector2 &position, bool pressed);
	// Buttons are named, not counted: "offscreen", "trigger", "reload", "aux_a",
	// "aux_b", "aux_c", "start", "select" and the four "dpad_" keys.
	void set_lightgun(int port, const Vector2 &position, const Dictionary &buttons);
	// The core's emulated disc tray, when it installed the disk-control
	// interface. The physical sequence is the caller's: open the tray, set the
	// index or replace the image, close it. replace_disk() does the three steps
	// itself, but it swaps the image of the current playlist slot, so the slot
	// it reports afterwards is still the same one: use set_disk_index() to
	// change disc. Both report false when the core refused the step, and a core
	// that delays closing the tray is visible through is_disk_ejected().
	bool has_disk_control() const;
	bool set_disk_ejected(bool ejected);
	bool is_disk_ejected();
	int get_disk_index();
	int get_disk_count();
	// The tray in one call, like the client's: "count", "index" and "ejected",
	// or an empty dictionary when the core has no disk-control interface.
	Dictionary get_disk_info();
	bool set_disk_index(int index);
	bool replace_disk(const String &path);
	Array get_port_devices(int port) const;
	void set_controller_port_device(int port, unsigned device);
	bool get_joypad_button(int port, int button_id) const;
	float get_analog_axis(int port, int axis) const;
	Vector2 get_rumble(int port) const;
	bool has_rumble_interface() const;
	void set_core_option(const String &key, const String &value);
	String get_core_option(const String &key) const;
	// Every option the core published, with its description and allowed
	// values, so a menu can offer the core's own list (regions, languages).
	// The description is the short name a grouped menu shows when the core
	// categorizes the option; the category key, label and order travel with
	// it, and stay empty and -1 for a core that declares no categories.
	Dictionary get_core_options() const;

	PackedByteArray get_video_frame() const;
	PackedVector2Array get_audio_buffer();
	String get_last_error() const;
	String get_core_name() const;
	String get_core_version() const;
	String get_core_extensions() const;
	unsigned get_video_width() const;
	unsigned get_video_height() const;
	unsigned get_video_frames_received() const;
	double get_frames_per_second() const;
	double get_audio_sample_rate() const;
	bool is_core_loaded() const;
	bool is_game_loaded() const;
	int get_save_state_size();
	PackedByteArray create_save_state();
	bool restore_save_state(const PackedByteArray &state);
};

} // namespace godot
