#include "core_host_client.h"

#include "input_buttons.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#if defined(__linux__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/core/class_db.hpp>

using namespace godot;
using namespace godot_libretro_host;

extern char **environ;

namespace {
// The host reads and writes the child end of the socketpair the client
// creates before spawning: no path, no bind, no listen, no connect to poll.
constexpr int HOST_FD = 3;

#if defined(GODOT_LIBRETRO_HOST_BLOB)
extern "C" {
// The frontend the extension carries, linked as read-only data by SConstruct.
extern const unsigned char godot_libretro_host_blob_start[];
extern const unsigned char godot_libretro_host_blob_end[];
}

// The embedded frontend. Empty when the extension was built without one.
struct HostImage {
	const unsigned char *data = nullptr;
	size_t size = 0;
};

HostImage embedded_host_image() {
	HostImage image;
	image.data = godot_libretro_host_blob_start;
	image.size = static_cast<size_t>(godot_libretro_host_blob_end - godot_libretro_host_blob_start);
	if (image.size == 0) {
		image.data = nullptr;
	}
	return image;
}

bool write_image(int p_fd, const HostImage &p_image) {
	size_t written = 0;
	while (written < p_image.size) {
		const ssize_t chunk = write(p_fd, p_image.data + written, p_image.size - written);
		if (chunk < 0 && errno == EINTR) {
			continue;
		}
		if (chunk <= 0) {
			return false;
		}
		written += static_cast<size_t>(chunk);
	}
	return true;
}

// The image in an anonymous RAM file: nothing reaches the filesystem, and it
// lives exactly as long as the host running it. GODOT_LIBRETRO_HOST_FILE=1
// skips it, which is how the tests cover the file path below.
std::string host_image_in_memory(const HostImage &p_image, int &r_fd) {
#if defined(__linux__) && defined(SYS_memfd_create)
	if (p_image.data == nullptr || OS::get_singleton()->has_environment("GODOT_LIBRETRO_HOST_FILE")) {
		return std::string();
	}
	// Not MFD_CLOEXEC: the kernel resolves /proc/self/fd/N while executing the
	// image, so the descriptor has to outlive the spawn in the child. The host
	// closes whatever the game left open as soon as it starts.
	const int fd = static_cast<int>(syscall(SYS_memfd_create, "godot_libretro-host", 0));
	if (fd < 0) {
		return std::string();
	}
	if (!write_image(fd, p_image)) {
		close(fd);
		return std::string();
	}
	r_fd = fd;
	char proc_path[64];
	std::snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
	return std::string(proc_path);
#else
	(void)p_image;
	(void)r_fd;
	return std::string();
#endif
}

// The same image as a file in the user data directory, for a kernel or a
// sandbox that refuses to execute an anonymous file. The caller removes it as
// soon as the host runs: the image is mapped by then.
std::string host_image_in_file(const HostImage &p_image) {
	if (p_image.data == nullptr) {
		return std::string();
	}
	static std::atomic<unsigned> counter{0};
	const String directory = String(OS::get_singleton()->get_user_data_dir()).path_join("host");
	DirAccess::make_dir_recursive_absolute(directory);
	const CharString directory_utf8 = directory.utf8();
	char path[4096];
	// O_EXCL against a name of its own: a leftover from a killed game must not
	// be adopted, and a stale name only costs another attempt.
	int fd = -1;
	for (int attempt = 0; attempt < 8 && fd < 0; attempt++) {
		const int length = std::snprintf(path, sizeof(path), "%s/godot_libretro.%d.%u",
				directory_utf8.get_data(), static_cast<int>(getpid()), counter.fetch_add(1));
		if (length <= 0 || static_cast<size_t>(length) >= sizeof(path)) {
			return std::string();
		}
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
	}
	if (fd < 0) {
		return std::string();
	}
	if (!write_image(fd, p_image)) {
		close(fd);
		unlink(path);
		return std::string();
	}
	close(fd);
	return std::string(path);
}
#else
// A build without the embedded frontend: the client starts the host from a file.
struct HostImage {
	const unsigned char *data = nullptr;
	size_t size = 0;
};

HostImage embedded_host_image() {
	return HostImage();
}

std::string host_image_in_memory(const HostImage &p_image, int &r_fd) {
	(void)p_image;
	(void)r_fd;
	return std::string();
}

std::string host_image_in_file(const HostImage &p_image) {
	(void)p_image;
	return std::string();
}
#endif
}

