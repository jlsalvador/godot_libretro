#include "core_host_client.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/core/class_db.hpp>

using namespace godot;
using namespace godot_libretro_host;

namespace {
std::atomic<uint32_t> socket_counter{0};
}

CoreHostClient::~CoreHostClient() {
	stop();
}

void CoreHostClient::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_host_path", "path"), &CoreHostClient::set_host_path);
	ClassDB::bind_method(D_METHOD("set_system_directory", "path"), &CoreHostClient::set_system_directory);
	ClassDB::bind_method(D_METHOD("set_save_directory", "path"), &CoreHostClient::set_save_directory);
	ClassDB::bind_method(D_METHOD("load_core", "path"), &CoreHostClient::load_core);
	ClassDB::bind_method(D_METHOD("set_core_option", "key", "value"), &CoreHostClient::set_core_option);
	ClassDB::bind_method(D_METHOD("load_game", "path"), &CoreHostClient::load_game);
	ClassDB::bind_method(D_METHOD("run_frame"), &CoreHostClient::run_frame);
	ClassDB::bind_method(D_METHOD("stop"), &CoreHostClient::stop);
	ClassDB::bind_method(D_METHOD("is_alive"), &CoreHostClient::is_alive);
	ClassDB::bind_method(D_METHOD("is_core_loaded"), &CoreHostClient::is_core_loaded);
	ClassDB::bind_method(D_METHOD("is_game_loaded"), &CoreHostClient::is_game_loaded);
	ClassDB::bind_method(D_METHOD("get_video_frame"), &CoreHostClient::get_video_frame);
	ClassDB::bind_method(D_METHOD("get_audio_buffer"), &CoreHostClient::get_audio_buffer);
	ClassDB::bind_method(D_METHOD("get_video_width"), &CoreHostClient::get_video_width);
	ClassDB::bind_method(D_METHOD("get_video_height"), &CoreHostClient::get_video_height);
	ClassDB::bind_method(D_METHOD("get_video_frames_received"), &CoreHostClient::get_video_frames_received);
	ClassDB::bind_method(D_METHOD("get_frames_per_second"), &CoreHostClient::get_frames_per_second);
	ClassDB::bind_method(D_METHOD("get_audio_sample_rate"), &CoreHostClient::get_audio_sample_rate);
	ClassDB::bind_method(D_METHOD("set_joypad_button", "port", "button_id", "pressed"), &CoreHostClient::set_joypad_button);
	ClassDB::bind_method(D_METHOD("set_analog_axis", "port", "axis_id", "value"), &CoreHostClient::set_analog_axis);
	ClassDB::bind_method(D_METHOD("set_controller_port_device", "port", "device"), &CoreHostClient::set_controller_port_device);
	ClassDB::bind_method(D_METHOD("create_save_state"), &CoreHostClient::create_save_state);
	ClassDB::bind_method(D_METHOD("restore_save_state", "state"), &CoreHostClient::restore_save_state);
	ClassDB::bind_method(D_METHOD("get_rumble", "port"), &CoreHostClient::get_rumble);
	ClassDB::bind_method(D_METHOD("get_core_name"), &CoreHostClient::get_core_name);
	ClassDB::bind_method(D_METHOD("get_core_version"), &CoreHostClient::get_core_version);
	ClassDB::bind_method(D_METHOD("get_core_extensions"), &CoreHostClient::get_core_extensions);
	ClassDB::bind_method(D_METHOD("get_last_error"), &CoreHostClient::get_last_error);
}

void CoreHostClient::set_host_path(const String &p_path) {
	host_path = p_path.utf8().get_data();
}

void CoreHostClient::set_system_directory(const String &p_path) {
	system_directory = p_path.utf8().get_data();
}

void CoreHostClient::set_save_directory(const String &p_path) {
	save_directory = p_path.utf8().get_data();
}

void CoreHostClient::set_error(const std::string &p_error) {
	last_error = p_error;
}

std::string CoreHostClient::socket_path_for() {
	const uint32_t counter = socket_counter.fetch_add(1);
	return "/tmp/godot_libretro-host-" + std::to_string(getpid()) + "-" + std::to_string(counter) + ".sock";
}

