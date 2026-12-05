#include "libretro_session.h"

#include "input_buttons.h"

#include <chrono>
#include <mutex>
#include <set>
#include <vector>

#include <godot_cpp/core/error_macros.hpp>

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <map>
#include <random>
#if defined(__linux__)
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <elf.h>
#if defined(__GLIBC__)
#include <link.h>
#endif

#if defined(__linux__) && defined(SYS_memfd_create)
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

// A memfd must stay open for as long as its dlopen handle is alive: the fd
// number is part of the loader's path (/proc/self/fd/N), and reusing it would
// make dlopen return an existing, unrelated core instance.
std::mutex &memfd_handles_mutex() {
	static std::mutex *mutex = new std::mutex();
	return *mutex;
}

std::map<void *, int> &memfd_handles() {
	static std::map<void *, int> *handles = new std::map<void *, int>();
	return *handles;
}

// Loads a core from an anonymous RAM file. The memfd is its own file (and
// link map) per session, so core globals stay isolated without dlmopen; it
// never touches the filesystem. The fd stays open with the handle (see the
// registry above) so its /proc/self/fd path cannot be reused.
void *load_core_from_memfd(const std::string &p_path, std::string &r_error) {
	static std::atomic<unsigned> memfd_counter{0};
	char name[64];
	std::snprintf(name, sizeof(name), "roomvr-core-%u", memfd_counter.fetch_add(1));
	int fd = static_cast<int>(syscall(SYS_memfd_create, name, MFD_CLOEXEC));
	if (fd < 0) {
		r_error = std::strerror(errno);
		return nullptr;
	}
	int source = open(p_path.c_str(), O_RDONLY | O_CLOEXEC);
	if (source < 0) {
		r_error = std::strerror(errno);
		close(fd);
		return nullptr;
	}
	char buffer[64 * 1024];
	bool ok = true;
	for (;;) {
		ssize_t read_bytes = read(source, buffer, sizeof(buffer));
		if (read_bytes < 0) {
			if (errno == EINTR)
				continue;
			r_error = std::strerror(errno);
			ok = false;
			break;
		}
		if (read_bytes == 0)
			break;
		ssize_t written = 0;
		while (written < read_bytes) {
			ssize_t write_bytes = write(fd, buffer + written, read_bytes - written);
			if (write_bytes < 0) {
				if (errno == EINTR)
					continue;
				r_error = std::strerror(errno);
				ok = false;
				break;
			}
			written += write_bytes;
		}
		if (!ok)
			break;
	}
	close(source);
	if (ok && lseek(fd, 0, SEEK_SET) < 0) {
		r_error = std::strerror(errno);
		ok = false;
	}
	if (!ok) {
		close(fd);
		return nullptr;
	}
	char proc_path[64];
	std::snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
	void *handle = dlopen(proc_path, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		const char *error = dlerror();
		r_error = error ? error : "";
		close(fd);
		return nullptr;
	}
	{
		std::lock_guard<std::mutex> lock(memfd_handles_mutex());
		memfd_handles()[handle] = fd;
	}
	return handle;
}
#endif