CoreHostClient::~CoreHostClient() {
	stop();
}

void CoreHostClient::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_host_path", "path"), &CoreHostClient::set_host_path);
	ClassDB::bind_method(D_METHOD("set_system_directory", "path"), &CoreHostClient::set_system_directory);
	ClassDB::bind_method(D_METHOD("set_save_directory", "path"), &CoreHostClient::set_save_directory);
	ClassDB::bind_method(D_METHOD("begin_load", "path"), &CoreHostClient::begin_load);
	ClassDB::bind_method(D_METHOD("begin_load_game", "path"), &CoreHostClient::begin_load_game);
	ClassDB::bind_method(D_METHOD("get_load_state"), &CoreHostClient::get_load_state);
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
	ClassDB::bind_method(D_METHOD("set_sensor", "port", "accel", "gyro"), &CoreHostClient::set_sensor);
	ClassDB::bind_method(D_METHOD("set_pointer", "port", "position", "pressed"), &CoreHostClient::set_pointer);
	ClassDB::bind_method(D_METHOD("set_lightgun", "port", "position", "buttons"), &CoreHostClient::set_lightgun);
	ClassDB::bind_method(D_METHOD("set_controller_port_device", "port", "device"), &CoreHostClient::set_controller_port_device);
	ClassDB::bind_method(D_METHOD("has_disk_control"), &CoreHostClient::has_disk_control);
	ClassDB::bind_method(D_METHOD("set_disk_ejected", "ejected"), &CoreHostClient::set_disk_ejected);
	ClassDB::bind_method(D_METHOD("is_disk_ejected"), &CoreHostClient::is_disk_ejected);
	ClassDB::bind_method(D_METHOD("get_disk_index"), &CoreHostClient::get_disk_index);
	ClassDB::bind_method(D_METHOD("get_disk_count"), &CoreHostClient::get_disk_count);
	ClassDB::bind_method(D_METHOD("set_disk_index", "index"), &CoreHostClient::set_disk_index);
	ClassDB::bind_method(D_METHOD("get_disk_info"), &CoreHostClient::get_disk_info);
	ClassDB::bind_method(D_METHOD("replace_disk", "path"), &CoreHostClient::replace_disk);
	ClassDB::bind_method(D_METHOD("create_save_state"), &CoreHostClient::create_save_state);
	ClassDB::bind_method(D_METHOD("restore_save_state", "state"), &CoreHostClient::restore_save_state);
	ClassDB::bind_method(D_METHOD("get_rumble", "port"), &CoreHostClient::get_rumble);
	ClassDB::bind_method(D_METHOD("get_core_name"), &CoreHostClient::get_core_name);
	ClassDB::bind_method(D_METHOD("get_core_version"), &CoreHostClient::get_core_version);
	ClassDB::bind_method(D_METHOD("get_core_extensions"), &CoreHostClient::get_core_extensions);
	ClassDB::bind_method(D_METHOD("get_core_options"), &CoreHostClient::get_core_options);
	ClassDB::bind_method(D_METHOD("get_port_devices", "port"), &CoreHostClient::get_port_devices);
	ClassDB::bind_method(D_METHOD("get_last_error"), &CoreHostClient::get_last_error);
	ClassDB::bind_method(D_METHOD("_emit_load_finished"), &CoreHostClient::_emit_load_finished);
	ADD_SIGNAL(MethodInfo("load_finished", PropertyInfo(Variant::BOOL, "ok")));
	BIND_CONSTANT(LOAD_IDLE);
	BIND_CONSTANT(LOAD_CORE);
	BIND_CONSTANT(LOAD_GAME);
	BIND_CONSTANT(LOAD_READY);
	BIND_CONSTANT(LOAD_FAILED);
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
	std::lock_guard<std::mutex> error_lock(error_mutex);
	last_error = p_error;
}

bool CoreHostClient::resolve_host_path() {
	if (!host_path.empty()) {
		return true;
	}
	// Where a build without the embedded frontend finds one: a host the
	// caller placed beside the executable, or the copy the addon tree holds.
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
	if (host_path.empty()) {
		set_error("host path is empty");
		return false;
	}
	return true;
}