bool CoreHostClient::spawn_host() {
	if (host_path.empty()) {
		// Transparent default: the addon's export plugin puts the host beside
		// the executable; an editor run has it in the addon tree.
		const String beside = String(OS::get_singleton()->get_executable_path().get_base_dir()).path_join("godot_libretro");
		if (FileAccess::file_exists(beside)) {
			host_path = beside.utf8().get_data();
		} else if (OS::get_singleton()->has_feature("editor")) {
			const String addon = ProjectSettings::get_singleton()->globalize_path(
					String("res://addons/godot_libretro/.bin/linux/")
							.path_join(Engine::get_singleton()->get_architecture_name())
							.path_join("godot_libretro"));
			if (FileAccess::file_exists(addon)) {
				host_path = addon.utf8().get_data();
			}
		}
	}
	if (host_path.empty()) {
		set_error("host path is empty");
		return false;
	}
	socket_path = socket_path_for();
	unlink(socket_path.c_str());
	child_pid = fork();
	if (child_pid < 0) {
		set_error("could not fork the core host");
		child_pid = -1;
		return false;
	}
	if (child_pid == 0) {
		const String log_directory = String(OS::get_singleton()->get_user_data_dir()).path_join("logs");
		DirAccess::make_dir_recursive_absolute(log_directory);
		const String log_path = log_directory.path_join("godot_libretro.log");
		execl(host_path.c_str(), host_path.c_str(), "--socket", socket_path.c_str(),
				"--system-dir", system_directory.c_str(), "--save-dir", save_directory.c_str(),
				"--log-file", log_path.utf8().get_data(), static_cast<char *>(nullptr));
		_exit(127);
	}
	return true;
}

bool CoreHostClient::connect_host() {
	for (int attempt = 0; attempt < 50; attempt++) {
		if (child_pid > 0) {
			int status = 0;
			if (waitpid(child_pid, &status, WNOHANG) == child_pid) {
				child_pid = -1;
				set_error("the core host exited before connecting");
				return false;
			}
		}
		const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) {
			set_error("could not create the host socket");
			return false;
		}
		sockaddr_un address = {};
		address.sun_family = AF_UNIX;
		strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
		if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0) {
			socket_fd = fd;
			timeval timeout = { 2, 0 };
			setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
			setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
			connected = true;
			return true;
		}
		::close(fd);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	set_error("could not connect to the core host");
	return false;
}

bool CoreHostClient::send_message(uint32_t p_command, const void *p_data, uint32_t p_size) {
	if (!connected || socket_fd < 0) {
		return false;
	}
	const Message message = { p_command, p_size };
	auto write_all = [&](const void *data, size_t size) {
		const auto *bytes = static_cast<const uint8_t *>(data);
		while (size > 0) {
			const ssize_t written = ::write(socket_fd, bytes, size);
			if (written <= 0) {
				return false;
			}
			bytes += written;
			size -= static_cast<size_t>(written);
		}
		return true;
	};
	if (!write_all(&message, sizeof(message))) {
		return false;
	}
	return p_size == 0 || write_all(p_data, p_size);
}

bool CoreHostClient::request(uint32_t p_command, const void *p_data, uint32_t p_size, int32_t &r_status, std::vector<uint8_t> &r_body) {
	if (!send_message(p_command, p_data, p_size)) {
		set_error("the core host connection is closed");
		connected = false;
		return false;
	}
	auto read_all = [&](void *data, size_t size) {
		auto *bytes = static_cast<uint8_t *>(data);
		while (size > 0) {
			const ssize_t got = ::read(socket_fd, bytes, size);
			if (got <= 0) {
				return false;
			}
			bytes += got;
			size -= static_cast<size_t>(got);
		}
		return true;
	};
	Reply reply = {};
	if (!read_all(&reply, sizeof(reply))) {
		set_error("the core host did not answer");
		connected = false;
		return false;
	}
	r_body.resize(reply.size);
	if (reply.size > 0 && !read_all(r_body.data(), r_body.size())) {
		set_error("the core host reply was truncated");
		connected = false;
		return false;
	}
	r_status = reply.status;
	return true;
}

void CoreHostClient::flush_input() {
	if (!input_dirty || !connected) {
		return;
	}
	input_dirty = false;
	send_message(CMD_INPUT, &input, sizeof(input));
}

bool CoreHostClient::load_core(const String &p_path) {
	stop();
	last_error.clear();
	core_name.clear();
	core_version.clear();
	core_extensions.clear();
	if (!spawn_host() || !connect_host()) {
		return false;
	}
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_HELLO, nullptr, 0, status, body) || status != STATUS_OK) {
		set_error("the core host rejected the protocol");
		stop();
		return false;
	}
	const std::string path = p_path.utf8().get_data();
	if (!request(CMD_LOAD_CORE, path.data(), static_cast<uint32_t>(path.size()), status, body) || status != STATUS_OK) {
		if (last_error.empty()) {
			set_error(body.empty() ? "could not load the core" : std::string(reinterpret_cast<char *>(body.data()), body.size()));
		}
		stop();
		return false;
	}
	size_t first = 0;
	std::string fields[3];
	const std::string info(reinterpret_cast<char *>(body.data()), body.size());
	for (int index = 0; index < 3 && first <= info.size(); index++) {
		const size_t split = info.find('\0', first);
		if (split == std::string::npos) {
			fields[index] = info.substr(first);
			break;
		}
		fields[index] = info.substr(first, split - first);
		first = split + 1;
	}
	core_name = fields[0];
	core_version = fields[1];
	core_extensions = fields[2];
	for (const auto &option : pending_options) {
		const std::string payload = option.first + '\0' + option.second;
		request(CMD_SET_OPTION, payload.data(), static_cast<uint32_t>(payload.size()), status, body);
	}
	pending_options.clear();
	core_loaded = true;
	return true;
}

