#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/vector2.hpp>

#include "core_host_protocol.h"

namespace godot {

// Client for godot_libretro: owns one helper process and mirrors
// the LibretroSession surface the game needs. A core crash or a hung stop
// kills the helper, never the game.
//
// The helper is the frontend this extension library carries: spawn_host() runs
// it from an anonymous RAM file, so a game ships no second binary. A kernel
// that refuses those gets the same image from a short-lived file in the user
// data directory, removed as soon as the host is running. set_host_path() still
// names a host file, which is what a hand-built tree or a tool uses.
//
// Loading never runs on the caller's thread: begin_load()/begin_load_game()
// hand the work to a worker and return at once, and `load_finished` is
// emitted (deferred to the main thread) when the core or the content is
// ready or rejected. load_core()/load_game() keep the blocking contract for
// tests and tools by waiting on the same worker.
class CoreHostClient : public RefCounted {
	GDCLASS(CoreHostClient, RefCounted)

public:
	// get_load_state() values; the signal only reports success.
	enum LoadState {
		LOAD_IDLE = 0,
		LOAD_CORE = 1,
		LOAD_GAME = 2,
		LOAD_READY = 3,
		LOAD_FAILED = 4,
	};

	CoreHostClient() = default;
	~CoreHostClient();

	void set_host_path(const String &p_path);
	void set_system_directory(const String &p_path);
	void set_save_directory(const String &p_path);

	bool begin_load(const String &p_path);
	bool begin_load_game(const String &p_path);
	int get_load_state() const;

	bool load_core(const String &p_path);
	void set_core_option(const String &p_key, const String &p_value);
	bool load_game(const String &p_path);
	void run_frame();
	void stop();

	bool is_alive();
	bool is_core_loaded() const;
	bool is_game_loaded() const;

	PackedByteArray get_video_frame();
	PackedVector2Array get_audio_buffer();
	unsigned get_video_width() const;
	unsigned get_video_height() const;
	unsigned get_video_frames_received();
	double get_frames_per_second() const;
	double get_audio_sample_rate() const;

	bool set_joypad_button(int p_port, int p_button_id, bool p_pressed);
	bool set_analog_axis(int p_port, int p_axis_id, float p_value);
	// Acceleration in g (gravity included) and angular velocity in rad/s,
	// in the controller's local frame.
	void set_sensor(int p_port, const Vector3 &p_accel, const Vector3 &p_gyro);
	void set_pointer(int p_port, const Vector2 &p_position, bool p_pressed);
	// Buttons are named, not counted: "offscreen", "trigger", "reload", "aux_a",
	// "aux_b", "aux_c", "start", "select" and the four "dpad_" keys.
	void set_lightgun(int p_port, const Vector2 &p_position, const Dictionary &p_buttons);
	bool set_controller_port_device(int p_port, unsigned p_device);

	PackedByteArray create_save_state();
	bool restore_save_state(const PackedByteArray &p_state);

	Vector2 get_rumble(int p_port);
	String get_core_name() const;
	String get_core_version() const;
	String get_core_extensions() const;
	// Every option the core published: {key: {"description": String,
	// "values": PackedStringArray}}. Empty when the core published none.
	Dictionary get_core_options();
	Array get_port_devices(int p_port);
	String get_last_error() const;

protected:
	static void _bind_methods();
	void _emit_load_finished();

private:
	bool spawn_host();
	bool send_message(uint32_t p_command, const void *p_data, uint32_t p_size);
	bool request(uint32_t p_command, const void *p_data, uint32_t p_size, int32_t &r_status, std::vector<uint8_t> &r_body);
	void flush_input();
	void kill_host();
	void close_socket();
	void set_error(const std::string &p_error);
	bool resolve_host_path();

	void start_worker(LoadState p_state, const std::string &p_path);
	void run_load(LoadState p_state, std::string p_path);
	bool load_core_on_host(const std::string &p_path);
	bool load_game_on_host(const std::string &p_path);
	void finish_load(LoadState p_state);
	void join_worker();
	bool wait_for_load();

	std::string host_path;
	std::string system_directory = ".";
	std::string save_directory = ".";
	int socket_fd = -1;
	int child_pid = -1;
	// Read by the game while the load worker writes them.
	std::atomic<bool> connected{false};
	std::atomic<bool> core_loaded{false};
	std::atomic<bool> game_loaded{false};
	std::string core_name;
	std::string core_version;
	std::string core_extensions;
	std::string last_error;

	std::thread worker;
	std::mutex host_mutex;
	std::mutex worker_mutex;
	std::condition_variable worker_cv;
	std::atomic<LoadState> load_state{LOAD_IDLE};
	std::atomic<bool> load_cancelled{false};

	double frames_per_second = 60.0;
	double audio_sample_rate = 48000.0;
	unsigned video_width = 0;
	unsigned video_height = 0;
	uint32_t frame_id = 0;

	godot_libretro_host::InputState input = {};
	bool input_dirty = false;
	std::vector<std::pair<std::string, std::string>> pending_options;
};

} // namespace godot