bool CoreHostClient::spawn_host() {
	int fds[2] = { -1, -1 };
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
		set_error("could not create the host socket");
		return false;
	}
	const String log_directory = String(OS::get_singleton()->get_user_data_dir()).path_join("logs");
	DirAccess::make_dir_recursive_absolute(log_directory);
	const String log_path = log_directory.path_join("godot_libretro.log");

	// posix_spawn, not fork: the child execs at once, so copying this
	// process's page tables first would only add tens of milliseconds to a
	// start nobody is waiting for.
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	if (fds[1] != HOST_FD) {
		posix_spawn_file_actions_adddup2(&actions, fds[1], HOST_FD);
		posix_spawn_file_actions_addclose(&actions, fds[1]);
	}
	// dup2 already closed whatever sat on HOST_FD in the child; closing it
	// again here would close the descriptor we just placed there.
	if (fds[0] != HOST_FD) {
		posix_spawn_file_actions_addclose(&actions, fds[0]);
	}
	const std::string fd = std::to_string(HOST_FD);
	const CharString log_utf8 = log_path.utf8();
	char *argv[] = {
		const_cast<char *>("godot_libretro"),
		const_cast<char *>("--fd"), const_cast<char *>(fd.c_str()),
		const_cast<char *>("--system-dir"), const_cast<char *>(system_directory.c_str()),
		const_cast<char *>("--save-dir"), const_cast<char *>(save_directory.c_str()),
		const_cast<char *>("--log-file"), const_cast<char *>(log_utf8.get_data()),
		nullptr,
	};
	// Every way of starting the same frontend, in order: the file the caller
	// named, the image this extension carries (from an anonymous RAM file, then
	// written out for a kernel that refuses those), and the file lookups.
	pid_t pid = -1;
	int error = ENOENT;
	auto spawn_from = [&](const std::string &p_image_path) {
		error = posix_spawn(&pid, p_image_path.c_str(), &actions, nullptr, argv, environ);
		return error == 0;
	};

	bool started = false;
	int image_fd = -1;
	std::string image_file;
	if (!host_path.empty()) {
		started = spawn_from(host_path);
	} else {
		const HostImage image = embedded_host_image();
		if (image.data != nullptr) {
			const std::string in_memory = host_image_in_memory(image, image_fd);
			if (!in_memory.empty()) {
				started = spawn_from(in_memory);
			}
			if (!started) {
				image_file = host_image_in_file(image);
				if (!image_file.empty()) {
					started = spawn_from(image_file);
				}
			}
		}
		if (!started) {
			started = resolve_host_path() && spawn_from(host_path);
		}
	}
	posix_spawn_file_actions_destroy(&actions);
	if (image_fd >= 0) {
		// The child kept its own descriptor, so the image outlives this one.
		close(image_fd);
	}
	if (!image_file.empty()) {
		// The host has its image mapped and cannot be restarted from it: the
		// file was only a way past a kernel that refuses anonymous ones.
		unlink(image_file.c_str());
	}
	if (!started) {
		close(fds[0]);
		close(fds[1]);
		set_error("could not spawn the core host: " + std::string(strerror(error)));
		return false;
	}
	close(fds[1]);
	{
		std::lock_guard<std::mutex> lock(host_mutex);
		child_pid = pid;
	}
	{
		std::lock_guard<std::recursive_mutex> io_lock(socket_mutex);
		socket_fd = fds[0];
	}
	timeval timeout = { 2, 0 };
	setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	connected = true;
	return true;
}

