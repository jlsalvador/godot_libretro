#pragma once

#include <cstdint>
#include <string>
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
class CoreHostClient : public RefCounted {
	GDCLASS(CoreHostClient, RefCounted)

public:
	CoreHostClient() = default;
	~CoreHostClient();

	void set_host_path(const String &p_path);
	void set_system_directory(const String &p_path);
	void set_save_directory(const String &p_path);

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
	bool set_controller_port_device(int p_port, unsigned p_device);

	PackedByteArray create_save_state();
	bool restore_save_state(const PackedByteArray &p_state);

	Vector2 get_rumble(int p_port);
	String get_core_name() const;
	String get_core_version() const;
	String get_core_extensions() const;
	String get_last_error() const;

protected:
	static void _bind_methods();

private:
	bool spawn_host();
	bool connect_host();
	bool send_message(uint32_t p_command, const void *p_data, uint32_t p_size);
	bool request(uint32_t p_command, const void *p_data, uint32_t p_size, int32_t &r_status, std::vector<uint8_t> &r_body);
	void flush_input();
	void kill_host();
	void close_socket();
	void set_error(const std::string &p_error);
	std::string socket_path_for();

	std::string host_path;
	std::string system_directory = ".";
	std::string save_directory = ".";
	std::string socket_path;
	int socket_fd = -1;
	int child_pid = -1;
	bool connected = false;
	bool core_loaded = false;
	bool game_loaded = false;
	std::string core_name;
	std::string core_version;
	std::string core_extensions;
	std::string last_error;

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