namespace godot {

namespace {

// Libretro callbacks lack a user-data argument, so scope the current session to each core call.
thread_local LibretroSession *active_session = nullptr;

class ActiveSessionScope {
	LibretroSession *previous_session;

public:
	explicit ActiveSessionScope(LibretroSession *p_session) : previous_session(active_session) {
		active_session = p_session;
	}
	~ActiveSessionScope() {
		active_session = previous_session;
	}
	ActiveSessionScope(const ActiveSessionScope &) = delete;
	ActiveSessionScope &operator=(const ActiveSessionScope &) = delete;
};

// Process-wide cache of isolated core copies. A fresh copy per load, loaded
// with dlopen, keeps core globals separate across concurrent sessions without
// dlmopen: a dlmopen core thread crashed during glibc's TLS teardown on ARM64
// (measured with the Vulkan-rendering core when powering a player off). Copies
// are reused once a session ends, so repeated loads do not leak mappings.
// The cache is deliberately never destroyed: the cached handles outlive static
// teardown, and a session can be destroyed after other static objects are
// gone. The mutex covers every session, so two sessions loading or stopping
// on different threads cannot corrupt it.
struct CoreCopyCache {
	std::mutex mutex;
	std::map<std::string, std::vector<void *>> entries;
};

CoreCopyCache &core_copy_cache() {
	static CoreCopyCache *cache = new CoreCopyCache();
	return *cache;
}

// A core can call the frontend from threads it created itself (it pushes
// audio and its log from its emulation thread), where the thread-local session
// is unset. Each session registers the address range of its core image, so a
// callback is attributed to the session whose core made the call even without
// the thread-local scope.
struct CallbackSession {
	LibretroSession *session;
	uintptr_t begin;
	uintptr_t end;
};

struct CallbackRegistry {
	std::mutex mutex;
	std::vector<CallbackSession> sessions;
};

CallbackRegistry &callback_registry() {
	static CallbackRegistry *registry = new CallbackRegistry();
	return *registry;
}

// Attributed via __builtin_return_address (requires the caller to be inlined
// into the core image; a -O0 build without inlining still resolves through
// the range check below as long as the call comes from the core image).
LibretroSession *session_for_callback(void *p_return_address) {
	if (active_session) {
		return active_session;
	}
	if (!p_return_address) {
		return nullptr;
	}
	CallbackRegistry &registry = callback_registry();
	std::lock_guard<std::mutex> lock(registry.mutex);
	const uintptr_t address = reinterpret_cast<uintptr_t>(p_return_address);
	for (const CallbackSession &entry : registry.sessions) {
		if (entry.begin != 0 && address >= entry.begin && address < entry.end) {
			return entry.session;
		}
	}
	// A call from a helper library the core loaded misses every registered
	// range; with a single session it can only belong to it. With several,
	// the call is dropped rather than misattributed.
	if (registry.sessions.size() == 1) {
		return registry.sessions[0].session;
	}
	return nullptr;
}

template <typename Function>
bool resolve_symbol(void *p_handle, Function &r_function, const char *p_name, std::string &r_error) {
	r_function = reinterpret_cast<Function>(dlsym(p_handle, p_name));
	if (r_function) {
		return true;
	}
	r_error = std::string("Missing Libretro symbol: ") + p_name;
	return false;
}

uint8_t expand_5bit(uint16_t p_value) {
	return static_cast<uint8_t>((p_value << 3) | (p_value >> 2));
}

uint8_t expand_6bit(uint16_t p_value) {
	return static_cast<uint8_t>((p_value << 2) | (p_value >> 4));
}

} // namespace

void LibretroSession::_bind_methods() {
	ClassDB::bind_method(D_METHOD("load_core", "path"), &LibretroSession::load_core);
	ClassDB::bind_method(D_METHOD("set_save_directory", "path"), &LibretroSession::set_save_directory);
	ClassDB::bind_method(D_METHOD("get_save_directory"), &LibretroSession::get_save_directory);
	ClassDB::bind_method(D_METHOD("get_save_ram_path"), &LibretroSession::get_save_ram_path);
	ClassDB::bind_method(D_METHOD("set_system_directory", "path"), &LibretroSession::set_system_directory);
	ClassDB::bind_method(D_METHOD("get_system_directory"), &LibretroSession::get_system_directory);
	ClassDB::bind_method(D_METHOD("get_core_log_lines"), &LibretroSession::get_core_log_lines);
	ClassDB::bind_method(D_METHOD("set_environment_trace", "enabled"), &LibretroSession::set_environment_trace);
	ClassDB::bind_method(D_METHOD("is_environment_trace_enabled"), &LibretroSession::is_environment_trace_enabled);
	ClassDB::bind_method(D_METHOD("get_environment_trace_lines"), &LibretroSession::get_environment_trace_lines);
	ClassDB::bind_method(D_METHOD("load_game", "path"), &LibretroSession::load_game);
	ClassDB::bind_method(D_METHOD("run_frame"), &LibretroSession::run_frame);
	ClassDB::bind_method(D_METHOD("stop"), &LibretroSession::stop);
	ClassDB::bind_method(D_METHOD("set_joypad_button", "port", "button_id", "pressed"), &LibretroSession::set_joypad_button);
	ClassDB::bind_method(D_METHOD("set_analog_axis", "port", "axis_id", "value"), &LibretroSession::set_analog_axis);
	ClassDB::bind_method(D_METHOD("set_sensor", "port", "accel", "gyro"), &LibretroSession::set_sensor);
	ClassDB::bind_method(D_METHOD("set_pointer", "port", "position", "pressed"), &LibretroSession::set_pointer);
	ClassDB::bind_method(D_METHOD("set_lightgun", "port", "position", "buttons"), &LibretroSession::set_lightgun);
	ClassDB::bind_method(D_METHOD("has_disk_control"), &LibretroSession::has_disk_control);
	ClassDB::bind_method(D_METHOD("set_disk_ejected", "ejected"), &LibretroSession::set_disk_ejected);
	ClassDB::bind_method(D_METHOD("is_disk_ejected"), &LibretroSession::is_disk_ejected);
	ClassDB::bind_method(D_METHOD("get_disk_index"), &LibretroSession::get_disk_index);
	ClassDB::bind_method(D_METHOD("get_disk_count"), &LibretroSession::get_disk_count);
	ClassDB::bind_method(D_METHOD("get_disk_info"), &LibretroSession::get_disk_info);
	ClassDB::bind_method(D_METHOD("set_disk_index", "index"), &LibretroSession::set_disk_index);
	ClassDB::bind_method(D_METHOD("replace_disk", "path"), &LibretroSession::replace_disk);
	ClassDB::bind_method(D_METHOD("get_port_devices", "port"), &LibretroSession::get_port_devices);
	ClassDB::bind_method(D_METHOD("set_controller_port_device", "port", "device"), &LibretroSession::set_controller_port_device);
	ClassDB::bind_method(D_METHOD("get_joypad_button", "port", "button_id"), &LibretroSession::get_joypad_button);
	ClassDB::bind_method(D_METHOD("get_analog_axis", "port", "axis"), &LibretroSession::get_analog_axis);
	ClassDB::bind_method(D_METHOD("get_rumble", "port"), &LibretroSession::get_rumble);
	ClassDB::bind_method(D_METHOD("has_rumble_interface"), &LibretroSession::has_rumble_interface);
	ClassDB::bind_method(D_METHOD("set_core_option", "key", "value"), &LibretroSession::set_core_option);
	ClassDB::bind_method(D_METHOD("get_core_option", "key"), &LibretroSession::get_core_option);
	ClassDB::bind_method(D_METHOD("get_core_options"), &LibretroSession::get_core_options);
	ClassDB::bind_method(D_METHOD("get_video_frame"), &LibretroSession::get_video_frame);
	ClassDB::bind_method(D_METHOD("get_audio_buffer"), &LibretroSession::get_audio_buffer);
	ClassDB::bind_method(D_METHOD("get_last_error"), &LibretroSession::get_last_error);
	ClassDB::bind_method(D_METHOD("get_core_name"), &LibretroSession::get_core_name);
	ClassDB::bind_method(D_METHOD("get_core_version"), &LibretroSession::get_core_version);
	ClassDB::bind_method(D_METHOD("get_core_extensions"), &LibretroSession::get_core_extensions);
	ClassDB::bind_method(D_METHOD("get_video_width"), &LibretroSession::get_video_width);
	ClassDB::bind_method(D_METHOD("get_video_height"), &LibretroSession::get_video_height);
	ClassDB::bind_method(D_METHOD("get_video_frames_received"), &LibretroSession::get_video_frames_received);
	ClassDB::bind_method(D_METHOD("get_frames_per_second"), &LibretroSession::get_frames_per_second);
	ClassDB::bind_method(D_METHOD("get_audio_sample_rate"), &LibretroSession::get_audio_sample_rate);
	ClassDB::bind_method(D_METHOD("is_core_loaded"), &LibretroSession::is_core_loaded);
	ClassDB::bind_method(D_METHOD("is_game_loaded"), &LibretroSession::is_game_loaded);
	ClassDB::bind_method(D_METHOD("get_save_state_size"), &LibretroSession::get_save_state_size);
	ClassDB::bind_method(D_METHOD("create_save_state"), &LibretroSession::create_save_state);
	ClassDB::bind_method(D_METHOD("restore_save_state", "state"), &LibretroSession::restore_save_state);
}

LibretroSession::~LibretroSession() {
	being_destroyed = true;
	stop();
}

void LibretroSession::_release_core_copy() {
	_unregister_callbacks();
	if (core_handle && !core_path_key.empty()) {
		CoreCopyCache &cache = core_copy_cache();
		std::lock_guard<std::mutex> lock(cache.mutex);
		cache.entries[core_path_key].push_back(core_handle);
	}
	core_handle = nullptr;
	core_path_key.clear();
}

void LibretroSession::_register_callbacks() {
	uintptr_t begin = 0;
	uintptr_t end = 0;
#if defined(__GLIBC__)
	struct link_map *map = nullptr;
	if (core_handle && dlinfo(core_handle, RTLD_DI_LINKMAP, &map) == 0 && map) {
		begin = reinterpret_cast<uintptr_t>(map->l_addr);
		const ElfW(Ehdr) *header = reinterpret_cast<const ElfW(Ehdr) *>(begin);
		if (begin != 0 && std::memcmp(header->e_ident, ELFMAG, SELFMAG) == 0) {
			const ElfW(Phdr) *segments = reinterpret_cast<const ElfW(Phdr) *>(begin + header->e_phoff);
			uintptr_t size = 0;
			for (ElfW(Half) index = 0; index < header->e_phnum; index++) {
				if (segments[index].p_type == PT_LOAD) {
					size = std::max<uintptr_t>(size, segments[index].p_vaddr + segments[index].p_memsz);
				}
			}
			end = begin + size;
		}
	}
#endif
	CallbackRegistry &registry = callback_registry();
	std::lock_guard<std::mutex> lock(registry.mutex);
	registry.sessions.push_back({ this, begin, end });
}

void LibretroSession::_unregister_callbacks() {
	CallbackRegistry &registry = callback_registry();
	std::lock_guard<std::mutex> lock(registry.mutex);
	registry.sessions.erase(
			std::remove_if(registry.sessions.begin(), registry.sessions.end(),
					[this](const CallbackSession &entry) { return entry.session == this; }),
			registry.sessions.end());
}

bool LibretroSession::_resolve_symbols() {
	const bool required_symbols = resolve_symbol(core_handle, api_version, "retro_api_version", last_error) &&
			resolve_symbol(core_handle, set_environment, "retro_set_environment", last_error) &&
			resolve_symbol(core_handle, set_video_refresh, "retro_set_video_refresh", last_error) &&
			resolve_symbol(core_handle, set_audio_sample, "retro_set_audio_sample", last_error) &&
			resolve_symbol(core_handle, set_audio_sample_batch, "retro_set_audio_sample_batch", last_error) &&
			resolve_symbol(core_handle, set_input_poll, "retro_set_input_poll", last_error) &&
			resolve_symbol(core_handle, set_input_state, "retro_set_input_state", last_error) &&
			resolve_symbol(core_handle, init_core, "retro_init", last_error) &&
			resolve_symbol(core_handle, deinit_core, "retro_deinit", last_error) &&
			resolve_symbol(core_handle, get_system_info, "retro_get_system_info", last_error) &&
			resolve_symbol(core_handle, get_system_av_info, "retro_get_system_av_info", last_error) &&
			resolve_symbol(core_handle, core_load_game, "retro_load_game", last_error) &&
			resolve_symbol(core_handle, core_unload_game, "retro_unload_game", last_error) &&
			resolve_symbol(core_handle, run_core, "retro_run", last_error);
	get_memory_data = reinterpret_cast<RetroGetMemoryData>(dlsym(core_handle, "retro_get_memory_data"));
	get_memory_size = reinterpret_cast<RetroGetMemorySize>(dlsym(core_handle, "retro_get_memory_size"));
	controller_port_device = reinterpret_cast<RetroSetControllerPortDevice>(dlsym(core_handle, "retro_set_controller_port_device"));
	serialize_size = reinterpret_cast<RetroSerializeSize>(dlsym(core_handle, "retro_serialize_size"));
	serialize = reinterpret_cast<RetroSerialize>(dlsym(core_handle, "retro_serialize"));
	unserialize = reinterpret_cast<RetroUnserialize>(dlsym(core_handle, "retro_unserialize"));
	return required_symbols;
}

void *LibretroSession::_acquire_core_copy(const std::string &p_path, std::string &r_error) {
	CoreCopyCache &cache = core_copy_cache();
	{
		std::lock_guard<std::mutex> lock(cache.mutex);
		auto cached = cache.entries.find(p_path);
		if (cached != cache.entries.end() && !cached->second.empty()) {
			void *handle = cached->second.back();
			cached->second.pop_back();
			return handle;
		}
	}
	// The load itself runs outside the cache lock: it is slow, and a second
	// thread asking for the same core at the same time may simply load another
	// private instance, which the cache reuses later.
	// Preferred path: an anonymous RAM file. It is a distinct file (and link
	// map) per session, so core globals stay isolated without dlmopen, and it
	// never touches the filesystem.
	std::string memfd_error;
#if defined(__linux__) && defined(SYS_memfd_create)
	{
		void *handle = load_core_from_memfd(p_path, memfd_error);
		if (handle)
			return handle;
	}
#endif
	// Fallback for a kernel without memfd or a core that needs files beside
	// it ($ORIGIN): a unique copy next to the core, unlinked after loading.
	// A crash between the copy and the unlink leaves a stale copy behind, so
	// older ones are swept first; the sweep is best-effort and never fails
	// the load.
	{
		std::error_code dir_error;
		const std::string prefix = std::filesystem::path(p_path).filename().string() + ".roomvr-load-";
		for (const auto &entry : std::filesystem::directory_iterator(std::filesystem::path(p_path).parent_path(), dir_error)) {
			std::error_code name_error;
			const std::string name = entry.path().filename().string();
			if (name.compare(0, prefix.size(), prefix) == 0) {
				std::filesystem::remove(entry.path(), name_error);
			}
		}
	}
	// Random per copy: two processes starting on the same clock tick must
	// not pick the same name, which a wall clock plus a per-process counter
	// cannot promise.
	char suffix[48];
	{
		std::random_device random;
		const uint64_t tag = (static_cast<uint64_t>(random()) << 32) | random();
		std::snprintf(suffix, sizeof(suffix), ".roomvr-load-%016llx",
				static_cast<unsigned long long>(tag));
	}
	const std::string copy_path = p_path + suffix;
	std::error_code copy_error;
	std::filesystem::copy_file(p_path, copy_path,
			std::filesystem::copy_options::overwrite_existing, copy_error);
	if (copy_error) {
		// A read-only core directory cannot hold the copy. Load the original
		// in the base namespace: concurrent sessions of this core then share
		// its globals, but they do not hit the dlmopen TLS teardown crash.
		void *fallback = dlopen(p_path.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (!fallback) {
			const char *error = dlerror();
			r_error = "Could not load the core in isolation: " +
					(memfd_error.empty() ? std::string() : memfd_error + "; ") +
					copy_error.message() + (error ? std::string("; ") + error : std::string());
		}
		return fallback;
	}
	void *handle = dlopen(copy_path.c_str(), RTLD_NOW | RTLD_LOCAL);
	{
		std::error_code remove_error;
		std::filesystem::remove(copy_path, remove_error);
	}
	if (!handle) {
		const char *error = dlerror();
		r_error = error ? error : "";
	}
	return handle;
}

bool LibretroSession::_configure_directories() {
	// One system directory per core: the Libretro spec hands each core a
	// directory for system files (BIOS, caches). Both default bases live
	// under the Godot user data directory, overridable per session.
	if (system_directory_override.empty()) {
		system_directory = std::string(OS::get_singleton()->get_user_data_dir().utf8().get_data()) + "/system/" + core_id;
	} else {
		system_directory = system_directory_override;
	}
	if (save_directory_override.empty()) {
		save_directory = std::string(OS::get_singleton()->get_user_data_dir().utf8().get_data()) + "/saves";
	} else {
		save_directory = save_directory_override;
	}
	save_directory_core = String(save_directory.c_str()).path_join(String(core_id.c_str())).utf8().get_data();
	// Both directories exist before the core loads: it asks for them while
	// loading (GET_SYSTEM_DIRECTORY, GET_SAVE_DIRECTORY), and a core that
	// writes its own files expects the save directory to be there.
	if (DirAccess::make_dir_recursive_absolute(String(system_directory.c_str())) != Error::OK) {
		last_error = std::string("Could not create the system directory: ") + system_directory;
		return false;
	}
	if (DirAccess::make_dir_recursive_absolute(String(save_directory_core.c_str())) != Error::OK) {
		last_error = std::string("Could not create the save directory: ") + save_directory_core;
		return false;
	}
	return true;
}

bool LibretroSession::load_core(const String &p_path) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (core_context_zombie) {
		last_error = "The previous core did not shut down its context; this session cannot be reused.";
		return false;
	}
	stop();
	last_error.clear();
	// The trace is a debugging aid, so an environment variable enables it for
	// every core the session loads: the headset has no project settings to
	// toggle and the log is the only channel there.
	const char *trace_env = std::getenv("GODOT_LIBRETRO_TRACE_ENV");
	if (trace_env && *trace_env && std::strcmp(trace_env, "0") != 0) {
		environment_trace = true;
	}
	// A core is a real shared object: a res:// or user:// path is resolved
	// once, here, and the same filesystem path is used everywhere after.
	const String core_path = ProjectSettings::get_singleton()->globalize_path(p_path).simplify_path();
	core_id = core_path.get_file().get_basename().utf8().get_data();

	std::string key = core_path.utf8().get_data();
	std::string dl_error;
	core_handle = _acquire_core_copy(key, dl_error);
	if (!core_handle) {
		last_error = dl_error.empty() ? "Could not load Libretro core." : dl_error;
		return false;
	}
	core_path_key = key;
	_register_callbacks();
	if (!_resolve_symbols()) {
		stop();
		return false;
	}
	if (api_version() != RETRO_API_VERSION) {
		last_error = "Libretro API version mismatch.";
		stop();
		return false;
	}

	// The directories a core asks for while loading must exist by then, and
	// both live under the caller's override or the Godot user data directory.
	if (!_configure_directories()) {
		stop();
		return false;
	}
	{
		ActiveSessionScope active_scope(this);
		set_environment(_environment_callback);
		set_video_refresh(_video_refresh_callback);
		set_audio_sample(_audio_sample_callback);
		set_audio_sample_batch(_audio_sample_batch_callback);
		set_input_poll(_input_poll_callback);
		set_input_state(_input_state_callback);
		init_core();
		core_initialized = true;

		retro_system_info info = {};
		get_system_info(&info);
		core_name = info.library_name ? info.library_name : "Libretro Core";
		core_version = info.library_version ? info.library_version : "";
		core_extensions = info.valid_extensions ? info.valid_extensions : "";
		// The API requires the content in retro_game_info.data unless the
		// core declares that it opens the file itself.
		core_needs_fullpath = info.need_fullpath;
	}
	return true;
}

void LibretroSession::set_save_directory(const String &p_path) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	// The core receives this path verbatim, so res:// and user:// are resolved
	// here; an empty value means "use the default base".
	save_directory_override = p_path.is_empty() ? std::string() : ProjectSettings::get_singleton()->globalize_path(p_path).simplify_path().utf8().get_data();
	// A loaded core has already been handed its directories, so a new base
	// applies from the next load_core(); before a game is loaded nothing
	// points into them yet and switching now is safe.
	if (core_initialized && !game_loaded) {
		_configure_directories();
	}
}