bool CoreHostClient::send_message(uint32_t p_command, const void *p_data, uint32_t p_size) {
	// A frame of input must never wait for a save state or a disc swap: with the
	// socket busy this frame is dropped and the next one carries the state. A
	// request already owns the lock on this thread, so its send always proceeds.
	std::unique_lock<std::recursive_mutex> io_lock(socket_mutex, std::try_to_lock);
	if (!io_lock.owns_lock()) {
		return false;
	}
	if (!connected || socket_fd < 0) {
		return false;
	}
	if (p_size > MAX_MESSAGE_SIZE) {
		// Refuse before writing the header: a half-sent message would make
		// the host drop the connection.
		set_error("the message is too large for the core host");
		return false;
	}
	const Message message = { p_command, p_size };
	auto write_all = [&](const void *data, size_t size) {
		const auto *bytes = static_cast<const uint8_t *>(data);
		while (size > 0) {
			// MSG_NOSIGNAL: a host that died (a core crash) must fail the
			// request, never kill the game with SIGPIPE.
			const ssize_t written = ::send(socket_fd, bytes, size, MSG_NOSIGNAL);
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

bool CoreHostClient::request(uint32_t p_command, const void *p_data, uint32_t p_size, int32_t &r_status,
		std::vector<uint8_t> &r_body, const timeval *p_timeout) {
	std::lock_guard<std::recursive_mutex> io_lock(socket_mutex);
	// A save state can be over a hundred megabytes (a disc-based core's
	// state measured 116 MB) and the core needs seconds to serialize or
	// restore it: the generic two-second socket timeout would abandon a
	// request that is still running. The tray commands go through the same
	// wait: opening the tray is where a core spins its disc down, inserting one
	// makes it spin up and a swap opens a new image, which a slow card makes as
	// slow as a state.
	const bool bulk = p_command == CMD_SAVE_STATE || p_command == CMD_RESTORE_STATE
			|| p_command == CMD_SET_DISK_EJECTED || p_command == CMD_SET_DISK_INDEX
			|| p_command == CMD_REPLACE_DISK;
	const timeval io_timeout = p_timeout ? *p_timeout : (bulk ? timeval{ 30, 0 } : timeval{ 2, 0 });
	setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout));
	setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout));
	if (!send_message(p_command, p_data, p_size)) {
		if (!has_error()) {
			set_error("the core host connection is closed");
		}
		connected = false;
		set_short_io_timeout();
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
		if (!has_error()) {
			set_error("the core host did not answer");
		}
		connected = false;
		set_short_io_timeout();
		return false;
	}
	r_body.resize(reply.size);
	if (reply.size > 0 && !read_all(r_body.data(), r_body.size())) {
		set_error("the core host reply was truncated");
		connected = false;
		set_short_io_timeout();
		return false;
	}
	r_status = reply.status;
	set_short_io_timeout();
	return true;
}

void CoreHostClient::set_short_io_timeout() {
	if (socket_fd < 0) {
		return;
	}
	const timeval io_timeout = { 2, 0 };
	setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout));
	setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout));
}

void CoreHostClient::flush_input() {
	// The sends happen with the pad lock held: a setter that runs in between would
	// send a newer state first and this snapshot would then overwrite it. The
	// socket send never blocks (it drops the frame when the socket is busy), so
	// holding the lock costs nothing a game thread would notice.
	std::lock_guard<std::mutex> input_lock(input_mutex);
	if (!connected) {
		return;
	}
	if (input_dirty) {
		input_dirty = false;
		if (!send_message(CMD_INPUT, &input, sizeof(input))) {
			// The socket was busy with a request, so this frame never went out: keep
			// the state pending, or a press made during a save state or a disc swap
			// would be lost for good.
			input_dirty = true;
		}
	}
	if (pointer_pending) {
		pointer_pending = !send_message(CMD_POINTER, &last_pointer, sizeof(last_pointer));
	}
	if (lightgun_pending) {
		lightgun_pending = !send_message(CMD_LIGHTGUN, &last_lightgun, sizeof(last_lightgun));
	}
	if (sensor_pending) {
		sensor_pending = !send_message(CMD_SENSOR, &last_sensor, sizeof(last_sensor));
	}
}

void CoreHostClient::start_worker(LoadState p_state, const std::string &p_path) {
	load_cancelled.store(false);
	load_state.store(p_state);
	worker = std::thread(&CoreHostClient::run_load, this, p_state, p_path);
}

void CoreHostClient::run_load(LoadState p_state, std::string p_path) {
	bool ok = false;
	if (p_state == LOAD_CORE) {
		// The spawn waits for exec, and a cold binary or a fork of a large
		// game process can take tens of milliseconds: it belongs here, never
		// on the frame the game is drawing.
		ok = spawn_host();
		if (ok && load_cancelled.load()) {
			set_error("the load was cancelled");
			ok = false;
		}
		if (ok) {
			ok = load_core_on_host(p_path);
		}
	} else {
		ok = load_game_on_host(p_path);
	}
	finish_load(ok ? LOAD_READY : LOAD_FAILED);
}

void CoreHostClient::finish_load(LoadState p_state) {
	{
		std::lock_guard<std::mutex> lock(worker_mutex);
		load_state.store(p_state);
	}
	worker_cv.notify_all();
	// The signal must reach the game on its own thread; emitting it here
	// would run every handler on this worker.
	call_deferred("_emit_load_finished");
}

void CoreHostClient::_emit_load_finished() {
	emit_signal("load_finished", load_state.load() == LOAD_READY);
}

int CoreHostClient::get_load_state() const {
	return static_cast<int>(load_state.load());
}

void CoreHostClient::join_worker() {
	if (worker.joinable()) {
		worker.join();
	}
}

