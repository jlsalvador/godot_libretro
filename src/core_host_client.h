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
// data directory, removed as soon as the host is running.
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
	// The core's emulated disc tray, when it installed the disk-control
	// interface, with the same surface the session offers. The physical
	// sequence is the caller's; replace_disk() opens the tray, replaces the
	// image of the current slot and closes it again, so it does not change
	// which disc the core has inserted.
	// The getters answer from the last answer the host gave, so a HUD that also
	// calls get_disk_info() pays one round trip per frame; with the cache cold
	// they ask the host themselves, once. A tray the core moves by itself shows
	// up on the next get_disk_info().
	bool has_disk_control();
	bool set_disk_ejected(bool p_ejected);
	bool is_disk_ejected();
	int get_disk_index();
	int get_disk_count();
	bool set_disk_index(int p_index);
	// "count", "index" and "ejected", or an empty dictionary when the core has
	// no disk-control interface. A tray with no images reports count 0, and its
	// index is the count or more: only a core that reports no index gives -1.
	// A transport failure also answers empty, with the last good answer still
	// cached; get_last_error() tells which of the two happened.
	Dictionary get_disk_info();
	// The host opens the image itself, so a disc that only exists inside an
	// exported game's pack has to be written out first: the in-process session
	// reads it from the pack, the out-of-process one cannot.
	bool replace_disk(const String &p_path);
	bool set_controller_port_device(int p_port, unsigned p_device);

	PackedByteArray create_save_state();
	bool restore_save_state(const PackedByteArray &p_state);

	Vector2 get_rumble(int p_port);
	String get_core_name() const;
	String get_core_version() const;
	String get_core_extensions() const;
	// Every option the core published: {key: {"description": String,
	// "values": PackedStringArray, "labels": PackedStringArray,
	// "default": String, "category": String, "category_label": String,
	// "category_order": int}}. The description is the short name a grouped
	// menu shows when the option has a category. Empty when the core
	// published none.
	Dictionary get_core_options();
	Array get_port_devices(int p_port);
	String get_last_error() const;

protected:
	static void _bind_methods();
	void _emit_load_finished();

private:
	bool spawn_host();
	bool send_message(uint32_t p_command, const void *p_data, uint32_t p_size);
	// One exchange with the host up to its reply header: the per-command
	// timeouts, the send and the header read. The caller holds socket_mutex for
	// the whole exchange, because the body is read after this returns and
	// another request must not slip between the two halves.
	bool begin_exchange(uint32_t p_command, const void *p_data, uint32_t p_size,
			const timeval &p_timeout, godot_libretro_host::Reply &r_reply);
	// Reads exactly p_size bytes, past an interrupted read.
	bool read_exact(void *p_data, size_t p_size);
	// Drops a connection whose stream can no longer be trusted: the socket
	// returns to its generic timeout, and the error is the first one recorded
	// (p_error when there is none), so a later failure of the same exchange
	// cannot hide the real cause.
	void drop_connection(const char *p_error = nullptr);
	// The timeout is per command and optional: a caller that needs a shorter
	// wait than the command's own (stopping a hung core) passes one.
	bool request(uint32_t p_command, const void *p_data, uint32_t p_size, int32_t &r_status,
			std::vector<uint8_t> &r_body, const timeval *p_timeout = nullptr);
	void set_short_io_timeout();
	// Reads last_error under its own lock: every caller in this class takes it.
	bool has_error() const;
	// The last tray the host reported, refreshed by get_disk_info().
	Dictionary tray();
	// A request whose STATUS_ERROR is turned into get_last_error(), so a caller
	// reads the host's own explanation of a refusal.
	bool request_ok(uint32_t p_command, const void *p_data, uint32_t p_size, std::vector<uint8_t> &r_body);
	void flush_input();
	void kill_host();
	void close_socket();
	void set_error(const std::string &p_error);

	void start_worker(LoadState p_state, const std::string &p_path);
	void run_load(LoadState p_state, std::string p_path);
	bool load_core_on_host(const std::string &p_path);
	bool load_game_on_host(const std::string &p_path);
	void finish_load(LoadState p_state);
	void join_worker();
	bool wait_for_load();

	// The client's shared state: the socket (one writer at a time, so a game
	// pushing the light gun once per frame from its own thread cannot
	// interleave a header with the load worker's payload), the pad state the
	// worker flushes, and the last error both threads touch. Recursive so a
	// request can send its message under the same lock. While a request holds it
	// (a save state, a restore, a disc swap, up to its own socket timeout) an
	// input frame is dropped instead of waiting: the next frame carries the state.
	mutable std::recursive_mutex socket_mutex;
	// The pad state a setter writes and the worker flushes: short, and never the
	// socket, so a game thread pushing input cannot wait behind a request.
	mutable std::mutex input_mutex;
	// The last tray the host reported, so the getters are not a round trip (and
	// cannot time out) when a HUD asks every frame. A Dictionary is refcounted,
	// so it has its own lock and is never read under the socket's.
	mutable std::mutex tray_mutex;
	Dictionary disk_info_cache;
	bool disk_info_known = false;
	// The tray can move without the client asking (a core closes it after the disc
	// stops spinning), so the cache is dropped every so many frames and the next
	// getter asks again.
	unsigned frames_since_tray_query = 0;
	// The last pointer and gun state, resent on the next frame when the socket
	// was busy with a request and the frame had to be dropped.
	godot_libretro_host::PointerState last_pointer = {};
	bool pointer_pending = false;
	godot_libretro_host::LightgunState last_lightgun = {};
	bool lightgun_pending = false;
	godot_libretro_host::SensorState last_sensor = {};
	bool sensor_pending = false;
	// Reading the last error must never wait for the socket: a HUD can ask for it
	// every frame while another thread saves state or swaps a disc.
	mutable std::mutex error_mutex;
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