String LibretroSession::get_save_directory() const {
	return String(save_directory.c_str());
}

String LibretroSession::get_save_ram_path() const {
	return String(save_ram_path.c_str());
}

void LibretroSession::set_system_directory(const String &p_path) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	// Same path rule as the save base: the core receives this verbatim.
	system_directory_override = p_path.is_empty() ? std::string() : ProjectSettings::get_singleton()->globalize_path(p_path).simplify_path().utf8().get_data();
	// Same rule as the save base: the core already resolved this one when it
	// loaded, so it applies from the next load_core().
	if (core_initialized && !game_loaded) {
		_configure_directories();
	}
}

String LibretroSession::get_system_directory() const {
	return String(system_directory.c_str());
}

PackedStringArray LibretroSession::get_core_log_lines() const {
	PackedStringArray lines;
	std::lock_guard<std::mutex> lock(log_mutex);
	for (const std::string &line : core_log_lines) {
		lines.append(String(line.c_str()));
	}
	return lines;
}

void LibretroSession::set_environment_trace(bool p_enabled) {
	environment_trace = p_enabled;
}

bool LibretroSession::is_environment_trace_enabled() const {
	return environment_trace;
}

PackedStringArray LibretroSession::get_environment_trace_lines() const {
	PackedStringArray lines;
	std::lock_guard<std::mutex> lock(log_mutex);
	for (const std::string &line : env_trace_lines) {
		lines.append(String(line.c_str()));
	}
	return lines;
}

bool LibretroSession::load_game(const String &p_path) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	last_error.clear();
	if (!core_initialized || !core_load_game) {
		last_error = "Load a Libretro core before loading a game.";
		return false;
	}
	if (game_loaded) {
		// The disk-control interface is a registration of the core, not of the
		// game: libretro asks for it in retro_init, so it survives a game change
		// (a core that installs it per game registers again on the next load).
		// Only stopping the core drops it, and no callback runs until the next
		// game is loaded, so a per-game installation cannot reach freed state.
		_save_save_ram();
		ActiveSessionScope active_scope(this);
		// The core stops its emulation threads in retro_unload_game; the
		// hardware context (and the Vulkan device behind it) must be
		// destroyed afterwards, never while those threads still run.
		core_unload_game();
		game_loaded = false;
		rom_path.clear();
		rom_data.clear();
		save_ram_path.clear();
		_stop_hw_render();
		if (disk_control_from_load) {
			// The interface was installed by the game that just went away, so it
			// goes with it; the next game installs its own.
			disk_control = {};
			disk_control_taken = false;
			disk_control_from_load = false;
		}
		if (core_context_zombie) {
			last_error = "The previous core did not shut down its context.";
			return false;
		}
	}

	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		last_error = "Could not open ROM file: " + std::string(p_path.utf8().get_data());
		return false;
	}
	const uint64_t file_size = file->get_length();
	if (file_size == 0) {
		last_error = "ROM file is empty.";
		return false;
	}
	// The core opens game.path itself, so it gets a filesystem path even when
	// the caller handed over a res:// or user:// one.
	const String game_path = ProjectSettings::get_singleton()->globalize_path(p_path);
	rom_path = game_path.utf8().get_data();
	// The API requires the content in retro_game_info.data unless the core
	// declares need_fullpath. Content past the cap is refused: handing a core
	// that expects memory a null pointer would violate the API, and the
	// path-only fallback is only valid for cores that asked for it.
	if (!core_needs_fullpath && file_size > ROM_DATA_CAP) {
		last_error = "ROM file is too large to load into memory.";
		rom_path.clear();
		return false;
	}
	const bool wants_data = !core_needs_fullpath && file_size <= ROM_DATA_CAP;
	rom_data.clear();
	if (wants_data) {
		rom_data = file->get_buffer(static_cast<int64_t>(file_size));
		if (rom_data.size() != static_cast<int64_t>(file_size)) {
			last_error = "Could not read complete ROM file.";
			return false;
		}
	}

	retro_game_info game = {};
	game.path = rom_path.c_str();
	game.data = wants_data ? rom_data.ptr() : nullptr;
	game.size = wants_data ? static_cast<size_t>(rom_data.size()) : 0;
	{
		ActiveSessionScope active_scope(this);
		in_load_game_callback = true;
		const bool loaded = core_load_game(&game);
		in_load_game_callback = false;
		if (!loaded) {
			last_error = "Libretro core rejected the ROM.";
			rom_path.clear();
			rom_data.clear();
			// A core can take a hardware render device before rejecting the
			// ROM; drop the request so a later load starts from a clean one.
			_stop_hw_render();
			return false;
		}
		game_loaded = true;
		// Libretro's default port device is a standard gamepad. Some cores
		// leave every port disconnected until the frontend says
		// otherwise, so the caller is not the only one that has to know:
		// apply the default here and let set_controller_port_device() change
		// a port afterwards (an analog pad, for example).
		if (controller_port_device) {
			{
				std::lock_guard<std::mutex> input_lock(input_mutex);
				for (unsigned port = 0; port < MAX_PLAYERS; port++) {
					port_wiring[port] = RETRO_DEVICE_JOYPAD;
				}
			}
			for (unsigned port = 0; port < MAX_PLAYERS; port++) {
				controller_port_device(port, RETRO_DEVICE_JOYPAD);
			}
		}
		_start_hw_render();
	}
	save_ram_path = String(save_directory_core.c_str()).path_join(p_path.get_file().get_basename() + ".srm").utf8().get_data();
	frames_since_save = 0;
	_load_save_ram();
	{
		ActiveSessionScope active_scope(this);
		retro_system_av_info av_info = {};
		get_system_av_info(&av_info);
		video_width = av_info.geometry.base_width;
		video_height = av_info.geometry.base_height;
		frames_per_second.store(av_info.timing.fps);
		audio_sample_rate.store(av_info.timing.sample_rate);
	}
	// The load itself succeeded. A core that reports no geometry yet is not a
	// load failure: hardware-rendering cores report it from the frame they
	// present.
	return true;
}

void LibretroSession::run_frame() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!game_loaded || !run_core) {
		return;
	}
	{
		ActiveSessionScope active_scope(this);
		run_core();
	}
	if (++frames_since_save >= 300) {
		_save_save_ram();
		frames_since_save = 0;
	}
}

void LibretroSession::stop() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (game_loaded && core_unload_game) {
		_save_save_ram();
		ActiveSessionScope active_scope(this);
		// Unload the game first: retro_unload_game stops the core's emulation
		// threads, and destroying the hardware context (or the Vulkan device
		// under them) before that leaves them using freed resources.
		core_unload_game();
	}
	game_loaded = false;
	{
		ActiveSessionScope active_scope(this);
		_stop_hw_render();
	}
	if (!core_context_zombie && core_initialized && deinit_core) {
		ActiveSessionScope active_scope(this);
		deinit_core();
	}
	core_initialized = false;
	if (!core_context_zombie) {
		_release_core_copy();
	}
	{
		std::lock_guard<std::mutex> lock(output_mutex);
		video_rgba.clear();
	}
	{
		std::lock_guard<std::mutex> lock(audio_mutex);
		audio_ring.clear();
	}
	video_width = 0;
	video_height = 0;
	video_frames_received = 0;
	rom_data.clear();
	rom_path.clear();
	core_id.clear();
	core_needs_fullpath = false;
	// Everything the core reported goes away with it. Only the caller's own
	// configuration survives: the directory overrides and the core option
	// overrides. last_error is kept as the diagnostic of why the session
	// ended; load_core() and load_game() clear it when they start.
	{
		std::lock_guard<std::mutex> lock(options_mutex);
		core_option_defaults.clear();
		core_option_definitions.clear();
		core_option_categories.clear();
	}
	core_option_value.clear();
	core_options_dirty = false;
	serialization_quirks.store(0);
	{
		std::lock_guard<std::mutex> lock(log_mutex);
		core_log_lines.clear();
		env_trace_lines.clear();
		hw_readback_error.clear();
	}
	audio_trace_frames = 0;
	audio_trace_batches = 0;
	audio_trace_nonzero = false;
	core_name.clear();
	core_version.clear();
	core_extensions.clear();
	pixel_format.store(RETRO_PIXEL_FORMAT_0RGB1555);
	rumble_interface_taken = false;
	disk_control = {};
	disk_control_taken = false;
	disk_control_from_load = false;
	disk_image_path.clear();
	disk_image_data.clear();
	retired_disk_images.clear();
	frames_per_second.store(60.0);
	audio_sample_rate.store(48000.0);
	save_directory_core.clear();
	save_ram_path.clear();
	frames_since_save = 0;
	{
		std::lock_guard<std::mutex> input_lock(input_mutex);
		port_buttons = {};
		port_axes = {};
		port_pointer = {};
		port_pointer_pressed = {};
		port_wiring = { RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD };
		for (auto &devices : port_devices) {
			devices.clear();
		}
		port_lightgun = off_screen_lightgun();
		port_lightgun_flags = off_screen_lightgun_flags();
	}
	{
		std::lock_guard<std::mutex> lock(rumble_mutex);
		port_rumble = {};
	}
	get_memory_data = nullptr;
	get_memory_size = nullptr;
	serialize_size = nullptr;
	serialize = nullptr;
	unserialize = nullptr;
}

void LibretroSession::_start_hw_render() {
	if (!hw_render_requested) {
		return;
	}
	// The device is built here, not while the core is inside
	// retro_load_game: some cores probe their own graphics
	// backend during the load (they create a temporary instance) and unload
	// their Vulkan function table when the probe ends, which leaves the
	// device's cached entry points null before context_reset uses them.
	// Building it after the load returned keeps that table valid.
	if (has_hw_negotiation) {
		std::string error;
		if (!vulkan_context.ensure_device(&hw_negotiation, error)) {
			// context_reset still runs: the core asks for the interface
			// there and reports what it can do without one, instead of the
			// frontend turning a device failure into a load failure (which
			// is what happened before this deferral).
			if (environment_trace) {
				_trace_line("device creation failed: " + error);
			}
		} else if (environment_trace) {
			// The surface tells whether a core that presents through a
			// swapchain can create one; without it that core renders headless.
			_trace_line(vulkan_context.has_surface() ? "device ready with a headless surface" : "device ready without a surface");
		}
	}
	if (environment_trace) {
		_trace_line("context_reset");
	}
	hw_context_started = true;
	if (hw_render_request.context_reset) {
		hw_render_request.context_reset();
	}
}