bool CoreHostClient::wait_for_load() {
	std::unique_lock<std::mutex> lock(worker_mutex);
	worker_cv.wait(lock, [this] {
		const LoadState state = load_state.load();
		return state == LOAD_READY || state == LOAD_FAILED || state == LOAD_IDLE;
	});
	lock.unlock();
	join_worker();
	return load_state.load() == LOAD_READY;
}

bool CoreHostClient::load_core_on_host(const std::string &p_path) {
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_HELLO, nullptr, 0, status, body) || status != STATUS_OK) {
		if (!has_error()) {
			set_error("the core host rejected the protocol");
		}
		return false;
	}
	// A host binary from another build (set_host_path points at a file outside
	// the extension) speaks whatever version it was built with: refuse it here
	// instead of letting an unknown command fail much later.
	uint32_t host_version = 0;
	if (body.size() == sizeof(host_version)) {
		memcpy(&host_version, body.data(), sizeof(host_version));
	}
	if (host_version != PROTOCOL_VERSION) {
		set_error("The core host speaks protocol version " + std::to_string(host_version)
				+ ", this extension needs " + std::to_string(PROTOCOL_VERSION) + ".");
		// Nothing else will be sent to it: drop the connection and the child so a
		// retry starts clean instead of overwriting a live descriptor.
		close_socket();
		kill_host();
		connected = false;
		return false;
	}
	if (!request(CMD_LOAD_CORE, p_path.data(), static_cast<uint32_t>(p_path.size()), status, body) || status != STATUS_OK) {
		if (!has_error()) {
			set_error(body.empty() ? "could not load the core" : std::string(reinterpret_cast<char *>(body.data()), body.size()));
		}
		return false;
	}
	size_t first = 0;
	std::string fields[3];
	const std::string info = body.empty() ? std::string()
			: std::string(reinterpret_cast<char *>(body.data()), body.size());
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

bool CoreHostClient::load_game_on_host(const std::string &p_path) {
	if (!core_loaded || !connected) {
		set_error("load a core before loading content");
		return false;
	}
	flush_input();
	// A core that installs the disk-control interface while loading the game has
	// none before it: forget whatever the previous answer was.
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_cache = Dictionary();
		disk_info_known = false;
	}
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_LOAD_GAME, p_path.data(), static_cast<uint32_t>(p_path.size()), status, body) || status != STATUS_OK) {
		if (!has_error()) {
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

bool CoreHostClient::begin_load(const String &p_path) {
	stop();
	set_error(std::string());
	core_name.clear();
	core_version.clear();
	core_extensions.clear();
	start_worker(LOAD_CORE, p_path.utf8().get_data());
	return true;
}

bool CoreHostClient::begin_load_game(const String &p_path) {
	if (!core_loaded || !connected) {
		set_error("load a core before loading content");
		return false;
	}
	if (worker.joinable()) {
		join_worker();
	}
	if (load_state.load() != LOAD_READY && load_state.load() != LOAD_IDLE) {
		set_error("a load is already running");
		return false;
	}
	start_worker(LOAD_GAME, p_path.utf8().get_data());
	return true;
}

bool CoreHostClient::load_core(const String &p_path) {
	if (!begin_load(p_path)) {
		return false;
	}
	if (wait_for_load()) {
		return true;
	}
	stop();
	return false;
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
	if (!begin_load_game(p_path)) {
		return false;
	}
	return wait_for_load();
}

void CoreHostClient::run_frame() {
	// A core can move the tray by itself; refresh what a HUD reads at half a
	// second, cheaply, by dropping the cache instead of asking every frame.
	if (++frames_since_tray_query >= 30) {
		frames_since_tray_query = 0;
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_known = false;
	}
	flush_input();
}

void CoreHostClient::stop() {
	const bool loading = worker.joinable();
	if (loading) {
		// The worker may be blocked on a request; killing the host breaks it
		// and the load reports failure at once.
		load_cancelled.store(true);
		std::lock_guard<std::mutex> lock(host_mutex);
		if (child_pid > 0) {
			kill(child_pid, SIGKILL);
		}
	}
	join_worker();
	load_state.store(LOAD_IDLE);
	if (!loading && connected && game_loaded) {
		// A core can hang in its own teardown; do not block the game for the
		// generic socket timeout, give it a short grace period and kill it. The
		// grace is passed to the request, which is the call that owns the socket
		// timeout. Another thread may be mid-request: rather than wait for its
		// timeout, skip the graceful stop and let the kill below break it.
		std::unique_lock<std::recursive_mutex> io_lock(socket_mutex, std::try_to_lock);
		if (io_lock.owns_lock()) {
			int32_t status = 0;
			std::vector<uint8_t> body;
			const timeval grace = { 0, 750000 };
			request(CMD_STOP, nullptr, 0, status, body, &grace);
		}
	}
	// Kill before closing: a reader blocked on the socket gets EOF at once
	// instead of waiting out a request that will never be answered.
	kill_host();
	close_socket();
	connected = false;
	core_loaded = false;
	game_loaded = false;
	// The tray belonged to the core that just stopped: asking again is the only
	// honest answer for the next one.
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_cache = Dictionary();
		disk_info_known = false;
	}
}

void CoreHostClient::close_socket() {
	std::lock_guard<std::recursive_mutex> io_lock(socket_mutex);
	// Every disconnect passes here: the tray belonged to the host that is gone.
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_cache = Dictionary();
		disk_info_known = false;
	}
	if (socket_fd >= 0) {
		::close(socket_fd);
		socket_fd = -1;
	}
	connected = false;
}