void CoreHostClient::set_core_option(const String &p_key, const String &p_value) {
	const std::string key = p_key.utf8().get_data();
	const std::string value = p_value.utf8().get_data();
	if (key.empty()) {
		return;
	}
	if (!connected) {
		pending_options.emplace_back(key, value);
		return;
	}
	const std::string payload = key + '\0' + value;
	int32_t status = 0;
	std::vector<uint8_t> body;
	request(CMD_SET_OPTION, payload.data(), static_cast<uint32_t>(payload.size()), status, body);
}

bool CoreHostClient::load_game(const String &p_path) {
	if (!core_loaded || !connected) {
		set_error("load a core before loading content");
		return false;
	}
	flush_input();
	const std::string path = p_path.utf8().get_data();
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_LOAD_GAME, path.data(), static_cast<uint32_t>(path.size()), status, body) || status != STATUS_OK) {
		if (last_error.empty()) {
			set_error(body.empty() ? "the core rejected the content" : std::string(reinterpret_cast<char *>(body.data()), body.size()));
		}
		return false;
	}
	CoreInfo info = {};
	if (body.size() == sizeof(info)) {
		memcpy(&info, body.data(), sizeof(info));
		frames_per_second = info.frames_per_second > 0.0 ? info.frames_per_second : 60.0;
		audio_sample_rate = info.audio_sample_rate > 0.0 ? info.audio_sample_rate : 48000.0;
		video_width = info.width;
		video_height = info.height;
	}
	game_loaded = true;
	return true;
}

void CoreHostClient::run_frame() {
	flush_input();
}

void CoreHostClient::stop() {
	if (connected) {
		// A core can hang in its own teardown; do not block the game for the
		// generic socket timeout, give it a short grace period and kill it.
		timeval previous = {};
		socklen_t length = sizeof(previous);
		getsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &previous, &length);
		timeval grace = { 0, 750000 };
		setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &grace, sizeof(grace));
		int32_t status = 0;
		std::vector<uint8_t> body;
		request(CMD_STOP, nullptr, 0, status, body);
		if (socket_fd >= 0) {
			setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &previous, sizeof(previous));
		}
	}
	close_socket();
	kill_host();
	if (!socket_path.empty()) {
		unlink(socket_path.c_str());
	}
	socket_path.clear();
	connected = false;
	core_loaded = false;
	game_loaded = false;
}

void CoreHostClient::close_socket() {
	if (socket_fd >= 0) {
		::close(socket_fd);
		socket_fd = -1;
	}
	connected = false;
}

void CoreHostClient::kill_host() {
	if (child_pid <= 0) {
		return;
	}
	kill(child_pid, SIGKILL);
	int status = 0;
	for (int attempt = 0; attempt < 20; attempt++) {
		const pid_t result = waitpid(child_pid, &status, WNOHANG);
		if (result == child_pid || (result < 0 && errno == ECHILD)) {
			child_pid = -1;
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	waitpid(child_pid, &status, 0);
	child_pid = -1;
}

bool CoreHostClient::is_alive() {
	if (child_pid <= 0) {
		return false;
	}
	int status = 0;
	const pid_t result = waitpid(child_pid, &status, WNOHANG);
	if (result == child_pid || (result < 0 && errno == ECHILD)) {
		child_pid = -1;
		connected = false;
		game_loaded = false;
		if (last_error.empty()) {
			set_error("the core host stopped");
		}
		return false;
	}
	return connected;
}

bool CoreHostClient::is_core_loaded() const {
	return core_loaded;
}

bool CoreHostClient::is_game_loaded() const {
	return game_loaded;
}

PackedByteArray CoreHostClient::get_video_frame() {
	PackedByteArray result;
	if (!game_loaded || !connected) {
		return result;
	}
	flush_input();
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_FRAME, nullptr, 0, status, body) || status != STATUS_OK) {
		return result;
	}
	struct FrameHeader {
		uint32_t frame_id;
		uint32_t width;
		uint32_t height;
	} header = {};
	if (body.size() < sizeof(header)) {
		return result;
	}
	memcpy(&header, body.data(), sizeof(header));
	frame_id = header.frame_id;
	video_width = header.width;
	video_height = header.height;
	const size_t pixels = body.size() - sizeof(header);
	if (pixels == 0) {
		return result;
	}
	result.resize(static_cast<int64_t>(pixels));
	memcpy(result.ptrw(), body.data() + sizeof(header), pixels);
	return result;
}