namespace {
// How long a core gets to destroy its hardware context before the frontend
// gives up on it. Healthy cores return in microseconds; the value only bounds
// a core that would otherwise freeze the whole app.
constexpr int CONTEXT_DESTROY_TIMEOUT_MS = 500;

// 0.5 s of stereo audio at 48 kHz. The ring only fills when the render loop
// stalls; past it the oldest samples are dropped so latency stays bounded.
constexpr size_t AUDIO_RING_MAX_SAMPLES = 48000;

std::mutex &context_destroy_mutex() {
	static std::mutex *mutex = new std::mutex();
	return *mutex;
}

// Cores whose context_destroy timed out in this run: later sessions skip the
// callback instead of paying the timeout (and the leak) again.
std::set<std::string> &context_destroy_hangs() {
	static std::set<std::string> *hangs = new std::set<std::string>();
	return *hangs;
}

// Quarantined sessions (and their Vulkan devices) are deliberately kept alive
// for the rest of the process: the abandoned callback may still touch them.
std::vector<Ref<LibretroSession>> &zombie_sessions() {
	static std::vector<Ref<LibretroSession>> *zombies =
			new std::vector<Ref<LibretroSession>>();
	return *zombies;
}
} // namespace

void LibretroSession::_stop_hw_render() {
	if (!_destroy_core_context()) {
		// The core is still inside the callback with the device: leave both.
		return;
	}
	vulkan_context.shutdown();
}

bool LibretroSession::_destroy_core_context() {
	if (core_context_zombie) {
		return false;
	}
	// context_destroy only pairs with a context_reset this session ran: a
	// rejected load may have taken the device without ever reaching it.
	if (!hw_context_started || !hw_render_request.context_destroy) {
		hw_context_started = false;
		hw_render_requested = false;
		has_hw_negotiation = false;
		std::memset(&hw_render_request, 0, sizeof(hw_render_request));
		std::memset(&hw_negotiation, 0, sizeof(hw_negotiation));
		return true;
	}
	const std::string key = core_name.empty() ? core_path_key : core_name;
	{
		std::lock_guard<std::mutex> lock(context_destroy_mutex());
		if (context_destroy_hangs().count(key)) {
			// Measured with a Vulkan core: after retro_unload_game its
			// context_destroy never returns, but the frontend can destroy
			// the device and the core copy cleanly without it.
			hw_context_started = false;
			hw_render_requested = false;
			has_hw_negotiation = false;
			std::memset(&hw_render_request, 0, sizeof(hw_render_request));
			std::memset(&hw_negotiation, 0, sizeof(hw_negotiation));
			return true;
		}
	}
	// The callback runs on a worker: a core that never returns from its own
	// teardown must not freeze the frame loop. The active scope keeps the
	// environment callbacks resolving to this session from that thread.
	pending_context_destroy = std::async(std::launch::async, [this, keep_alive = Ref<LibretroSession>(this)]() {
		(void)keep_alive;
		ActiveSessionScope active_scope(this);
		hw_render_request.context_destroy();
	});
	if (pending_context_destroy.wait_for(std::chrono::milliseconds(
				CONTEXT_DESTROY_TIMEOUT_MS)) == std::future_status::ready) {
		pending_context_destroy.get();
		hw_context_started = false;
		hw_render_requested = false;
		has_hw_negotiation = false;
		std::memset(&hw_render_request, 0, sizeof(hw_render_request));
		std::memset(&hw_negotiation, 0, sizeof(hw_negotiation));
		return true;
	}
	// Stuck inside its own teardown. Quarantine this session and its device,
	// keep the core copy out of the cache, and remember the core so later
	// stops skip the callback.
	WARN_PRINT(String(("Libretro core '" + key +
			"' did not return from context_destroy within " +
			std::to_string(CONTEXT_DESTROY_TIMEOUT_MS) +
			" ms; skipping it for the rest of this run.").c_str()));
	{
		std::lock_guard<std::mutex> lock(context_destroy_mutex());
		context_destroy_hangs().insert(key);
	}
	if (!being_destroyed) {
		zombie_sessions().push_back(Ref<LibretroSession>(this));
	}
	core_context_zombie = true;
	// The future and the worker are kept with the quarantined session: if the
	// callback ever returns, it does so into an isolated core copy, and the
	// process reclaims everything at exit.
	return false;
}


void LibretroSession::_load_save_ram() {
	if (!game_loaded || save_ram_path.empty() || !get_memory_data || !get_memory_size) {
		return;
	}
	void *memory = get_memory_data(RETRO_MEMORY_SAVE_RAM);
	const size_t memory_size = get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (!memory || memory_size == 0) {
		return;
	}
	ActiveSessionScope active_scope(this);
	Ref<FileAccess> file = FileAccess::open(String(save_ram_path.c_str()), FileAccess::READ);
	if (file.is_null()) {
		return;
	}
	const uint64_t save_size = file->get_length();
	if (save_size == 0 || save_size > 64 * 1024 * 1024) {
		return;
	}
	PackedByteArray save_data = file->get_buffer(save_size);
	if (save_data.is_empty()) {
		return;
	}
	const size_t bytes_to_copy = std::min(memory_size, static_cast<size_t>(save_data.size()));
	std::memset(memory, 0, memory_size);
	std::memcpy(memory, save_data.ptr(), bytes_to_copy);
}


void LibretroSession::_save_save_ram() {
	if (!game_loaded || save_ram_path.empty() || !get_memory_data || !get_memory_size) {
		return;
	}
	const void *memory = get_memory_data(RETRO_MEMORY_SAVE_RAM);
	const size_t memory_size = get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (!memory || memory_size == 0) {
		return;
	}
	ActiveSessionScope active_scope(this);
	PackedByteArray save_data;
	save_data.resize(static_cast<int64_t>(memory_size));
	std::memcpy(save_data.ptrw(), memory, memory_size);
	Ref<FileAccess> file = FileAccess::open(String(save_ram_path.c_str()), FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_buffer(save_data);
	}
}

int LibretroSession::get_save_state_size() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!serialize_size) {
		last_error = "This core does not support save states.";
		return 0;
	}
	if (!game_loaded) {
		last_error = "Load a game before querying the save state size.";
		return 0;
	}
	ActiveSessionScope active_scope(this);
	const size_t size = serialize_size();
	if (size == 0) {
		last_error = "The core reported an empty save state.";
		return 0;
	}
	if (size > SAVE_STATE_CAP) {
		last_error = "The core reported a save state larger than the supported cap.";
		return 0;
	}
	return static_cast<int>(size);
}

PackedByteArray LibretroSession::create_save_state() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!serialize_size || !serialize) {
		last_error = "This core does not support save states.";
		return PackedByteArray();
	}
	if (!game_loaded) {
		last_error = "Load a game before creating a save state.";
		return PackedByteArray();
	}
	PackedByteArray state;
	{
		ActiveSessionScope active_scope(this);
		const size_t size = serialize_size();
		// Both guards keep a null buffer pointer out of the core: ptrw() on an
		// empty array is null, and a core reads whatever size it is handed.
		if (size == 0) {
			last_error = "The core reported an empty save state.";
			return PackedByteArray();
		}
		if (size > SAVE_STATE_CAP) {
			last_error = "The core reported a save state larger than the supported cap.";
			return PackedByteArray();
		}
		state.resize(static_cast<int64_t>(size));
		if (!state.ptrw() || !serialize(state.ptrw(), size)) {
			last_error = "The core failed to serialize its state.";
			state.clear();
			return state;
		}
	}
	return state;
}

bool LibretroSession::restore_save_state(const PackedByteArray &p_state) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!unserialize) {
		last_error = "This core does not support save states.";
		return false;
	}
	if (!game_loaded) {
		last_error = "Load a game before restoring a save state.";
		return false;
	}
	const int64_t state_size = p_state.size();
	// A null buffer pointer never reaches the core: most cores copy from the
	// state without looking at a size they cannot trust.
	if (state_size <= 0 || !p_state.ptr()) {
		last_error = "The save state is empty.";
		return false;
	}
	if (static_cast<uint64_t>(state_size) > SAVE_STATE_CAP) {
		last_error = "The save state is larger than the supported cap.";
		return false;
	}
	ActiveSessionScope active_scope(this);
	// Unless the core declared variable-sized states, it expects exactly the
	// size it reports now; anything else is a truncated or foreign state that
	// it would read past the end of.
	if (serialize_size && !(serialization_quirks.load() & RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE)) {
		const size_t expected = serialize_size();
		if (expected != 0 && static_cast<size_t>(state_size) != expected) {
			last_error = "The save state does not match the size this core expects.";
			return false;
		}
	}
	if (!unserialize(p_state.ptr(), static_cast<size_t>(state_size))) {
		last_error = "The core rejected the save state.";
		return false;
	}
	return true;
}

void LibretroSession::set_joypad_button(int p_port, int p_button_id, bool p_pressed) {
	std::lock_guard<std::mutex> input_lock(input_mutex);
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return;
	}
	if (p_button_id >= 0 && p_button_id < static_cast<int>(port_buttons[p_port].size())) {
		port_buttons[p_port][p_button_id] = p_pressed;
	}
}

void LibretroSession::set_analog_axis(int p_port, int p_axis_id, float p_value) {
	std::lock_guard<std::mutex> input_lock(input_mutex);
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return;
	}
	if (p_axis_id < 0 || p_axis_id >= static_cast<int>(port_axes[p_port].size())) {
		return;
	}
	port_axes[p_port][p_axis_id] = godot_libretro_host::scale_absolute_axis(p_value);
}

bool LibretroSession::_set_sensor_state(unsigned p_port, enum retro_sensor_action p_action, unsigned p_rate) {
	(void)p_rate;
	if (p_port >= MAX_PLAYERS) {
		return false;
	}
	switch (p_action) {
		case RETRO_SENSOR_ACCELEROMETER_ENABLE:
		case RETRO_SENSOR_ACCELEROMETER_DISABLE:
		case RETRO_SENSOR_GYROSCOPE_ENABLE:
		case RETRO_SENSOR_GYROSCOPE_DISABLE:
			return true;
		default:
			return false;
	}
}

float LibretroSession::_get_sensor_input(unsigned p_port, unsigned p_id) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (session == nullptr || p_port >= MAX_PLAYERS) {
		return 0.0f;
	}
	std::lock_guard<std::mutex> lock(session->sensor_mutex);
	switch (p_id) {
		case RETRO_SENSOR_ACCELEROMETER_X: return session->sensor_accel[p_port][0];
		case RETRO_SENSOR_ACCELEROMETER_Y: return session->sensor_accel[p_port][1];
		case RETRO_SENSOR_ACCELEROMETER_Z: return session->sensor_accel[p_port][2];
		case RETRO_SENSOR_GYROSCOPE_X: return session->sensor_gyro[p_port][0];
		case RETRO_SENSOR_GYROSCOPE_Y: return session->sensor_gyro[p_port][1];
		case RETRO_SENSOR_GYROSCOPE_Z: return session->sensor_gyro[p_port][2];
		default: return 0.0f;
	}
}

void LibretroSession::set_sensor(int p_port, const Vector3 &p_accel, const Vector3 &p_gyro) {
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return;
	}
	std::lock_guard<std::mutex> lock(sensor_mutex);
	sensor_accel[p_port] = { static_cast<float>(p_accel.x), static_cast<float>(p_accel.y), static_cast<float>(p_accel.z) };
	sensor_gyro[p_port] = { static_cast<float>(p_gyro.x), static_cast<float>(p_gyro.y), static_cast<float>(p_gyro.z) };
}