void CoreHostClient::kill_host() {
	std::lock_guard<std::mutex> host_lock(host_mutex);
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
	std::lock_guard<std::mutex> host_lock(host_mutex);
	if (child_pid <= 0) {
		return false;
	}
	int status = 0;
	const pid_t result = waitpid(child_pid, &status, WNOHANG);
	if (result == child_pid || (result < 0 && errno == ECHILD)) {
		child_pid = -1;
		connected = false;
		game_loaded = false;
		if (!has_error()) {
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
	std::lock_guard<std::mutex> input_lock(input_mutex);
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
	std::lock_guard<std::mutex> input_lock(input_mutex);
	input.axes[p_port][p_axis_id] = scale_absolute_axis(p_value);
	input_dirty = true;
	return true;
}

void CoreHostClient::set_sensor(int p_port, const Vector3 &p_accel, const Vector3 &p_gyro) {
	if (p_port < 0 || p_port >= 4 || !connected) {
		return;
	}
	SensorState state = {};
	state.port = static_cast<uint32_t>(p_port);
	state.accel[0] = static_cast<float>(p_accel.x);
	state.accel[1] = static_cast<float>(p_accel.y);
	state.accel[2] = static_cast<float>(p_accel.z);
	state.gyro[0] = static_cast<float>(p_gyro.x);
	state.gyro[1] = static_cast<float>(p_gyro.y);
	state.gyro[2] = static_cast<float>(p_gyro.z);
	// Fire and forget: one message per frame, no reply to wait for.
	// Fire and forget, with the same retry as the rest of the devices: a sample
	// lost to a busy socket would leave the motion stale without a word.
	if (!send_message(CMD_SENSOR, &state, sizeof(state))) {
		std::lock_guard<std::mutex> input_lock(input_mutex);
		last_sensor = state;
		sensor_pending = true;
	}
}

void CoreHostClient::set_pointer(int p_port, const Vector2 &p_position, bool p_pressed) {
	if (p_port < 0 || p_port >= 4 || !connected) {
		return;
	}
	PointerState state = {};
	state.port = static_cast<uint32_t>(p_port);
	state.x = scale_absolute_axis(p_position.x);
	state.y = scale_absolute_axis(p_position.y);
	state.pressed = p_pressed ? 1 : 0;
	{
		std::lock_guard<std::mutex> input_lock(input_mutex);
		last_pointer = state;
	}
	// Fire and forget: one message per frame, no reply to wait for. If the socket
	// is busy with a request, the state stays pending and flush_input() resends
	// it, so an aim reported once is not lost.
	if (!send_message(CMD_POINTER, &state, sizeof(state))) {
		std::lock_guard<std::mutex> input_lock(input_mutex);
		pointer_pending = true;
	}
}

void CoreHostClient::set_lightgun(int p_port, const Vector2 &p_position, const Dictionary &p_buttons) {
	if (p_port < 0 || p_port >= 4 || !connected) {
		return;
	}
	const LightgunButtons buttons = lightgun_buttons_from(p_buttons);
	LightgunState state = {};
	state.port = static_cast<uint32_t>(p_port);
	// Off the screen, the aim is the device's out-of-bounds point: a core that
	// ignores the flag still reads a position it cannot mistake for the middle
	// of the screen.
	state.x = buttons.offscreen ? -32768 : scale_absolute_axis(p_position.x);
	state.y = buttons.offscreen ? -32768 : scale_absolute_axis(p_position.y);
	state.flags = pack_lightgun_flags(buttons);
	{
		std::lock_guard<std::mutex> input_lock(input_mutex);
		last_lightgun = state;
	}
	// Fire and forget: one message per frame, no reply to wait for. A busy socket
	// leaves the state pending for flush_input(), so a shot reported once is not
	// lost.
	if (!send_message(CMD_LIGHTGUN, &state, sizeof(state))) {
		std::lock_guard<std::mutex> input_lock(input_mutex);
		lightgun_pending = true;
	}
}

bool CoreHostClient::request_ok(uint32_t p_command, const void *p_data, uint32_t p_size, std::vector<uint8_t> &r_body) {
	int32_t status = 0;
	if (!request(p_command, p_data, p_size, status, r_body)) {
		return false;
	}
	if (status != STATUS_OK) {
		// The host explains a refusal, so the caller can read it back instead of
		// guessing why the tray did not move.
		set_error(r_body.empty() ? std::string("The core host refused the command.")
				: std::string(reinterpret_cast<char *>(r_body.data()), r_body.size()));
		return false;
	}
	return true;
}

bool CoreHostClient::set_disk_ejected(bool p_ejected) {
	if (!connected) {
		return false;
	}
	const DiskEject request_data = { p_ejected ? 1u : 0u };
	std::vector<uint8_t> body;
	const bool done = request_ok(CMD_SET_DISK_EJECTED, &request_data, sizeof(request_data), body);
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_known = false;
	}
	return done;
}

bool CoreHostClient::set_disk_index(int p_index) {
	if (!connected) {
		return false;
	}
	if (p_index < 0) {
		set_error("A disc index cannot be negative.");
		return false;
	}
	const DiskIndex request_data = { static_cast<uint32_t>(p_index) };
	std::vector<uint8_t> body;
	const bool done = request_ok(CMD_SET_DISK_INDEX, &request_data, sizeof(request_data), body);
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_known = false;
	}
	return done;
}