PackedVector2Array CoreHostClient::get_audio_buffer() {
	PackedVector2Array result;
	if (!game_loaded || !connected) {
		return result;
	}
	flush_input();
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_AUDIO, nullptr, 0, status, body) || status != STATUS_OK) {
		return result;
	}
	const size_t frames = body.size() / (2 * sizeof(int16_t));
	result.resize(static_cast<int64_t>(frames));
	Vector2 *output = result.ptrw();
	const auto *samples = reinterpret_cast<const int16_t *>(body.data());
	for (size_t index = 0; index < frames; index++) {
		output[index] = Vector2(
				static_cast<float>(samples[index * 2]) / 32768.0f,
				static_cast<float>(samples[index * 2 + 1]) / 32768.0f);
	}
	return result;
}

unsigned CoreHostClient::get_video_width() const {
	return video_width;
}

unsigned CoreHostClient::get_video_height() const {
	return video_height;
}

unsigned CoreHostClient::get_video_frames_received() {
	if (!game_loaded || !connected) {
		return frame_id;
	}
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (request(CMD_GET_INFO, nullptr, 0, status, body) && status == STATUS_OK && body.size() == sizeof(CoreInfo)) {
		CoreInfo info = {};
		memcpy(&info, body.data(), sizeof(info));
		frame_id = info.frame_id;
		video_width = info.width;
		video_height = info.height;
	}
	return frame_id;
}

double CoreHostClient::get_frames_per_second() const {
	return frames_per_second;
}

double CoreHostClient::get_audio_sample_rate() const {
	return audio_sample_rate;
}

bool CoreHostClient::set_joypad_button(int p_port, int p_button_id, bool p_pressed) {
	if (p_port < 0 || p_port >= 4 || p_button_id < 0 || p_button_id >= 16) {
		return false;
	}
	if (p_pressed) {
		input.buttons[p_port] |= 1u << p_button_id;
	} else {
		input.buttons[p_port] &= ~(1u << p_button_id);
	}
	input_dirty = true;
	return true;
}

bool CoreHostClient::set_analog_axis(int p_port, int p_axis_id, float p_value) {
	if (p_port < 0 || p_port >= 4 || p_axis_id < 0 || p_axis_id >= 4) {
		return false;
	}
	const float clamped = p_value < -1.0f ? -1.0f : (p_value > 1.0f ? 1.0f : p_value);
	input.axes[p_port][p_axis_id] = static_cast<int16_t>(clamped * 32767.0f);
	input_dirty = true;
	return true;
}

bool CoreHostClient::set_controller_port_device(int p_port, unsigned p_device) {
	if (!connected) {
		return false;
	}
	const PortDevice request_data = { static_cast<uint32_t>(p_port), static_cast<uint32_t>(p_device) };
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_SET_PORT_DEVICE, &request_data, sizeof(request_data), status, body) || status != STATUS_OK) {
		return false;
	}
	return true;
}

PackedByteArray CoreHostClient::create_save_state() {
	PackedByteArray result;
	if (!game_loaded || !connected) {
		return result;
	}
	flush_input();
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_SAVE_STATE, nullptr, 0, status, body) || status != STATUS_OK) {
		if (last_error.empty() && !body.empty()) {
			set_error(std::string(reinterpret_cast<char *>(body.data()), body.size()));
		}
		return result;
	}
	result.resize(static_cast<int64_t>(body.size()));
	if (!body.empty()) {
		memcpy(result.ptrw(), body.data(), body.size());
	}
	return result;
}

bool CoreHostClient::restore_save_state(const PackedByteArray &p_state) {
	if (!game_loaded || !connected) {
		return false;
	}
	flush_input();
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_RESTORE_STATE, p_state.ptr(), static_cast<uint32_t>(p_state.size()), status, body) || status != STATUS_OK) {
		return false;
	}
	return true;
}

Vector2 CoreHostClient::get_rumble(int p_port) {
	if (p_port < 0 || p_port >= 4 || !connected) {
		return Vector2();
	}
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_RUMBLE, nullptr, 0, status, body) || status != STATUS_OK || body.size() != sizeof(RumbleState)) {
		return Vector2();
	}
	RumbleState rumble = {};
	memcpy(&rumble, body.data(), sizeof(rumble));
	return Vector2(static_cast<float>(rumble.strong[p_port]) / 65535.0f,
			static_cast<float>(rumble.weak[p_port]) / 65535.0f);
}

String CoreHostClient::get_core_name() const {
	return String(core_name.c_str());
}

String CoreHostClient::get_core_version() const {
	return String(core_version.c_str());
}

String CoreHostClient::get_core_extensions() const {
	return String(core_extensions.c_str());
}

String CoreHostClient::get_last_error() const {
	return String(last_error.c_str());
}