void LibretroSession::set_pointer(int p_port, const Vector2 &p_position, bool p_pressed) {
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return;
	}
	std::lock_guard<std::mutex> lock(input_mutex);
	port_pointer[p_port][0] = godot_libretro_host::scale_absolute_axis(p_position.x);
	port_pointer[p_port][1] = godot_libretro_host::scale_absolute_axis(p_position.y);
	port_pointer_pressed[p_port] = p_pressed;
}

void LibretroSession::set_lightgun(int p_port, const Vector2 &p_position, const Dictionary &p_buttons) {
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return;
	}
	const godot_libretro_host::LightgunButtons buttons = lightgun_buttons_from(p_buttons);
	std::lock_guard<std::mutex> lock(input_mutex);
	// Off the screen, the aim is the device's out-of-bounds point: a core that
	// ignores the flag still reads a position it cannot mistake for the middle
	// of the screen.
	port_lightgun[p_port][0] = buttons.offscreen ? -32768 : godot_libretro_host::scale_absolute_axis(p_position.x);
	port_lightgun[p_port][1] = buttons.offscreen ? -32768 : godot_libretro_host::scale_absolute_axis(p_position.y);
	port_lightgun_flags[p_port] = godot_libretro_host::pack_lightgun_flags(buttons);
}

bool LibretroSession::has_disk_control() const {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	return disk_control_taken;
}

bool LibretroSession::set_disk_ejected(bool p_ejected) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!game_loaded) {
		last_error = "No game is loaded.";
		return false;
	}
	if (!disk_control_taken || !core_initialized || !disk_control.set_eject_state) {
		last_error = "This core has no disc tray.";
		return false;
	}
	ActiveSessionScope active_scope(this);
	if (!disk_control.set_eject_state(p_ejected)) {
		last_error = "The core refused the tray change.";
		return false;
	}
	return true;
}

bool LibretroSession::is_disk_ejected() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	// The registration outlives a game, but its callbacks only run while one is
	// loaded: a core that installs the interface per game frees its own state on
	// unload, and calling it between games would reach freed memory.
	if (!disk_control_taken || !core_initialized || !game_loaded || !disk_control.get_eject_state) {
		return false;
	}
	ActiveSessionScope active_scope(this);
	return disk_control.get_eject_state();
}

int LibretroSession::get_disk_index() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!disk_control_taken || !core_initialized || !game_loaded || !disk_control.get_image_index) {
		return -1;
	}
	ActiveSessionScope active_scope(this);
	return static_cast<int>(disk_control.get_image_index());
}

int LibretroSession::get_disk_count() {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!disk_control_taken || !core_initialized || !game_loaded || !disk_control.get_num_images) {
		return 0;
	}
	ActiveSessionScope active_scope(this);
	return static_cast<int>(disk_control.get_num_images());
}


void LibretroSession::close_disk_tray() {
	// Closing after a failure must not replace the reason the swap failed.
	if (disk_control.set_eject_state) {
		disk_control.set_eject_state(false);
	}
}

Dictionary LibretroSession::get_disk_info() {
	Dictionary info;
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!disk_control_taken || !core_initialized) {
		return info;
	}
	// The interface is registered, so the tray is known; without a loaded game
	// its callbacks are not safe to call and the tray reports as empty. The
	// answer matches the client, which asks the same question over the wire.
	info["count"] = static_cast<int64_t>(0);
	info["index"] = static_cast<int64_t>(-1);
	info["ejected"] = false;
	if (!game_loaded) {
		return info;
	}
	ActiveSessionScope active_scope(this);
	info["count"] = static_cast<int64_t>(disk_control.get_num_images ? disk_control.get_num_images() : 0);
	info["index"] = static_cast<int64_t>(disk_control.get_image_index ? static_cast<int>(disk_control.get_image_index()) : -1);
	info["ejected"] = disk_control.get_eject_state && disk_control.get_eject_state();
	return info;
}

bool LibretroSession::set_disk_index(int p_index) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!game_loaded) {
		last_error = "No game is loaded.";
		return false;
	}
	if (!disk_control_taken || !core_initialized || !disk_control.set_image_index) {
		last_error = "This core has no disc tray.";
		return false;
	}
	if (p_index < 0) {
		last_error = "A disc index cannot be negative.";
		return false;
	}
	ActiveSessionScope active_scope(this);
	// The interface only accepts an index while the tray is open; the caller
	// drives the ejection, so the console sees a physical disc change.
	if (!disk_control.set_image_index(static_cast<unsigned>(p_index))) {
		last_error = "The core refused the disc index.";
		return false;
	}
	return true;
}

bool LibretroSession::replace_disk(const String &p_path) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (!game_loaded) {
		last_error = "No game is loaded.";
		return false;
	}
	if (!disk_control_taken || !core_initialized || !disk_control.replace_image_index) {
		last_error = "This core has no disc tray.";
		return false;
	}
	if (p_path.is_empty()) {
		last_error = "Name the disc image to insert.";
		return false;
	}
	ActiveSessionScope active_scope(this);
	// The slot and the count are read before the tray opens: an open tray may
	// report "no image", which would send the new disc to the first slot instead
	// of the one the game is on.
	unsigned index = disk_control.get_image_index ? disk_control.get_image_index() : 0;
	const unsigned count = disk_control.get_num_images ? disk_control.get_num_images() : 0;
	// The physical sequence of a disc change starts by opening the tray, and the
	// interface replaces an image only in an open one: a refused ejection stops
	// the swap instead of touching the core anyway.
	if (!set_disk_ejected(true)) {
		return false;
	}
	// The core opens game.path itself, so it gets a filesystem path even when
	// the caller handed over a res:// or user:// one. Both the path and the bytes
	// stay local until the core accepts them: publishing them first would free the
	// previous image while the core may still hold its pointer.
	const String disk_path = ProjectSettings::get_singleton()->globalize_path(p_path);
	std::string new_path = disk_path.utf8().get_data();
	PackedByteArray new_data;
	// The interface takes the same game info retro_load_game does: the API wants
	// the content in info.data unless the core declares need_fullpath, and past
	// the cap the image is offered by path only, exactly like a ROM.
	if (!core_needs_fullpath) {
		// The bytes come from the resource, exactly as load_game() reads the ROM:
		// an exported game keeps its discs in the pack, where only the res://
		// path resolves. info.path still carries the filesystem path a core opens.
		Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
		if (file.is_null()) {
			last_error = "Could not open the new disk image: " + std::string(disk_path.utf8().get_data());
			close_disk_tray();
			return false;
		}
		const uint64_t file_size = file->get_length();
		if (file_size == 0) {
			last_error = "The disc image is empty.";
			close_disk_tray();
			return false;
		}
		if (file_size > ROM_DATA_CAP) {
			// The core reads its content from memory, so a path alone is not a disc:
			// refuse it instead of handing over an empty image.
			last_error = "Content is too large for the in-memory path.";
			close_disk_tray();
			return false;
		}
		{
			new_data = file->get_buffer(static_cast<int64_t>(file_size));
			if (new_data.size() != static_cast<int64_t>(file_size)) {
				last_error = "Could not read the complete disk image.";
				close_disk_tray();
				return false;
			}
		}
	}
	// The image the core is handed has to stay where it is: the previous
	// generation moves aside, the new one becomes the member, and only then are
	// the pointers taken, so a core that keeps them reads live memory (a small
	// string moved into a member would leave the local's buffer behind).
	// Bounded like the out-of-process side: a core that keeps a pointer from many
	// disc changes back is beyond the interface's contract, and an unbounded list
	// would grow on every rejected attempt.
	while (retired_disk_images.size() + 1 > RETIRED_IMAGES_MAX) {
		retired_disk_images.erase(retired_disk_images.begin());
	}
	retired_disk_images.emplace_back(std::move(disk_image_path), disk_image_data);
	disk_image_path = std::move(new_path);
	// Moved, not copied: a shared buffer would make ptr() detach and copy the
	// whole image (up to the cap) while the tray is open.
	disk_image_data = std::move(new_data);
	retro_game_info info = {};
	info.path = disk_image_path.c_str();
	info.data = disk_image_data.size() > 0 ? disk_image_data.ptr() : nullptr;
	info.size = static_cast<size_t>(disk_image_data.size());
	if (index >= count) {
		// The drive reported no image before opening (the caller took the disc
		// out): the new one goes into the first slot, the only one it can take.
		index = 0;
	}
	const bool replaced = disk_control.replace_image_index(index, &info);
	// Close it even when the core refused the image: a failed swap must not
	// leave the console with its tray open. A core may refuse to close at once
	// (it waits for the disc to spin down), which is not the swap failing: the
	// caller reads the tray through is_disk_ejected().
	close_disk_tray();
	if (!replaced) {
		last_error = "The core rejected the new disc image.";
		return false;
	}
	return true;
}

void LibretroSession::set_controller_port_device(int p_port, unsigned p_device) {
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS) || controller_port_device == nullptr || !core_initialized) {
		return;
	}
	ActiveSessionScope active_scope(this);
	{
		std::lock_guard<std::mutex> input_lock(input_mutex);
		port_wiring[p_port] = p_device;
	}
	controller_port_device(static_cast<unsigned>(p_port), p_device);
}

bool LibretroSession::get_joypad_button(int p_port, int p_button_id) const {
	std::lock_guard<std::mutex> input_lock(input_mutex);
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS) || p_button_id < 0 || p_button_id >= static_cast<int>(port_buttons[p_port].size())) {
		return false;
	}
	return port_buttons[p_port][p_button_id];
}

float LibretroSession::get_analog_axis(int p_port, int p_axis) const {
	std::lock_guard<std::mutex> input_lock(input_mutex);
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS) || p_axis < 0 || p_axis >= static_cast<int>(port_axes[p_port].size())) {
		return 0.0f;
	}
	return static_cast<float>(port_axes[p_port][p_axis]) / 32767.0f;
}

Vector2 LibretroSession::get_rumble(int p_port) const {
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return Vector2();
	}
	std::lock_guard<std::mutex> lock(rumble_mutex);
	return Vector2(port_rumble[p_port][0], port_rumble[p_port][1]);
}

bool LibretroSession::has_rumble_interface() const {
	return rumble_interface_taken;
}

void LibretroSession::set_core_option(const String &p_key, const String &p_value) {
	const std::string key = p_key.utf8().get_data();
	const std::string value = p_value.utf8().get_data();
	if (key.empty()) {
		return;
	}
	std::lock_guard<std::mutex> lock(options_mutex);
	if (value.empty()) {
		if (core_option_overrides.erase(key) > 0) {
			core_options_dirty = true;
		}
	} else {
		const auto existing = core_option_overrides.find(key);
		if (existing == core_option_overrides.end() || existing->second != value) {
			core_option_overrides[key] = value;
			// The core only re-reads its options when it is told they changed.
			core_options_dirty = true;
		}
	}
}

String LibretroSession::get_core_option(const String &p_key) const {
	const std::string key = p_key.utf8().get_data();
	std::lock_guard<std::mutex> lock(options_mutex);
	const auto override = core_option_overrides.find(key);
	if (override != core_option_overrides.end()) {
		return String(override->second.c_str());
	}
	const auto fallback = core_option_defaults.find(key);
	if (fallback != core_option_defaults.end()) {
		return String(fallback->second.c_str());
	}
	return String();
}