Dictionary CoreHostClient::get_disk_info() {
	Dictionary info;
	if (!connected) {
		return info;
	}
	// A refused query leaves last_error alone, so a menu that asks for the tray
	// does not look like a failed command nor hide the previous failure. A
	// transport failure still reports itself, like any other request.
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_DISK_INFO, nullptr, 0, status, body)) {
		// A transport failure is not an answer: leave the cache alone so the next
		// question asks again.
		return info;
	}
	if (status != STATUS_OK || body.size() != sizeof(DiskInfo)) {
		// Only a refusal the host explains ("this core has no disc tray") is an
		// answer worth caching: anything else (a reply of the wrong size, or an
		// error without a reason) may clear up on the next question.
		if (status == STATUS_ERROR && !body.empty()) {
			std::lock_guard<std::mutex> tray_lock(tray_mutex);
			disk_info_cache = Dictionary();
			disk_info_known = true;
		}
		return info;
	}
	DiskInfo state = {};
	memcpy(&state, body.data(), sizeof(state));
	info["count"] = static_cast<int64_t>(state.count);
	info["index"] = static_cast<int64_t>(state.index);
	info["ejected"] = state.ejected != 0;
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_cache = info;
		disk_info_known = true;
	}
	return info;
}

Dictionary CoreHostClient::tray() {
	if (!connected) {
		// Nothing to answer from: the host is gone, and a tray from a dead
		// process would be a lie.
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_cache = Dictionary();
		disk_info_known = false;
		return disk_info_cache;
	}
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		if (disk_info_known) {
			return disk_info_cache;
		}
	}
	// The question goes out without the tray lock, but never waiting for a busy
	// socket: a save state or a disc swap in flight would freeze the game, and the
	// cached answer stands until the next call.
	{
		std::unique_lock<std::recursive_mutex> io_lock(socket_mutex, std::try_to_lock);
		if (io_lock.owns_lock()) {
			get_disk_info();
		}
	}
	std::lock_guard<std::mutex> tray_lock(tray_mutex);
	return disk_info_cache;
}

bool CoreHostClient::has_disk_control() {
	return !tray().is_empty();
}

bool CoreHostClient::is_disk_ejected() {
	return bool(tray().get("ejected", false));
}

int CoreHostClient::get_disk_index() {
	return static_cast<int>(int64_t(tray().get("index", -1)));
}

int CoreHostClient::get_disk_count() {
	return static_cast<int>(int64_t(tray().get("count", 0)));
}