void LibretroSession::_store_core_option_variable(const retro_variable *p_variable) {
	if (!p_variable || !p_variable->key || !p_variable->value) {
		return;
	}
	// Old frontend path: "Description; value|value|...". Each token is both
	// the stored value and its label; a core with human labels publishes
	// them through the option definitions below.
	const std::string text = p_variable->value;
	const size_t separator = text.find("; ");
	if (separator == std::string::npos) {
		return;
	}
	const std::string description = text.substr(0, separator);
	std::string remaining = text.substr(separator + 2);
	std::vector<CoreOptionValue> values;
	size_t start = 0;
	while (start <= remaining.size()) {
		const size_t pipe = remaining.find('|', start);
		std::string value = remaining.substr(start, pipe == std::string::npos ? std::string::npos : pipe - start);
		value.erase(0, value.find_first_not_of(' '));
		if (!value.empty()) {
			value.erase(value.find_last_not_of(' ') + 1);
			values.push_back({ value, value });
		}
		if (pipe == std::string::npos) {
			break;
		}
		start = pipe + 1;
	}
	if (values.empty()) {
		return;
	}
	CoreOptionDefinition definition;
	definition.description = description;
	definition.values = values;
	std::lock_guard<std::mutex> lock(options_mutex);
	core_option_defaults[p_variable->key] = values.front().value;
	core_option_definitions[p_variable->key] = definition;
}


void LibretroSession::_store_core_option_values(const std::string &p_key, const std::string &p_description,
		const retro_core_option_value *p_values, const char *p_default_value,
		const char *p_category_key) {
	if (p_key.empty()) {
		return;
	}
	CoreOptionDefinition definition;
	definition.description = p_description;
	for (size_t index = 0; p_values && index < RETRO_NUM_CORE_OPTION_VALUES_MAX && p_values[index].value; index++) {
		if (!p_values[index].value[0]) {
			break;
		}
		CoreOptionValue value;
		value.value = p_values[index].value;
		value.label = p_values[index].label && p_values[index].label[0] ? p_values[index].label : value.value;
		definition.values.push_back(value);
	}
	if (definition.values.empty()) {
		return;
	}
	const std::string default_value = p_default_value && p_default_value[0] ? p_default_value : definition.values.front().value;
	std::lock_guard<std::mutex> lock(options_mutex);
	if (p_category_key && p_category_key[0]) {
		definition.category_key = p_category_key;
		const auto category = core_option_categories.find(definition.category_key);
		if (category != core_option_categories.end()) {
			definition.category_label = category->second.label;
			definition.category_order = category->second.order;
		} else {
			// A category the core referenced but did not declare: show its
			// key rather than dropping the option from its group.
			definition.category_label = definition.category_key;
		}
	}
	core_option_defaults[p_key] = default_value;
	core_option_definitions[p_key] = definition;
}


void LibretroSession::_store_core_option_categories(const retro_core_option_v2_category *p_categories) {
	std::lock_guard<std::mutex> lock(options_mutex);
	core_option_categories.clear();
	int order = 0;
	for (const retro_core_option_v2_category *category = p_categories;
			category && category->key; ++category, ++order) {
		CoreOptionCategory stored;
		stored.order = order;
		stored.label = category->desc && category->desc[0] ? category->desc : category->key;
		core_option_categories[category->key] = stored;
	}
}

// The name a menu that groups by category shows. A v2 core sets
// desc_categorized to the short label that fits inside the category: an option
// is "Scale" under "HD Mode 7", not "HD Mode 7 - Scale". desc carries the
// standalone name a flat list needs. libretro's rule: desc wins when either it
// or category_key is empty.
static const char *core_option_name(const retro_core_option_v2_definition &p_definition) {
	const bool categorized = p_definition.category_key && p_definition.category_key[0]
			&& p_definition.desc_categorized && p_definition.desc_categorized[0];
	if (categorized) {
		return p_definition.desc_categorized;
	}
	return p_definition.desc ? p_definition.desc : "";
}


void LibretroSession::_store_core_option_definition(const retro_core_option_definition *p_definition) {
	if (!p_definition || !p_definition->key) {
		return;
	}
	_store_core_option_values(p_definition->key, p_definition->desc ? p_definition->desc : "",
			p_definition->values, p_definition->default_value);
}


void LibretroSession::_store_core_option_v2_definition(const retro_core_option_v2_definition *p_definition) {
	if (!p_definition || !p_definition->key) {
		return;
	}
	_store_core_option_values(p_definition->key, core_option_name(*p_definition),
			p_definition->values, p_definition->default_value, p_definition->category_key);
}

Dictionary LibretroSession::get_core_options() const {
	std::lock_guard<std::mutex> lock(options_mutex);
	Dictionary result;
	for (const auto &entry : core_option_definitions) {
		Dictionary option;
		option["description"] = String(entry.second.description.c_str());
		option["category"] = String(entry.second.category_key.c_str());
		option["category_label"] = String(entry.second.category_label.c_str());
		option["category_order"] = entry.second.category_order;
		PackedStringArray values;
		PackedStringArray labels;
		for (const auto &value : entry.second.values) {
			values.push_back(String(value.value.c_str()));
			labels.push_back(String(value.label.c_str()));
		}
		option["values"] = values;
		option["labels"] = labels;
		const auto fallback = core_option_defaults.find(entry.first);
		option["default"] = fallback != core_option_defaults.end() ? String(fallback->second.c_str()) : String();
		result[String(entry.first.c_str())] = option;
	}
	return result;
}

Array LibretroSession::get_port_devices(int p_port) const {
	Array result;
	if (p_port < 0 || p_port >= static_cast<int>(MAX_PLAYERS)) {
		return result;
	}
	std::lock_guard<std::mutex> lock(options_mutex);
	for (const auto &device : port_devices[p_port]) {
		Dictionary entry;
		entry["id"] = static_cast<int>(device.id);
		entry["label"] = String(device.label.c_str());
		result.push_back(entry);
	}
	return result;
}


PackedByteArray LibretroSession::get_video_frame() const {
	std::lock_guard<std::mutex> lock(output_mutex);
	PackedByteArray result;
	result.resize(static_cast<int64_t>(video_rgba.size()));
	if (!video_rgba.empty()) {
		std::memcpy(result.ptrw(), video_rgba.data(), video_rgba.size());
	}
	return result;
}

PackedVector2Array LibretroSession::get_audio_buffer() {
	std::lock_guard<std::mutex> lock(audio_mutex);
	PackedVector2Array result;
	const int frame_count = static_cast<int>(audio_ring.size() / 2);
	result.resize(frame_count);
	Vector2 *output = result.ptrw();
	for (int index = 0; index < frame_count; index++) {
		output[index] = Vector2(
				static_cast<float>(audio_ring[index * 2]) / 32768.0f,
				static_cast<float>(audio_ring[index * 2 + 1]) / 32768.0f);
	}
	audio_ring.clear();
	return result;
}

String LibretroSession::get_last_error() const {
	// Every writer holds core_mutex; the copy here closes the race with a
	// load running on another thread.
	std::lock_guard<std::recursive_mutex> core_lock(core_mutex);
	return String(last_error.c_str());
}
String LibretroSession::get_core_name() const { return String(core_name.c_str()); }
String LibretroSession::get_core_version() const { return String(core_version.c_str()); }
String LibretroSession::get_core_extensions() const { return String(core_extensions.c_str()); }
unsigned LibretroSession::get_video_width() const {
	return video_width.load();
}

unsigned LibretroSession::get_video_height() const {
	return video_height.load();
}

unsigned LibretroSession::get_video_frames_received() const {
	return video_frames_received.load();
}
double LibretroSession::get_frames_per_second() const { return frames_per_second.load(); }
double LibretroSession::get_audio_sample_rate() const { return audio_sample_rate.load(); }
bool LibretroSession::is_core_loaded() const { return core_initialized; }
bool LibretroSession::is_game_loaded() const { return game_loaded; }

bool LibretroSession::_set_rumble_state(unsigned p_port, retro_rumble_effect p_effect, uint16_t p_strength) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (session == nullptr || p_port >= MAX_PLAYERS || (p_effect != RETRO_RUMBLE_STRONG && p_effect != RETRO_RUMBLE_WEAK)) {
		return false;
	}
	std::lock_guard<std::mutex> lock(session->rumble_mutex);
	session->port_rumble[p_port][p_effect == RETRO_RUMBLE_STRONG ? 0 : 1] = static_cast<float>(p_strength) / 65535.0f;
	return true;
}

// Names the environment commands the trace logs. Unknown ids stay in hex, so
// a command this build does not handle is still identifiable.
static const char *environment_command_name(unsigned p_command) {
	switch (p_command) {
		case RETRO_ENVIRONMENT_SET_ROTATION: return "SET_ROTATION";
		case RETRO_ENVIRONMENT_GET_OVERSCAN: return "GET_OVERSCAN";
		case RETRO_ENVIRONMENT_GET_CAN_DUPE: return "GET_CAN_DUPE";
		case RETRO_ENVIRONMENT_SET_MESSAGE: return "SET_MESSAGE";
		case RETRO_ENVIRONMENT_SHUTDOWN: return "SHUTDOWN";
		case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL: return "SET_PERFORMANCE_LEVEL";
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: return "GET_SYSTEM_DIRECTORY";
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: return "SET_PIXEL_FORMAT";
		case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS: return "SET_INPUT_DESCRIPTORS";
		case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK: return "SET_KEYBOARD_CALLBACK";
		case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: return "GET_DISK_CONTROL_INTERFACE_VERSION";
		case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE: return "SET_DISK_CONTROL_INTERFACE";
		case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: return "SET_DISK_CONTROL_EXT_INTERFACE";
		case RETRO_ENVIRONMENT_SET_HW_RENDER: return "SET_HW_RENDER";
		case RETRO_ENVIRONMENT_GET_VARIABLE: return "GET_VARIABLE";
		case RETRO_ENVIRONMENT_SET_VARIABLES: return "SET_VARIABLES";
		case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: return "GET_VARIABLE_UPDATE";
		case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: return "SET_SUPPORT_NO_GAME";
		case RETRO_ENVIRONMENT_GET_LIBRETRO_PATH: return "GET_LIBRETRO_PATH";
		case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK: return "SET_FRAME_TIME_CALLBACK";
		case RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK: return "SET_AUDIO_CALLBACK";
		case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE: return "GET_RUMBLE_INTERFACE";
		case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE: return "GET_SENSOR_INTERFACE";
		case RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE: return "GET_CAMERA_INTERFACE";
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: return "GET_LOG_INTERFACE";
		case RETRO_ENVIRONMENT_GET_PERF_INTERFACE: return "GET_PERF_INTERFACE";
		case RETRO_ENVIRONMENT_GET_LOCATION_INTERFACE: return "GET_LOCATION_INTERFACE";
		case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY: return "GET_CORE_ASSETS_DIRECTORY";
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: return "GET_SAVE_DIRECTORY";
		case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: return "SET_SYSTEM_AV_INFO";
		case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO: return "SET_CONTROLLER_INFO";
		case RETRO_ENVIRONMENT_SET_MEMORY_MAPS: return "SET_MEMORY_MAPS";
		case RETRO_ENVIRONMENT_SET_GEOMETRY: return "SET_GEOMETRY";
		case RETRO_ENVIRONMENT_GET_USERNAME: return "GET_USERNAME";
		case RETRO_ENVIRONMENT_GET_LANGUAGE: return "GET_LANGUAGE";
		case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE: return "GET_HW_RENDER_INTERFACE";
		case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE: return "SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE";
		case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS: return "SET_SERIALIZATION_QUIRKS";
		case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS_2: return "SET_SERIALIZATION_QUIRKS_2";
		case RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT: return "GET_SAVESTATE_CONTEXT";
		case RETRO_ENVIRONMENT_GET_JIT_CAPABLE: return "GET_JIT_CAPABLE";
		case RETRO_ENVIRONMENT_GET_DEVICE_POWER: return "GET_DEVICE_POWER";
		default: return nullptr;
	}
}