bool CoreHostClient::replace_disk(const String &p_path) {
	if (!connected) {
		return false;
	}
	if (p_path.is_empty()) {
		set_error("Name the disc image to insert.");
		return false;
	}
	// The host opens the file itself, so it gets a filesystem path even when
	// the caller handed over a res:// or user:// one.
	const String disk_path = ProjectSettings::get_singleton()->globalize_path(p_path);
	const CharString bytes = disk_path.utf8();
	const auto length = static_cast<uint32_t>(bytes.length());
	std::vector<uint8_t> body;
	const bool done = request_ok(CMD_REPLACE_DISK, bytes.get_data(), length, body);
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_known = false;
	}
	return done;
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
		if (!has_error() && !body.empty()) {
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
	// A state carries the disc that was inserted: the cached tray is stale now.
	{
		std::lock_guard<std::mutex> tray_lock(tray_mutex);
		disk_info_known = false;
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

Dictionary CoreHostClient::get_core_options() {
	Dictionary result;
	if (!connected) {
		return result;
	}
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_OPTIONS, nullptr, 0, status, body) || status != STATUS_OK) {
		return result;
	}
	size_t offset = 0;
	auto read_u32 = [&](uint32_t &r_value) {
		if (offset + sizeof(r_value) > body.size()) {
			return false;
		}
		memcpy(&r_value, body.data() + offset, sizeof(r_value));
		offset += sizeof(r_value);
		return true;
	};
	auto read_string = [&](std::string &r_value) {
		uint32_t size = 0;
		if (!read_u32(size) || offset + size > body.size()) {
			return false;
		}
		r_value.assign(reinterpret_cast<char *>(body.data() + offset), size);
		offset += size;
		return true;
	};
	uint32_t count = 0;
	if (!read_u32(count)) {
		return result;
	}
	for (uint32_t index = 0; index < count; index++) {
		std::string key;
		std::string description;
		std::string default_value;
		uint32_t value_count = 0;
		if (!read_string(key) || !read_string(description) || !read_string(default_value) || !read_u32(value_count)) {
			return result;
		}
		PackedStringArray values;
		PackedStringArray labels;
		for (uint32_t value_index = 0; value_index < value_count; value_index++) {
			std::string value;
			std::string label;
			if (!read_string(value) || !read_string(label)) {
				return result;
			}
			values.push_back(String(value.c_str()));
			labels.push_back(String(label.c_str()));
		}
		Dictionary option;
		option["description"] = String(description.c_str());
		option["values"] = values;
		option["labels"] = labels;
		option["default"] = String(default_value.c_str());
		result[String(key.c_str())] = option;
	}
	return result;
}

Array CoreHostClient::get_port_devices(int p_port) {
	Array result;
	if (!connected) {
		return result;
	}
	const uint32_t port = static_cast<uint32_t>(std::max(0, p_port));
	int32_t status = 0;
	std::vector<uint8_t> body;
	if (!request(CMD_GET_DEVICES, &port, sizeof(port), status, body) || status != STATUS_OK) {
		return result;
	}
	size_t offset = 0;
	auto read_u32 = [&](uint32_t &r_value) {
		if (offset + sizeof(r_value) > body.size()) {
			return false;
		}
		memcpy(&r_value, body.data() + offset, sizeof(r_value));
		offset += sizeof(r_value);
		return true;
	};
	auto read_string = [&](std::string &r_value) {
		uint32_t size = 0;
		if (!read_u32(size) || offset + size > body.size()) {
			return false;
		}
		r_value.assign(reinterpret_cast<char *>(body.data() + offset), size);
		offset += size;
		return true;
	};
	uint32_t count = 0;
	if (!read_u32(count)) {
		return result;
	}
	for (uint32_t index = 0; index < count; index++) {
		uint32_t id = 0;
		std::string label;
		if (!read_u32(id) || !read_string(label)) {
			return result;
		}
		Dictionary entry;
		entry["id"] = static_cast<int>(id);
		entry["label"] = String(label.c_str());
		result.push_back(entry);
	}
	return result;
}


String CoreHostClient::get_core_extensions() const {
	return String(core_extensions.c_str());
}

String CoreHostClient::get_last_error() const {
	std::lock_guard<std::mutex> error_lock(error_mutex);
	return String(last_error.c_str());
}

bool CoreHostClient::has_error() const {
	std::lock_guard<std::mutex> error_lock(error_mutex);
	return !last_error.empty();
}