bool LibretroSession::_environment_callback(unsigned p_command, void *p_data) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	// The core may ask from its own thread: scope the session around the
	// answer too, so nested calls resolve to the same core.
	ActiveSessionScope active_scope(session);
	const bool result = _environment_callback_impl(p_command, p_data);
	if (session && session->environment_trace) {
		session->_trace_environment(p_command, p_data, result);
	}
	return result;
}

void LibretroSession::_trace_line(const std::string &p_line) {
	std::lock_guard<std::mutex> lock(log_mutex);
	env_trace_lines.push_back(p_line);
	while (env_trace_lines.size() > ENV_TRACE_LINES_MAX) {
		env_trace_lines.pop_front();
	}
	fprintf(stderr, "Frontend [env] %s\n", p_line.c_str());
}

void LibretroSession::_trace_environment(unsigned p_command, void *p_data, bool p_result) {
	char detail[192];
	char command[48];
	if (const char *name = environment_command_name(p_command)) {
		snprintf(command, sizeof(command), "%s", name);
	} else {
		snprintf(command, sizeof(command), "0x%04X", p_command);
	}
	std::string line = command;
	switch (p_command) {
		case RETRO_ENVIRONMENT_SET_HW_RENDER:
			if (p_data) {
				const auto *request = static_cast<const retro_hw_render_callback *>(p_data);
				snprintf(detail, sizeof(detail), " context=%u version=%u.%u",
						static_cast<unsigned>(request->context_type),
						static_cast<unsigned>(request->version_major),
						static_cast<unsigned>(request->version_minor));
				line += detail;
			}
			break;
		case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
			if (p_data) {
				const auto *negotiation =
						static_cast<const retro_hw_render_context_negotiation_interface_vulkan *>(p_data);
				snprintf(detail, sizeof(detail), " type=%u version=%u create_device=%d",
						static_cast<unsigned>(negotiation->interface_type),
						static_cast<unsigned>(negotiation->interface_version),
						negotiation->create_device ? 1 : 0);
				line += detail;
			}
			break;
		default:
			break;
	}
	line += p_result ? " -> true" : " -> false";
	_trace_line(line);
}

bool LibretroSession::_environment_callback_impl(unsigned p_command, void *p_data) {
	if (!active_session) {
		return false;
	}
	switch (p_command) {
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
			if (!p_data) {
				return false;
			}
			const auto format = *static_cast<retro_pixel_format *>(p_data);
			if (format != RETRO_PIXEL_FORMAT_0RGB1555 && format != RETRO_PIXEL_FORMAT_RGB565 && format != RETRO_PIXEL_FORMAT_XRGB8888) {
				return false;
			}
			active_session->pixel_format.store(format);
			return true;
		}
		case RETRO_ENVIRONMENT_GET_CAN_DUPE:
			if (p_data) {
				// Some cores refuse to load without dupe
				// support; repeated frames re-expose the last buffer.
				*static_cast<bool *>(p_data) = true;
				return true;
			}
			return false;
		case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE: {
			if (!p_data) {
				return false;
			}
			auto *rumble = static_cast<struct retro_rumble_interface *>(p_data);
			rumble->set_rumble_state = &LibretroSession::_set_rumble_state;
			active_session->rumble_interface_taken = true;
			return true;
		}
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
			if (p_data) {
				*static_cast<const char **>(p_data) = active_session->system_directory.c_str();
				return true;
			}
			return false;
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			if (p_data) {
				// Cores that persist their own state (e.g. bsnes) store
				// their saves under this directory; serve the same
				// <core id> subfolder the extension uses for its own
				// SRAM sidecar (save_ram_path) so that every core's
				// saves share one layout.
				*static_cast<const char **>(p_data) = active_session->save_directory_core.c_str();
				return true;
			}
			return false;
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: {
			if (!p_data) {
				return false;
			}
			retro_log_callback *log = static_cast<retro_log_callback *>(p_data);
			log->log = _log_callback;
			return true;
		}
		case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
			// Offer the v2 definitions: each value carries a label, so a
			// core with numeric values (a language index, for instance)
			// still shows words. A core that predates v2 keeps using
			// SET_VARIABLES.
			if (p_data) {
				*static_cast<unsigned *>(p_data) = 2;
				return true;
			}
			return false;
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS: {
			if (!p_data) {
				return false;
			}
			const auto *definitions = static_cast<const retro_core_option_definition *>(p_data);
			for (; definitions->key; ++definitions) {
				active_session->_store_core_option_definition(definitions);
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL: {
			if (!p_data) {
				return false;
			}
			const auto *intl = static_cast<const retro_core_options_intl *>(p_data);
			const retro_core_option_definition *definitions = intl->us ? intl->us : intl->local;
			if (!definitions) {
				return false;
			}
			for (; definitions->key; ++definitions) {
				active_session->_store_core_option_definition(definitions);
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2: {
			if (!p_data) {
				return false;
			}
			const auto *options = static_cast<const retro_core_options_v2 *>(p_data);
			if (!options->definitions) {
				return false;
			}
			active_session->_store_core_option_categories(options->categories);
			for (const auto *definition = options->definitions; definition->key; ++definition) {
				active_session->_store_core_option_v2_definition(definition);
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL: {
			if (!p_data) {
				return false;
			}
			const auto *intl = static_cast<const retro_core_options_v2_intl *>(p_data);
			const retro_core_options_v2 *options = intl->us ? intl->us : intl->local;
			if (!options || !options->definitions) {
				return false;
			}
			active_session->_store_core_option_categories(options->categories);
			for (const auto *definition = options->definitions; definition->key; ++definition) {
				active_session->_store_core_option_v2_definition(definition);
			}
			return true;
		}
		case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: {
			if (!p_data) {
				return false;
			}
			// Version 1 means this frontend also takes the extended interface,
			// which carries image paths and labels; a core that asks prefers it.
			*static_cast<unsigned *>(p_data) = 1;
			return true;
		}
		case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE: {
			if (!p_data) {
				active_session->disk_control = {};
				active_session->disk_control_taken = false;
				return true;
			}
			active_session->disk_control = fold_disk_control(*static_cast<const retro_disk_control_callback *>(p_data));
			active_session->disk_control_taken = true;
			active_session->disk_control_from_load = active_session->in_load_game_callback;
			return true;
		}
		case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: {
			if (!p_data) {
				active_session->disk_control = {};
				active_session->disk_control_taken = false;
				return true;
			}
			active_session->disk_control = fold_disk_control(*static_cast<const retro_disk_control_ext_callback *>(p_data));
			active_session->disk_control_taken = true;
			active_session->disk_control_from_load = active_session->in_load_game_callback;
			return true;
		}
		case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO: {
			if (!p_data) {
				return false;
			}
			// The core lists the devices each port accepts (a pad and a
			// light gun, say); the menu offers exactly that list.
			const auto *info = static_cast<const retro_controller_info *>(p_data);
			std::lock_guard<std::mutex> lock(active_session->options_mutex);
			for (unsigned port = 0; port < MAX_PLAYERS; port++) {
				if (!info[port].types || info[port].num_types == 0) {
					break;
				}
				auto &devices = active_session->port_devices[port];
				devices.clear();
				for (unsigned index = 0; index < info[port].num_types; index++) {
					const retro_controller_description &type = info[port].types[index];
					if (!type.desc || !type.desc[0]) {
						continue;
					}
					devices.push_back({ type.id, type.desc });
				}
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_VARIABLES: {
			if (!p_data) {
				return false;
			}
			for (const retro_variable *variable = static_cast<const retro_variable *>(p_data); variable->key; ++variable) {
				active_session->_store_core_option_variable(variable);
			}
			return true;
		}
		case RETRO_ENVIRONMENT_GET_VARIABLE: {
			if (!p_data) {
				return false;
			}
			retro_variable *variable = static_cast<retro_variable *>(p_data);
			if (!variable->key) {
				return false;
			}
			const std::string key = variable->key;
			{
				std::lock_guard<std::mutex> lock(active_session->options_mutex);
				const auto override = active_session->core_option_overrides.find(key);
				if (override != active_session->core_option_overrides.end()) {
					active_session->core_option_value = override->second;
				} else {
					const auto fallback = active_session->core_option_defaults.find(key);
					if (fallback == active_session->core_option_defaults.end()) {
						return false;
					}
					active_session->core_option_value = fallback->second;
				}
			}
			// One buffer owned by the session: the pointer stays valid until
			// the next GET_VARIABLE instead of dangling into a cleared map.
			variable->value = active_session->core_option_value.c_str();
			return true;
		}
		case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
			if (p_data) {
				// One shot per change: the core re-reads its options after
				// this query and the flag is cleared here, as the API asks.
				*static_cast<bool *>(p_data) = active_session->core_options_dirty;
				active_session->core_options_dirty = false;
				return true;
			}
			return false;
		case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE: {
			if (!p_data) {
				return false;
			}
			auto *interface = static_cast<retro_sensor_interface *>(p_data);
			interface->set_sensor_state = &LibretroSession::_set_sensor_state;
			interface->get_sensor_input = &LibretroSession::_get_sensor_input;
			return true;
		}
		case RETRO_ENVIRONMENT_SET_HW_RENDER: {
			if (!p_data) {
				return false;
			}
			const retro_hw_render_callback *request = static_cast<const retro_hw_render_callback *>(p_data);
			if (request->context_type != RETRO_HW_CONTEXT_VULKAN) {
				return false;
			}
			active_session->hw_render_request = *request;
			active_session->hw_render_requested = true;
			// Cores order these two calls differently: some negotiate the
			// device first, some (mupen64plus_next) ask for hardware
			// rendering and only then hand over their negotiation
			// interface. Both are only recorded here; the device is built
			// once in _start_hw_render(), after retro_load_game returned,
			// because a core can unload its Vulkan function table while
			// probing its backend during the load (see _start_hw_render).
			if (!active_session->has_hw_negotiation) {
				// Request-first: the core decides before it hands the
				// negotiation over, so the answer is the acceptance made
				// before the device exists, as it always was.
				return true;
			}
			// Negotiation-first: answer with what the frontend can actually
			// provide, without building the device. A core that gets false
			// falls back to software instead of being stranded without a
			// context, and the probed instance is reused for the real device.
			std::string error;
			if (!active_session->vulkan_context.ensure_capable_device(&active_session->hw_negotiation, error)) {
				active_session->vulkan_context.shutdown();
				active_session->hw_render_requested = false;
				return false;
			}
			return true;
		}
		case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE: {
			if (!p_data) {
				return false;
			}
			active_session->hw_negotiation =
					*static_cast<const retro_hw_render_context_negotiation_interface_vulkan *>(p_data);
			active_session->has_hw_negotiation = true;
			// Recorded only: the device is built in _start_hw_render(), once
			// retro_load_game has returned (see the SET_HW_RENDER case).
			return true;
		}
		case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE: {
			if (!p_data) {
				return false;
			}
			const retro_hw_render_interface_vulkan *interface = active_session->vulkan_context.render_interface();
			if (!interface) {
				return false;
			}
			*static_cast<const retro_hw_render_interface_vulkan **>(p_data) = interface;
			return true;
		}
		case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
		case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS_2: {
			if (!p_data) {
				return false;
			}
			// The size is re-queried before every capture, so variable-sized
			// states are supported; the remaining bits describe core
			// restrictions the frontend only honors.
			uint64_t *quirks = static_cast<uint64_t *>(p_data);
			*quirks |= RETRO_SERIALIZATION_QUIRK_FRONT_VARIABLE_SIZE;
			// Kept to know whether an incoming state may legitimately differ
			// from the size the core reports right now.
			active_session->serialization_quirks.store(*quirks);
			return true;
		}
		case RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT: {
			if (p_data) {
				// No runahead or rollback: every capture is a portable,
				// load-anywhere state.
				*static_cast<retro_savestate_context *>(p_data) = RETRO_SAVESTATE_CONTEXT_NORMAL;
			}
			return true;
		}
		default:
			return false;
	}
}

void LibretroSession::_log_callback(retro_log_level p_level, const char *p_format, ...) {
	if (!p_format) {
		return;
	}
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	char buffer[1024];
	va_list args;
	va_start(args, p_format);
	vsnprintf(buffer, sizeof(buffer), p_format, args);
	va_end(args);
	if (session) {
		std::string line = buffer;
		while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
			line.pop_back();
		}
		std::lock_guard<std::mutex> lock(session->log_mutex);
		session->core_log_lines.push_back(line);
		while (session->core_log_lines.size() > CORE_LOG_LINES_MAX) {
			session->core_log_lines.pop_front();
		}
	}
	const char *prefix = "Libretro";
	switch (p_level) {
		case RETRO_LOG_DEBUG:
			prefix = "Libretro [debug]";
			break;
		case RETRO_LOG_INFO:
			prefix = "Libretro [info]";
			break;
		case RETRO_LOG_WARN:
			prefix = "Libretro [warn]";
			break;
		case RETRO_LOG_ERROR:
			prefix = "Libretro [error]";
			break;
		default:
			break;
	}
	// The interface leaves the line break to the core and not every core ends
	// its message with one: add the missing one here, or consecutive lines run
	// together.
	fprintf(stderr, "%s %s", prefix, buffer);
	size_t length = strlen(buffer);
	if (length == 0 || buffer[length - 1] != '\n') {
		fputc('\n', stderr);
	}
}

void LibretroSession::_video_refresh_callback(const void *p_data, unsigned p_width, unsigned p_height, size_t p_pitch) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (!session) {
		return;
	}
	if (p_data == RETRO_HW_FRAME_BUFFER_VALID) {
		session->_receive_hw_video(p_width, p_height);
		return;
	}
	session->_receive_video(p_data, p_width, p_height, p_pitch);
}

void LibretroSession::_receive_hw_video(unsigned p_width, unsigned p_height) {
	if (p_width == 0 || p_height == 0) {
		return;
	}
	std::string error;
	bool presented = false;
	{
		std::lock_guard<std::mutex> lock(output_mutex);
		if (vulkan_context.readback_frame(p_width, p_height, video_rgba, error)) {
			video_width = p_width;
			video_height = p_height;
			video_frames_received++;
			presented = video_frames_received == 1;
		}
		// Otherwise the previous frame stays on screen (dupe behavior).
	}
	if (presented && environment_trace) {
		char line[96];
		snprintf(line, sizeof(line), "first hardware frame %ux%u", p_width, p_height);
		_trace_line(line);
	}
	if (!error.empty()) {
		// Report a readback failure once: a broken core would flood the log.
		std::lock_guard<std::mutex> lock(log_mutex);
		if (error != hw_readback_error) {
			hw_readback_error = error;
			core_log_lines.push_back("Vulkan readback: " + error);
			while (core_log_lines.size() > CORE_LOG_LINES_MAX) {
				core_log_lines.pop_front();
			}
		}
	}
}

void LibretroSession::_audio_sample_callback(int16_t p_left, int16_t p_right) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (session) {
		session->_receive_audio(p_left, p_right);
	}
}

size_t LibretroSession::_audio_sample_batch_callback(const int16_t *p_data, size_t p_frames) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (session) {
		session->_receive_audio_batch(p_data, p_frames);
	}
	return p_frames;
}

void LibretroSession::_input_poll_callback() {}

int16_t LibretroSession::_input_state_callback(unsigned p_port, unsigned p_device, unsigned p_index, unsigned p_id) {
	LibretroSession *session = session_for_callback(__builtin_return_address(0));
	if (!session) {
		return 0;
	}
	std::lock_guard<std::mutex> input_lock(session->input_mutex);
	return session->_read_input(p_port, p_device, p_index, p_id);
}

void LibretroSession::_receive_video(const void *p_data, unsigned p_width, unsigned p_height, size_t p_pitch) {
	// Cap absurd geometry before the multiply below: a faulty core must not
	// turn a frame into a multi-gigabyte allocation.
	static constexpr unsigned FRAME_DIM_MAX = 8192;
	if (p_width == 0 || p_height == 0 || p_width > FRAME_DIM_MAX || p_height > FRAME_DIM_MAX) {
		return;
	}
	const retro_pixel_format format = pixel_format.load();
	const size_t bpp = (format == RETRO_PIXEL_FORMAT_XRGB8888) ? 4 : 2;
	if (p_pitch < static_cast<size_t>(p_width) * bpp) {
		return;
	}
	std::lock_guard<std::mutex> lock(output_mutex);
	if (!p_data) {
		// Duplicate frame: re-expose the previous buffer when one exists.
		if (!video_rgba.empty()) {
			video_frames_received++;
		}
		return;
	}
	video_width = p_width;
	video_height = p_height;
	video_rgba.resize(static_cast<size_t>(p_width) * p_height * 4);
	const auto *source = static_cast<const uint8_t *>(p_data);
	for (unsigned y = 0; y < p_height; y++) {
		const uint8_t *row = source + static_cast<size_t>(y) * p_pitch;
		for (unsigned x = 0; x < p_width; x++) {
			uint8_t *destination = &video_rgba[(static_cast<size_t>(y) * p_width + x) * 4];
			if (format == RETRO_PIXEL_FORMAT_XRGB8888) {
				uint32_t pixel;
				std::memcpy(&pixel, row + static_cast<size_t>(x) * 4, sizeof(pixel));
				destination[0] = static_cast<uint8_t>((pixel >> 16) & 0xFF);
				destination[1] = static_cast<uint8_t>((pixel >> 8) & 0xFF);
				destination[2] = static_cast<uint8_t>(pixel & 0xFF);
			} else {
				uint16_t pixel;
				std::memcpy(&pixel, row + static_cast<size_t>(x) * 2, sizeof(pixel));
				if (format == RETRO_PIXEL_FORMAT_RGB565) {
					destination[0] = expand_5bit((pixel >> 11) & 0x1F);
					destination[1] = expand_6bit((pixel >> 5) & 0x3F);
					destination[2] = expand_5bit(pixel & 0x1F);
				} else {
					destination[0] = expand_5bit((pixel >> 10) & 0x1F);
					destination[1] = expand_5bit((pixel >> 5) & 0x1F);
					destination[2] = expand_5bit(pixel & 0x1F);
				}
			}
			destination[3] = 255;
		}
	}
	video_frames_received++;
}

void LibretroSession::trim_audio_ring() {
	if (audio_ring.size() > AUDIO_RING_MAX_SAMPLES) {
		audio_ring.erase(audio_ring.begin(),
				audio_ring.begin() + (audio_ring.size() - AUDIO_RING_MAX_SAMPLES));
	}
}

void LibretroSession::_receive_audio(int16_t p_left, int16_t p_right) {
	std::lock_guard<std::mutex> lock(audio_mutex);
	audio_ring.push_back(p_left);
	audio_ring.push_back(p_right);
	trim_audio_ring();
}

void LibretroSession::_receive_audio_batch(const int16_t *p_data, size_t p_frames) {
	if (p_data && p_frames > 0) {
		if (environment_trace) {
			// A core can push silence without ever telling the frontend why;
			// the trace separates "no audio at all" from "silent samples".
			audio_trace_frames += p_frames;
			audio_trace_batches++;
			if (!audio_trace_nonzero) {
				for (size_t index = 0; index < p_frames * 2; index++) {
					if (p_data[index] != 0) {
						audio_trace_nonzero = true;
						break;
					}
				}
			}
			if (audio_trace_batches >= 60) {
				char line[128];
				snprintf(line, sizeof(line), "audio: %zu frames in %u batches, nonzero=%d",
						audio_trace_frames, audio_trace_batches, audio_trace_nonzero ? 1 : 0);
				_trace_line(line);
				audio_trace_frames = 0;
				audio_trace_batches = 0;
				audio_trace_nonzero = false;
			}
		}
		std::lock_guard<std::mutex> lock(audio_mutex);
		audio_ring.insert(audio_ring.end(), p_data, p_data + p_frames * 2);
		trim_audio_ring();
	}
}

int16_t LibretroSession::_read_input(unsigned p_port, unsigned p_device, unsigned p_index, unsigned p_id) const {
	if (p_port >= MAX_PLAYERS) {
		return 0;
	}
	const std::array<bool, 16> &buttons = port_buttons[p_port];
	if (p_device == RETRO_DEVICE_JOYPAD) {
		if (p_id == RETRO_DEVICE_ID_JOYPAD_MASK) {
			uint16_t mask = 0;
			for (unsigned index = 0; index < buttons.size(); index++) {
				if (buttons[index]) {
					mask |= static_cast<uint16_t>(1U << index);
				}
			}
			return static_cast<int16_t>(mask);
		}
		if (p_id < buttons.size()) {
			return buttons[p_id] ? 1 : 0;
		}
	}
	if (p_device == RETRO_DEVICE_ANALOG && p_index <= RETRO_DEVICE_INDEX_ANALOG_RIGHT && p_id <= RETRO_DEVICE_ID_ANALOG_Y) {
		unsigned axis = p_index * 2 + p_id;
		return port_axes[p_port][axis];
	}
	if (p_device == RETRO_DEVICE_POINTER && p_index == 0) {
		switch (p_id) {
			case RETRO_DEVICE_ID_POINTER_X: return port_pointer[p_port][0];
			case RETRO_DEVICE_ID_POINTER_Y: return port_pointer[p_port][1];
			case RETRO_DEVICE_ID_POINTER_PRESSED: return port_pointer_pressed[p_port] ? 1 : 0;
			case RETRO_DEVICE_ID_POINTER_COUNT: return port_pointer_pressed[p_port] ? 1 : 0;
			default: return 0;
		}
	}
	// One gun per port, at index 0, and only where the port is wired to it:
	// libretro tells cores to poll the base device with the base index, and a
	// port that carries a pad reports nothing for it. A specialised gun device
	// keeps the base device in its low bits, so RETRO_DEVICE_MASK is enough.
	if ((p_device & RETRO_DEVICE_MASK) == RETRO_DEVICE_LIGHTGUN && p_index == 0
			&& (port_wiring[p_port] & RETRO_DEVICE_MASK) == RETRO_DEVICE_LIGHTGUN) {
		return godot_libretro_host::lightgun_value(port_lightgun[p_port][0], port_lightgun[p_port][1],
				port_lightgun_flags[p_port], p_id);
	}
	return 0;
}

} // namespace godot
