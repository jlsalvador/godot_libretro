// godot_libretro core host: a small, Godot-free Libretro frontend.
//
// It loads one core/game, runs it on its own clock, answers a request/response
// protocol on the socketpair descriptor the frontend hands it at spawn, and
// exits when the client asks it to stop. Keeping the core in this process is
// what lets a crashing or hanging core be killed without taking the game down.

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <cstring>
#include <csignal>
#include <dlfcn.h>
#include <execinfo.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <libretro.h>
#include <libretro_vulkan.h>

#include "../src/core_host_protocol.h"
#include "../src/frontend_limits.h"
#include "../src/vulkan_context.h"

using namespace godot_libretro_host;

namespace {

constexpr size_t AUDIO_RING_MAX_SAMPLES = 96000;

// Largest content handed to a core in memory. Past it the core still gets the
// path, so a huge ROM or disc image does not turn into an allocation spike.
constexpr size_t MAX_CONTENT_SIZE = static_cast<size_t>(godot_libretro_host::MAX_CONTENT_BYTES);

struct Host;

// The name a menu that groups by category shows, the same rule the session
// applies: v2 cores set desc_categorized to the short label that fits inside
// its category, and desc to the standalone name. libretro says desc wins when
// either it or category_key is empty.
const char *option_name(const retro_core_option_v2_definition &p_definition) {
	const bool categorized = p_definition.category_key && p_definition.category_key[0]
			&& p_definition.desc_categorized && p_definition.desc_categorized[0];
	if (categorized) {
		return p_definition.desc_categorized;
	}
	return p_definition.desc ? p_definition.desc : "";
}

struct CoreCommand {
	uint32_t type = 0;
	std::vector<uint8_t> payload;
	std::promise<std::pair<int32_t, std::vector<uint8_t>>> result;
};

Host *g_host = nullptr;

void log_line(const char *format, ...) {
	va_list args;
	va_start(args, format);
	fprintf(stderr, "godot_libretro: ");
	vfprintf(stderr, format, args);
	fprintf(stderr, "\n");
	va_end(args);
	fflush(stderr);
}

// A crashing core kills only this helper, so the helper must say where it
// died: SIGSEGV inside a core leaves nothing else behind.
void crash_signal(int sig) {
	// Async-signal-safe only: no fprintf, no dladdr, no allocation.
	// backtrace_symbols_fd writes directly without allocating symbols.
	void *frames[64];
	const int count = backtrace(frames, 64);
	const char prefix[] = "godot_libretro: fatal signal; backtrace follows\n";
	(void)write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
	backtrace_symbols_fd(frames, count, STDERR_FILENO);
	signal(sig, SIG_DFL);
	raise(sig);
}

// Bisecting a core that dies without a usable signal handler: set
// ROOMSVR_HOST_TRACE=1 in the game's environment to log each start step.
bool trace_enabled() {
	static const bool enabled = getenv("ROOMSVR_HOST_TRACE") != nullptr;
	return enabled;
}

void install_crash_handlers() {
	for (int sig : { SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE }) {
		signal(sig, crash_signal);
	}
}


struct Host {
	// The frontend hands the host one end of a socketpair created before
	// fork: connected by construction, so there is nothing to listen for.
	int client_fd = -1;
	std::string system_directory;
	std::string save_directory;
	std::string core_path;

	void *core_handle = nullptr;
	bool core_initialized = false;
	std::atomic<bool> game_loaded{false};
	bool need_fullpath = false;
	bool logged_first_frame = false;

	void (*set_environment)(retro_environment_t) = nullptr;
	void (*set_video_refresh)(retro_video_refresh_t) = nullptr;
	void (*set_audio_sample)(retro_audio_sample_t) = nullptr;
	void (*set_audio_sample_batch)(retro_audio_sample_batch_t) = nullptr;
	void (*set_input_poll)(retro_input_poll_t) = nullptr;
	void (*set_input_state)(retro_input_state_t) = nullptr;
	void (*init_core)() = nullptr;
	void (*deinit_core)() = nullptr;
	void (*get_system_info)(retro_system_info *) = nullptr;
	void (*get_system_av_info)(retro_system_av_info *) = nullptr;
	bool (*load_game)(const retro_game_info *) = nullptr;
	void (*unload_game)() = nullptr;
	void (*run_core)() = nullptr;
	size_t (*serialize_size)() = nullptr;
	bool (*serialize)(void *, size_t) = nullptr;
	bool (*unserialize)(const void *, size_t) = nullptr;
	void (*set_controller_port_device)(unsigned, unsigned) = nullptr;

	std::string core_name;
	std::string core_version;
	std::string core_extensions;
	std::string core_id;
	std::string save_directory_core;
	std::string save_ram_path;
	void *(*get_memory_data)(unsigned) = nullptr;
	size_t (*get_memory_size)(unsigned) = nullptr;
	unsigned frames_since_save = 0;

	retro_pixel_format pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
	retro_hw_render_callback hw_render = {};
	retro_hw_render_context_negotiation_interface_vulkan negotiation = {};
	bool hw_requested = false;
	bool hw_started = false;
	bool has_negotiation = false;
	godot::VulkanContext vulkan;

	std::mutex video_mutex;
	std::vector<uint8_t> video_rgba;
	unsigned video_width = 0;
	unsigned video_height = 0;
	uint32_t frame_id = 0;

	std::mutex audio_mutex;
	std::deque<int16_t> audio;
	double audio_sample_rate = 48000.0;

	std::mutex input_mutex;
	InputState input = {};
	// Absolute pointer per port (x right, y down) for a frontend that aims
	// at a screen.
	int16_t pointer[4][2] = {};
	bool pointer_pressed[4] = {};
	// The device each port was wired to, so a core polls a device only where it
	// is declared.
	unsigned port_wiring[4] = { RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD };
	// Light gun state per port: the same absolute aim plus its buttons. Until
	// the client aims, the gun points off the screen, which is what a core that
	// checks the flag expects before the first report.
	int16_t lightgun[4][2] = {{ -32768, -32768 }, { -32768, -32768 }, { -32768, -32768 }, { -32768, -32768 }};
	uint32_t lightgun_flags[4] = { LIGHTGUN_OFFSCREEN, LIGHTGUN_OFFSCREEN, LIGHTGUN_OFFSCREEN, LIGHTGUN_OFFSCREEN };

	std::mutex sensor_mutex;
	float sensor_accel[4][3] = {};
	float sensor_gyro[4][3] = {};
	unsigned traced_sensor_frames = 0;

	// The disk-control interface the core installed, if any. The extended one
	// only adds optional entries to the classic set, so both land in one set of
	// pointers and the tray code never branches on which one arrived. Its
	// callbacks can only run on the emulation thread, with the core commands.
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
	static DiskControl fold_disk_control(const retro_disk_control_callback &p_callback) {
		DiskControl control;
		control.set_eject_state = p_callback.set_eject_state;
		control.get_eject_state = p_callback.get_eject_state;
		control.get_image_index = p_callback.get_image_index;
		control.set_image_index = p_callback.set_image_index;
		control.get_num_images = p_callback.get_num_images;
		control.replace_image_index = p_callback.replace_image_index;
		return control;
	}
	static DiskControl fold_disk_control(const retro_disk_control_ext_callback &p_callback) {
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
	// The path and the bytes of the disc image the core was last handed: the
	// interface borrows them for the call, and a core may hold on to either.
	std::string disk_image_path;
	std::vector<uint8_t> disk_image_content;
	// Every image handed over before it, kept alive until the core closes: a core
	// may still hold a pointer it was given.
	std::vector<std::pair<std::string, std::vector<uint8_t>>> retired_disk_images;

	std::mutex options_mutex;
	std::map<std::string, std::string> option_defaults;
	std::map<std::string, std::string> option_values;
	// Stable storage for the last GET_VARIABLE answer: the returned pointer
	// must outlive the options lock, and a later rehash must not move it.
	std::string last_variable;
	struct OptionValue {
		std::string value;
		std::string label;
	};
	struct OptionDefinition {
		std::string description;
		std::string category_key;
		std::string category_label;
		int category_order = -1;
		std::vector<OptionValue> values;
	};
	struct OptionCategory {
		int order = -1;
		std::string label;
	};
	std::map<std::string, OptionDefinition> option_definitions;
	std::map<std::string, OptionCategory> option_categories;
	struct PortDeviceOption {
		unsigned id = 0;
		std::string label;
	};
	std::array<std::vector<PortDeviceOption>, 4> port_devices;
	std::atomic<bool> options_dirty{false};

	std::mutex rumble_mutex;
	RumbleState rumble = {};

	double fps = 60.0;
	unsigned base_width = 0;
	unsigned base_height = 0;
	uint64_t serialization_quirks = 0;
	std::atomic<bool> quit_requested{false};

	// Emulation runs on its own thread; the client thread only reads the
	// published frame/audio buffers and enqueues the calls that touch the
	// core, so a long core frame never blocks a client request.
	std::thread emu_thread;
	std::mutex command_mutex;
	std::condition_variable command_cv;
	std::deque<std::shared_ptr<CoreCommand>> core_commands;
	std::atomic<bool> stop_emu{false};

	// ---- callbacks -----------------------------------------------------

	static bool RETRO_CALLCONV sensor_set_state_cb(unsigned port, enum retro_sensor_action action, unsigned rate) {
		(void)rate;
		if (!g_host || port >= 4) {
			return false;
		}
		switch (action) {
			case RETRO_SENSOR_ACCELEROMETER_ENABLE:
				if (trace_enabled()) {
					log_line("trace: accelerometer enabled on port %u", port);
				}
				return true;
			case RETRO_SENSOR_GYROSCOPE_ENABLE:
				if (trace_enabled()) {
					log_line("trace: gyroscope enabled on port %u", port);
				}
				return true;
			case RETRO_SENSOR_ACCELEROMETER_DISABLE:
			case RETRO_SENSOR_GYROSCOPE_DISABLE:
				return true;
			default:
				return false;
		}
	}

	static float RETRO_CALLCONV sensor_get_input_cb(unsigned port, unsigned id) {
		if (!g_host || port >= 4) {
			return 0.0f;
		}
		std::lock_guard<std::mutex> lock(g_host->sensor_mutex);
		switch (id) {
			case RETRO_SENSOR_ACCELEROMETER_X: return g_host->sensor_accel[port][0];
			case RETRO_SENSOR_ACCELEROMETER_Y: return g_host->sensor_accel[port][1];
			case RETRO_SENSOR_ACCELEROMETER_Z: return g_host->sensor_accel[port][2];
			case RETRO_SENSOR_GYROSCOPE_X: return g_host->sensor_gyro[port][0];
			case RETRO_SENSOR_GYROSCOPE_Y: return g_host->sensor_gyro[port][1];
			case RETRO_SENSOR_GYROSCOPE_Z: return g_host->sensor_gyro[port][2];
			default: return 0.0f;
		}
	}

	static bool environment_cb(unsigned command, void *data) {
		return g_host && g_host->environment(command, data);
	}

	static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch) {
		if (g_host) {
			g_host->receive_video(data, width, height, pitch);
		}
	}

	static void audio_cb(int16_t left, int16_t right) {
		if (g_host) {
			g_host->receive_audio(&left, 1);
		}
	}

	static size_t audio_batch_cb(const int16_t *data, size_t frames) {
		if (g_host && data && frames) {
			g_host->receive_audio(data, frames);
		}
		return frames;
	}

	static void input_poll_cb() {}

	static int16_t input_state_cb(unsigned port, unsigned device, unsigned index, unsigned id) {
		return g_host ? g_host->read_input(port, device, index, id) : 0;
	}

	static bool rumble_cb(unsigned port, retro_rumble_effect effect, uint16_t strength) {
		return g_host && g_host->set_rumble(port, effect, strength);
	}

	static void log_cb(retro_log_level level, const char *format, ...) {
		va_list args;
		va_start(args, format);
		char line[2048];
		vsnprintf(line, sizeof(line), format, args);
		va_end(args);
		const char *name = level == RETRO_LOG_ERROR ? "error"
				: level == RETRO_LOG_WARN ? "warn"
				: level == RETRO_LOG_INFO ? "info"
				: "debug";
		fprintf(stderr, "godot_libretro: core[%s] %s\n", name, line);
		fflush(stderr);
	}

	// ---- runtime -------------------------------------------------------

	// Keeps a definition with one label per value: the label is what a menu
	// shows, the value is what the core receives.
	void store_option_values(const std::string &key, const std::string &description,
			const retro_core_option_value *values, const char *default_value,
			const char *category_key = nullptr) {
		if (key.empty()) {
			return;
		}
		OptionDefinition definition;
		definition.description = description;
		for (size_t index = 0; values && index < RETRO_NUM_CORE_OPTION_VALUES_MAX && values[index].value; index++) {
			if (!values[index].value[0]) {
				break;
			}
			OptionValue value;
			value.value = values[index].value;
			value.label = values[index].label && values[index].label[0] ? values[index].label : value.value;
			definition.values.push_back(value);
		}
		if (definition.values.empty()) {
			return;
		}
		const std::string fallback = default_value && default_value[0] ? default_value : definition.values.front().value;
		std::lock_guard<std::mutex> lock(options_mutex);
		if (category_key && category_key[0]) {
			definition.category_key = category_key;
			const auto category = option_categories.find(definition.category_key);
			if (category != option_categories.end()) {
				definition.category_label = category->second.label;
				definition.category_order = category->second.order;
			} else {
				definition.category_label = definition.category_key;
			}
		}
		option_defaults[key] = fallback;
		option_definitions[key] = definition;
	}

	// Keeps the categories a v2 option set declared, in the order the core
	// listed them; a menu groups its rows by this instead of guessing from
	// option names.
	void store_option_categories(const retro_core_option_v2_category *categories) {
		std::lock_guard<std::mutex> lock(options_mutex);
		option_categories.clear();
		int order = 0;
		for (const retro_core_option_v2_category *category = categories;
				category && category->key; ++category, ++order) {
			OptionCategory stored;
			stored.order = order;
			stored.label = category->desc && category->desc[0] ? category->desc : category->key;
			option_categories[category->key] = stored;
		}
	}

	bool environment(unsigned command, void *data) {
		switch (command) {
			case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
				if (!data) {
					return false;
				}
				const auto format = *static_cast<retro_pixel_format *>(data);
				if (format != RETRO_PIXEL_FORMAT_0RGB1555 && format != RETRO_PIXEL_FORMAT_RGB565 && format != RETRO_PIXEL_FORMAT_XRGB8888) {
					return false;
				}
				pixel_format = format;
				return true;
			}
			case RETRO_ENVIRONMENT_GET_CAN_DUPE:
				if (data) {
					*static_cast<bool *>(data) = true;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
				if (data) {
					*static_cast<const char **>(data) = system_directory.c_str();
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
				if (data) {
					*static_cast<const char **>(data) = save_directory_core.c_str();
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
				if (data) {
					*static_cast<const char **>(data) = system_directory.c_str();
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_LIBRETRO_PATH:
				if (data) {
					*static_cast<const char **>(data) = core_path.c_str();
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_VARIABLE: {
				if (!data) {
					return false;
				}
				auto *variable = static_cast<retro_variable *>(data);
				if (!variable || !variable->key) {
					return false;
				}
				std::lock_guard<std::mutex> lock(options_mutex);
				const auto value = option_values.find(variable->key);
				if (value != option_values.end()) {
					last_variable = value->second;
					variable->value = last_variable.c_str();
					return true;
				}
				const auto fallback = option_defaults.find(variable->key);
				if (fallback != option_defaults.end()) {
					last_variable = fallback->second;
					variable->value = last_variable.c_str();
					return true;
				}
				variable->value = nullptr;
				return false;
			}
			case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
				if (data) {
					*static_cast<bool *>(data) = options_dirty.exchange(false);
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
				// v2 definitions carry a label per value; a core with
				// numeric values (a language index, for instance) then
				// shows words instead of numbers.
				if (data) {
					*static_cast<unsigned *>(data) = 2;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_SET_CORE_OPTIONS: {
				if (!data) {
					return false;
				}
				const auto *definitions = static_cast<const retro_core_option_definition *>(data);
				for (; definitions->key; ++definitions) {
					store_option_values(definitions->key, definitions->desc ? definitions->desc : "",
							definitions->values, definitions->default_value);
				}
				return true;
			}
			case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL: {
				if (!data) {
					return false;
				}
				const auto *intl = static_cast<const retro_core_options_intl *>(data);
				const retro_core_option_definition *definitions = intl->us ? intl->us : intl->local;
				if (!definitions) {
					return false;
				}
				for (; definitions->key; ++definitions) {
					store_option_values(definitions->key, definitions->desc ? definitions->desc : "",
							definitions->values, definitions->default_value);
				}
				return true;
			}
			case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2: {
				if (!data) {
					return false;
				}
				const auto *options = static_cast<const retro_core_options_v2 *>(data);
				if (!options->definitions) {
					return false;
				}
				store_option_categories(options->categories);
				for (const auto *definition = options->definitions; definition->key; ++definition) {
					store_option_values(definition->key, option_name(*definition),
							definition->values, definition->default_value, definition->category_key);
				}
				return true;
			}
			case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL: {
				if (!data) {
					return false;
				}
				const auto *intl = static_cast<const retro_core_options_v2_intl *>(data);
				const retro_core_options_v2 *options = intl->us ? intl->us : intl->local;
				if (!options || !options->definitions) {
					return false;
				}
				store_option_categories(options->categories);
				for (const auto *definition = options->definitions; definition->key; ++definition) {
					store_option_values(definition->key, option_name(*definition),
							definition->values, definition->default_value, definition->category_key);
				}
				return true;
			}
			case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO: {
				if (!data) {
					return false;
				}
				// The core lists the devices each port accepts; the frontend
				// offers exactly that list on the pad's menu.
				const auto *info = static_cast<const retro_controller_info *>(data);
				std::lock_guard<std::mutex> lock(options_mutex);
				for (unsigned port = 0; port < 4; port++) {
					if (!info[port].types || info[port].num_types == 0) {
						break;
					}
					auto &devices = port_devices[port];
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
			case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: {
				if (!data) {
					return false;
				}
				// Version 1 means this frontend also takes the extended
				// interface, which carries image paths and labels; a core that
				// asks prefers it.
				*static_cast<unsigned *>(data) = 1;
				return true;
			}
			case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE: {
				if (!data) {
					disk_control = {};
					disk_control_taken = false;
					return true;
				}
				disk_control = fold_disk_control(*static_cast<const retro_disk_control_callback *>(data));
				disk_control_taken = true;
				return true;
			}
			case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: {
				if (!data) {
					disk_control = {};
					disk_control_taken = false;
					return true;
				}
				disk_control = fold_disk_control(*static_cast<const retro_disk_control_ext_callback *>(data));
				disk_control_taken = true;
				return true;
			}
			case RETRO_ENVIRONMENT_SET_VARIABLES: {
				if (!data) {
					return false;
				}
				std::lock_guard<std::mutex> lock(options_mutex);
				const auto *variable = static_cast<const retro_variable *>(data);
				for (; variable && variable->key; ++variable) {
					if (!variable->value) {
						continue;
					}
					// Old path: "Description; value|value|...", where each
					// token is both the stored value and its label.
					const std::string text = variable->value;
					const size_t separator = text.find(';');
					if (separator == std::string::npos) {
						continue;
					}
					const std::string description = text.substr(0, separator);
					const std::string remaining = text.substr(separator + 1);
					std::vector<OptionValue> values;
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
					if (!values.empty()) {
						OptionDefinition definition;
						definition.description = description;
						definition.values = values;
						option_defaults[variable->key] = values.front().value;
						option_definitions[variable->key] = definition;
					}
				}
				return true;
			}
			case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
				return true;
			case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
				if (data) {
					auto *log = static_cast<retro_log_callback *>(data);
					log->log = &Host::log_cb;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
				if (data) {
					*static_cast<bool *>(data) = true;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
				if (data) {
					auto *interface = static_cast<retro_rumble_interface *>(data);
					interface->set_rumble_state = &Host::rumble_cb;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_LANGUAGE:
				if (data) {
					*static_cast<unsigned *>(data) = RETRO_LANGUAGE_ENGLISH;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_JIT_CAPABLE:
				if (data) {
					*static_cast<bool *>(data) = true;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT:
				if (data) {
					*static_cast<retro_savestate_context *>(data) = RETRO_SAVESTATE_CONTEXT_NORMAL;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
				if (data) {
					serialization_quirks = *static_cast<uint64_t *>(data);
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_USERNAME:
				if (data) {
					*static_cast<const char **>(data) = "player";
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
				if (data) {
					*static_cast<bool *>(data) = false;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_SET_HW_RENDER:
				if (!data) {
					return false;
				}
				{
					const auto *request = static_cast<const retro_hw_render_callback *>(data);
					if (request->context_type != RETRO_HW_CONTEXT_VULKAN) {
						return false;
					}
					hw_render = *request;
					hw_requested = true;
				}
				if (has_negotiation) {
					// Negotiation-first: tell the core whether this frontend
					// can actually provide the device before it commits to the
					// hardware renderer; the instance is reused after load.
					std::string error;
					if (!vulkan.ensure_capable_device(&negotiation, error)) {
						vulkan.shutdown();
						hw_requested = false;
						log_line("Vulkan capability probe failed: %s", error.c_str());
						return false;
					}
				}
				return true;
			case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
				if (!data) {
					return false;
				}
				{
					const auto *interface = static_cast<const retro_hw_render_context_negotiation_interface_vulkan *>(data);
					if (interface->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
						return false;
					}
					negotiation = *interface;
					has_negotiation = true;
				}
				return true;
			case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
				if (data && hw_started) {
					const retro_hw_render_interface_vulkan *interface = vulkan.render_interface();
					if (interface) {
						*static_cast<const retro_hw_render_interface_vulkan **>(data) = interface;
						return true;
					}
				}
				return false;
			case RETRO_ENVIRONMENT_SET_GEOMETRY:
				if (data) {
					// A geometry-only update carries retro_game_geometry, not
					// the whole av_info: casting it to av_info read garbage in
					// the timing fields and changed the frame clock (measured:
					// the game ran at the display rate instead of its own).
					const auto *geometry = static_cast<const retro_game_geometry *>(data);
					base_width = geometry->base_width;
					base_height = geometry->base_height;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
				if (data) {
					const auto *info = static_cast<const retro_system_av_info *>(data);
					base_width = info->geometry.base_width;
					base_height = info->geometry.base_height;
					fps = info->timing.fps > 0.0 ? info->timing.fps : fps;
					audio_sample_rate = info->timing.sample_rate > 0.0 ? info->timing.sample_rate : audio_sample_rate;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE:
				if (data) {
					auto *interface = static_cast<retro_sensor_interface *>(data);
					interface->set_sensor_state = &Host::sensor_set_state_cb;
					interface->get_sensor_input = &Host::sensor_get_input_cb;
					return true;
				}
				return false;
			case RETRO_ENVIRONMENT_SHUTDOWN:
				quit_requested = true;
				return true;
			default:
				return false;
		}
	}

	void receive_video(const void *data, unsigned width, unsigned height, size_t pitch) {
		if (trace_enabled()) {
			log_line("trace: video cb data=%p %ux%u", data, width, height);
		}
		std::lock_guard<std::mutex> lock(video_mutex);
		if (data == RETRO_HW_FRAME_BUFFER_VALID) {
			std::string error;
			if (vulkan.readback_frame(width, height, video_rgba, error)) {
				video_width = width;
				video_height = height;
				frame_id++;
				if (!logged_first_frame) {
					logged_first_frame = true;
					log_line("first frame %ux%u", width, height);
				}
			} else if (!error.empty()) {
				static std::string last;
				if (error != last) {
					last = error;
					log_line("readback: %s", error.c_str());
				}
			}
			return;
		}
		if (!data || width == 0 || height == 0) {
			return;
		}
		const size_t bpp = (pixel_format == RETRO_PIXEL_FORMAT_XRGB8888) ? 4 : 2;
		if (pitch < static_cast<size_t>(width) * bpp) {
			return;
		}
		video_width = width;
		video_height = height;
		video_rgba.resize(static_cast<size_t>(width) * height * 4);
		const auto *source = static_cast<const uint8_t *>(data);
		for (unsigned y = 0; y < height; y++) {
			const uint8_t *row = source + static_cast<size_t>(y) * pitch;
			for (unsigned x = 0; x < width; x++) {
				uint8_t *destination = &video_rgba[(static_cast<size_t>(y) * width + x) * 4];
				if (pixel_format == RETRO_PIXEL_FORMAT_XRGB8888) {
					uint32_t pixel;
					memcpy(&pixel, row + x * 4, sizeof(pixel));
					destination[0] = (pixel >> 16) & 0xFF;
					destination[1] = (pixel >> 8) & 0xFF;
					destination[2] = pixel & 0xFF;
				} else {
					uint16_t pixel;
					memcpy(&pixel, row + x * 2, sizeof(pixel));
					if (pixel_format == RETRO_PIXEL_FORMAT_RGB565) {
						destination[0] = (pixel >> 8) & 0xF8;
						destination[0] |= destination[0] >> 5;
						destination[1] = (pixel >> 3) & 0xFC;
						destination[1] |= destination[1] >> 6;
						destination[2] = (pixel << 3) & 0xF8;
						destination[2] |= destination[2] >> 5;
					} else {
						destination[0] = (pixel >> 7) & 0xF8;
						destination[0] |= destination[0] >> 5;
						destination[1] = (pixel >> 2) & 0xF8;
						destination[1] |= destination[1] >> 5;
						destination[2] = (pixel << 3) & 0xF8;
						destination[2] |= destination[2] >> 5;
					}
				}
				destination[3] = 255;
			}
		}
		frame_id++;
	}

	void receive_audio(const int16_t *data, size_t frames) {
		if (trace_enabled()) {
			log_line("trace: audio cb %zu frames", frames);
		}
		std::lock_guard<std::mutex> lock(audio_mutex);
		audio.insert(audio.end(), data, data + frames * 2);
		if (audio.size() > AUDIO_RING_MAX_SAMPLES) {
			audio.erase(audio.begin(), audio.begin() + (audio.size() - AUDIO_RING_MAX_SAMPLES));
		}
	}

	int16_t read_input(unsigned port, unsigned device, unsigned index, unsigned id) {
		if (port >= 4) {
			return 0;
		}
		if (device == RETRO_DEVICE_JOYPAD) {
			std::lock_guard<std::mutex> lock(input_mutex);
			if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
				return static_cast<int16_t>(input.buttons[port] & 0xFFFFu);
			}
			if (id < 16) {
				return (input.buttons[port] >> id) & 1;
			}
			return 0;
		}
		if (device == RETRO_DEVICE_ANALOG) {
			if (index > RETRO_DEVICE_INDEX_ANALOG_RIGHT || id > RETRO_DEVICE_ID_ANALOG_Y) {
				return 0;
			}
			std::lock_guard<std::mutex> lock(input_mutex);
			return input.axes[port][index * 2 + id];
		}
		if (device == RETRO_DEVICE_POINTER && index == 0) {
			std::lock_guard<std::mutex> lock(input_mutex);
			switch (id) {
				case RETRO_DEVICE_ID_POINTER_X: return pointer[port][0];
				case RETRO_DEVICE_ID_POINTER_Y: return pointer[port][1];
				case RETRO_DEVICE_ID_POINTER_PRESSED: return pointer_pressed[port] ? 1 : 0;
				case RETRO_DEVICE_ID_POINTER_COUNT: return pointer_pressed[port] ? 1 : 0;
				default: return 0;
			}
		}
		// One gun per port, at index 0, and only where the port is wired to it:
		// libretro tells cores to poll the base device with the base index, and a
		// port that carries a pad reports nothing for it.
		// A specialised gun device keeps the base device in its low bits, so
		// RETRO_DEVICE_MASK is enough.
		if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_LIGHTGUN && index == 0
				&& (port_wiring[port] & RETRO_DEVICE_MASK) == RETRO_DEVICE_LIGHTGUN) {
			std::lock_guard<std::mutex> lock(input_mutex);
			return lightgun_value(lightgun[port][0], lightgun[port][1], lightgun_flags[port], id);
		}
		return 0;
	}

	bool set_rumble(unsigned port, retro_rumble_effect effect, uint16_t strength) {
		if (port >= 4) {
			return false;
		}
		std::lock_guard<std::mutex> lock(rumble_mutex);
		if (effect == RETRO_RUMBLE_STRONG) {
			rumble.strong[port] = strength;
		} else if (effect == RETRO_RUMBLE_WEAK) {
			rumble.weak[port] = strength;
		} else {
			return false;
		}
		return true;
	}

	// ---- disk control --------------------------------------------------

	bool set_disk_ejected(bool ejected) {
		if (!disk_control_taken || !game_loaded.load() || !disk_control.set_eject_state) {
			return false;
		}
		return disk_control.set_eject_state(ejected);
	}

	bool is_disk_ejected() const {
		// The registration outlives a game, but its callbacks only run while one
		// is loaded: a core that installs the interface per game frees its own
		// state on unload, and calling it between games would reach freed memory.
		if (!disk_control_taken || !game_loaded.load() || !disk_control.get_eject_state) {
			return false;
		}
		return disk_control.get_eject_state();
	}

	int get_disk_index() const {
		if (!disk_control_taken || !game_loaded.load() || !disk_control.get_image_index) {
			return -1;
		}
		return static_cast<int>(disk_control.get_image_index());
	}

	int get_disk_count() const {
		if (!disk_control_taken || !game_loaded.load() || !disk_control.get_num_images) {
			return 0;
		}
		return static_cast<int>(disk_control.get_num_images());
	}

	void close_disk_tray() {
		// Closing after a failed swap must not replace the reason it failed.
		if (disk_control.set_eject_state) {
			disk_control.set_eject_state(false);
		}
	}

	bool set_disk_index(int index) {
		if (!disk_control_taken || !game_loaded.load() || !disk_control.set_image_index || index < 0) {
			return false;
		}
		return disk_control.set_image_index(static_cast<unsigned>(index));
	}

	bool replace_disk(const std::string &path, std::string &error) {
		if (!disk_control_taken || !game_loaded.load() || !disk_control.replace_image_index) {
			return false;
		}
		if (path.empty()) {
			error = "Name the disc image to insert.";
			return false;
		}
		// The slot and the count are read before the tray opens: an open tray may
		// report "no image", which would send the new disc to the first slot.
		unsigned index = disk_control.get_image_index ? disk_control.get_image_index() : 0;
		const unsigned count = disk_control.get_num_images ? disk_control.get_num_images() : 0;
		// The physical sequence of a disc change starts by opening the tray, and
		// the interface replaces an image only in an open one: a refused ejection
		// stops the swap instead of touching the core anyway.
		if (!set_disk_ejected(true)) {
			error = "The core refused the tray change.";
			return false;
		}
		std::string new_path = path;
		std::vector<uint8_t> new_content;
		// The interface takes the same game info retro_load_game does, so a core
		// that reads its content from memory gets the bytes, not just a path.
		// Past the cap the image is offered by path only, the same call the
		// in-process frontend makes.
		if (!need_fullpath) {
			std::error_code size_error;
			const auto file_size = std::filesystem::file_size(path, size_error);
			if (size_error) {
				error = "Could not read the disc image.";
				close_disk_tray();
				return false;
			}
			if (file_size == 0) {
				error = "The disc image is empty.";
				close_disk_tray();
				return false;
			}
			if (file_size > MAX_CONTENT_SIZE) {
				// The core reads its content from memory, so a path alone is not a
				// disc: refuse it with the same words the load path uses.
				error = "Content is too large for the in-memory path.";
				close_disk_tray();
				return false;
			}
			{
				std::string read_error;
				if (!read_content(path, new_content, read_error)) {
					error = read_error;
					close_disk_tray();
					return false;
				}
			}
		}
		// The image the core is handed has to stay where it is: the previous
		// generation moves aside, the new one becomes the member, and only then are
		// the pointers taken (a small string moved into a member would leave the
		// local's buffer behind).
		retired_disk_images.emplace_back(std::move(disk_image_path), std::move(disk_image_content));
		// Bounded: a core that keeps a pointer from many disc changes back is
		// beyond the interface's contract, and an unbounded list would grow on
		// every rejected attempt.
		constexpr size_t RETIRED_IMAGES_MAX = 1;
		while (retired_disk_images.size() + 1 > RETIRED_IMAGES_MAX) {
			retired_disk_images.erase(retired_disk_images.begin());
		}
		disk_image_path = std::move(new_path);
		disk_image_content = std::move(new_content);
		retro_game_info info = {};
		info.path = disk_image_path.c_str();
		info.data = disk_image_content.empty() ? nullptr : disk_image_content.data();
		info.size = disk_image_content.size();
		if (index >= count) {
			// The drive reported no image before opening (the caller took the disc
			// out): the new one goes into the first slot, the only one it can take.
			index = 0;
		}
		const bool replaced = disk_control.replace_image_index(index, &info);
		// Close it even when the core refused the image: a failed swap must not
		// leave the console with its tray open. A core may refuse to close at
		// once (it waits for the disc to spin down), which is not the swap
		// failing: the caller reads the tray through is_disk_ejected().
		close_disk_tray();
		if (!replaced) {
			return false;
		}
		return true;
	}

	// ---- socket --------------------------------------------------------

	static bool write_all(int fd, const void *data, size_t size) {
		const auto *bytes = static_cast<const uint8_t *>(data);
		while (size > 0) {
			const ssize_t written = write(fd, bytes, size);
			if (written <= 0) {
				if (errno == EINTR) {
					continue;
				}
				return false;
			}
			bytes += written;
			size -= static_cast<size_t>(written);
		}
		return true;
	}

	static bool read_all(int fd, void *data, size_t size) {
		auto *bytes = static_cast<uint8_t *>(data);
		while (size > 0) {
			const ssize_t got = read(fd, bytes, size);
			if (got <= 0) {
				if (got < 0 && errno == EINTR) {
					continue;
				}
				return false;
			}
			bytes += got;
			size -= static_cast<size_t>(got);
		}
		return true;
	}

	bool reply(uint32_t command, int32_t status, const void *data, uint32_t size) {
		Reply header = { command, status, size };
		if (!write_all(client_fd, &header, sizeof(header))) {
			return false;
		}
		return size == 0 || write_all(client_fd, data, size);
	}

	bool reply_error(uint32_t command, const std::string &message) {
		return reply(command, STATUS_ERROR, message.data(), static_cast<uint32_t>(message.size()));
	}

	bool attach_fd(int fd) {
		if (fd < 0 || fcntl(fd, F_GETFD) < 0) {
			log_line("invalid socket descriptor %d", fd);
			return false;
		}
	client_fd = fd;
	// Bound the header/payload reads below: a peer that dies mid-message
	// must fail the request instead of hanging the host thread, which would
	// never poll quit_requested again.
	const timeval read_timeout = { 2, 0 };
	setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &read_timeout, sizeof(read_timeout));
		return true;
	}

	// ---- core ----------------------------------------------------------

	void close_core() {
		if (game_loaded.load()) {
			save_ram();
			if (unload_game) {
				unload_game();
			}
			game_loaded = false;
		}
		if (hw_started) {
			if (hw_render.context_destroy) {
				hw_render.context_destroy();
			}
			hw_started = false;
			vulkan.shutdown();
		}
		if (core_initialized && deinit_core) {
			deinit_core();
		}
		core_initialized = false;
		disk_control = {};
		disk_control_taken = false;
		disk_image_path.clear();
		disk_image_content.clear();
		retired_disk_images.clear();
		// Every device's last state belongs to the core that read it: a new
		// core must not inherit the previous game's aim, buttons or motion.
		{
			std::lock_guard<std::mutex> lock(input_mutex);
			input = {};
			memset(pointer, 0, sizeof(pointer));
			memset(pointer_pressed, 0, sizeof(pointer_pressed));
			for (int port = 0; port < 4; port++) {
				port_wiring[port] = RETRO_DEVICE_JOYPAD;
				lightgun[port][0] = -32768;
				lightgun[port][1] = -32768;
				lightgun_flags[port] = LIGHTGUN_OFFSCREEN;
			}
		}
		{
			std::lock_guard<std::mutex> lock(sensor_mutex);
			memset(sensor_accel, 0, sizeof(sensor_accel));
			memset(sensor_gyro, 0, sizeof(sensor_gyro));
		}
		// The options the core published belong to it, categories included.
		// Only the values the caller chose survive, so a core loaded later can
		// not read another core's lists.
		{
			std::lock_guard<std::mutex> lock(options_mutex);
			option_defaults.clear();
			option_definitions.clear();
			option_categories.clear();
			for (auto &devices : port_devices) {
				devices.clear();
			}
		}
		if (core_handle) {
			dlclose(core_handle);
			core_handle = nullptr;
		}
	}

	bool load_core(const std::string &path, std::string &error) {
		close_core();
		core_path = path;
		core_handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (!core_handle) {
			error = dlerror();
			return false;
		}
		auto resolve = [&](auto &function, const char *name) {
			function = reinterpret_cast<std::decay_t<decltype(function)>>(dlsym(core_handle, name));
			if (!function) {
				error = std::string("missing symbol ") + name;
				return false;
			}
			return true;
		};
		if (!resolve(set_environment, "retro_set_environment") ||
				!resolve(set_video_refresh, "retro_set_video_refresh") ||
				!resolve(set_audio_sample, "retro_set_audio_sample") ||
				!resolve(set_audio_sample_batch, "retro_set_audio_sample_batch") ||
				!resolve(set_input_poll, "retro_set_input_poll") ||
				!resolve(set_input_state, "retro_set_input_state") ||
				!resolve(init_core, "retro_init") ||
				!resolve(deinit_core, "retro_deinit") ||
				!resolve(get_system_info, "retro_get_system_info") ||
				!resolve(get_system_av_info, "retro_get_system_av_info") ||
				!resolve(load_game, "retro_load_game") ||
				!resolve(unload_game, "retro_unload_game") ||
				!resolve(run_core, "retro_run")) {
			dlclose(core_handle);
			core_handle = nullptr;
			return false;
		}
		get_memory_data = reinterpret_cast<decltype(get_memory_data)>(dlsym(core_handle, "retro_get_memory_data"));
		get_memory_size = reinterpret_cast<decltype(get_memory_size)>(dlsym(core_handle, "retro_get_memory_size"));
		serialize_size = reinterpret_cast<decltype(serialize_size)>(dlsym(core_handle, "retro_serialize_size"));
		serialize = reinterpret_cast<decltype(serialize)>(dlsym(core_handle, "retro_serialize"));
		unserialize = reinterpret_cast<decltype(unserialize)>(dlsym(core_handle, "retro_unserialize"));
		set_controller_port_device = reinterpret_cast<decltype(set_controller_port_device)>(dlsym(core_handle, "retro_set_controller_port_device"));
		set_environment(&Host::environment_cb);
		set_video_refresh(&Host::video_cb);
		set_audio_sample(&Host::audio_cb);
		set_audio_sample_batch(&Host::audio_batch_cb);
		set_input_poll(&Host::input_poll_cb);
		set_input_state(&Host::input_state_cb);
		init_core();
		core_initialized = true;
		retro_system_info info = {};
		get_system_info(&info);
		core_name = info.library_name ? info.library_name : "core";
		core_version = info.library_version ? info.library_version : "";
		core_extensions = info.valid_extensions ? info.valid_extensions : "";
		need_fullpath = info.need_fullpath;
		{
			// The session's save folder is <save dir>/<core file stem>, the
			// same layout the in-process extension uses, so a game keeps its
			// battery saves across both backends.
			std::string stem = core_path;
			const size_t slash = stem.find_last_of('/');
			if (slash != std::string::npos) {
				stem = stem.substr(slash + 1);
			}
			const size_t dot = stem.find_last_of('.');
			if (dot != std::string::npos) {
				stem = stem.substr(0, dot);
			}
			core_id = stem;
			save_directory_core = save_directory + "/" + core_id;
			std::error_code error;
			std::filesystem::create_directories(save_directory_core, error);
		}
		log_line("loaded %s %s", core_name.c_str(), core_version.c_str());
		return true;
	}

	// The content a core that does not declare need_fullpath reads from memory.
	// Both retro_load_game and replace_image_index take it this way, so both
	// paths fill retro_game_info with the same reader.
	static bool read_content(const std::string &path, std::vector<uint8_t> &content, std::string &error) {
		FILE *file = fopen(path.c_str(), "rb");
		if (!file) {
			error = "Could not open the content file.";
			return false;
		}
		fseek(file, 0, SEEK_END);
		const long size = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (size < 0 || static_cast<size_t>(size) > MAX_CONTENT_SIZE) {
			fclose(file);
			error = "Content is too large for the in-memory path.";
			return false;
		}
		content.resize(static_cast<size_t>(size));
		if (size > 0 && fread(content.data(), 1, content.size(), file) != content.size()) {
			fclose(file);
			error = "Could not read the complete content file.";
			return false;
		}
		fclose(file);
		return true;
	}

	bool start_game(const std::string &path, std::string &error, CoreInfo &out) {
		retro_game_info game = {};
		game.path = path.c_str();
		std::vector<uint8_t> content;
		if (!need_fullpath) {
			if (!read_content(path, content, error)) {
				return false;
			}
			game.data = content.empty() ? nullptr : content.data();
			game.size = content.size();
		}
		if (!load_game(&game)) {
			error = "the core rejected the content";
			return false;
		}
		game_loaded = true;
		if (trace_enabled()) {
			log_line("trace: load_game returned");
		}
		// The ports stay untouched here: the client plugs them (and applies
		// the core's own wiring) after the load and after every restore.
		if (trace_enabled()) {
			log_line("trace: hw begin (negotiation=%d)", has_negotiation ? 1 : 0);
		}
		if (hw_requested) {
			if (has_negotiation) {
				std::string device_error;
				if (!vulkan.ensure_device(&negotiation, device_error)) {
					log_line("Vulkan device unavailable: %s", device_error.c_str());
				}
			}
			hw_started = true;
			if (hw_render.context_reset) {
				if (trace_enabled()) {
					log_line("trace: context_reset begin");
				}
				hw_render.context_reset();
				if (trace_enabled()) {
					log_line("trace: context_reset done");
				}
			}
		}
		if (trace_enabled()) {
			log_line("trace: av_info begin");
		}
		retro_system_av_info av = {};
		get_system_av_info(&av);
		base_width = av.geometry.base_width;
		base_height = av.geometry.base_height;
		fps = av.timing.fps > 0.0 ? av.timing.fps : 60.0;
		audio_sample_rate = av.timing.sample_rate > 0.0 ? av.timing.sample_rate : 48000.0;
		if (trace_enabled()) {
			log_line("trace: start_game done (%ux%u %.2f fps)", base_width, base_height, fps);
		}
		out.frames_per_second = fps;
		out.audio_sample_rate = audio_sample_rate;
		out.width = base_width;
		out.height = base_height;
		out.frame_id = 0;
		{
			std::string stem = path;
			const size_t slash = stem.find_last_of('/');
			if (slash != std::string::npos) {
				stem = stem.substr(slash + 1);
			}
			const size_t dot = stem.find_last_of('.');
			if (dot != std::string::npos) {
				stem = stem.substr(0, dot);
			}
			save_ram_path = save_directory_core + "/" + stem + ".srm";
			frames_since_save = 0;
			load_save_ram();
		}
		log_line("loaded content %s (%.2f fps, %.0f Hz)", path.c_str(), fps, audio_sample_rate);
		return true;
	}

	void save_ram() {
		if (!game_loaded.load() || save_ram_path.empty() || !get_memory_data || !get_memory_size) {
			return;
		}
		const void *memory = get_memory_data(RETRO_MEMORY_SAVE_RAM);
		const size_t size = get_memory_size(RETRO_MEMORY_SAVE_RAM);
		if (!memory || size == 0 || size > 64u * 1024u * 1024u) {
			return;
		}
		FILE *file = fopen(save_ram_path.c_str(), "wb");
		if (file) {
			if (fwrite(memory, 1, size, file) != size) {
				log_line("could not write save RAM to %s", save_ram_path.c_str());
			}
			fclose(file);
		}
	}

	void load_save_ram() {
		if (!game_loaded.load() || save_ram_path.empty() || !get_memory_data || !get_memory_size) {
			return;
		}
		void *memory = get_memory_data(RETRO_MEMORY_SAVE_RAM);
		const size_t size = get_memory_size(RETRO_MEMORY_SAVE_RAM);
		if (!memory || size == 0) {
			return;
		}
		FILE *file = fopen(save_ram_path.c_str(), "rb");
		if (!file) {
			return;
		}
		fseek(file, 0, SEEK_END);
		const long length = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (length <= 0 || static_cast<size_t>(length) > 64u * 1024u * 1024u) {
			fclose(file);
			return;
		}
		std::vector<uint8_t> data(static_cast<size_t>(length));
		if (fread(data.data(), 1, data.size(), file) == data.size()) {
			memset(memory, 0, size);
			memcpy(memory, data.data(), std::min(size, data.size()));
		}
		fclose(file);
	}

	// ---- protocol ------------------------------------------------------

	bool handle_command(const Message &message) {
		if (message.size > MAX_MESSAGE_SIZE) {
			return false;
		}
		std::vector<uint8_t> payload(message.size);
		if (message.size > 0 && !read_all(client_fd, payload.data(), payload.size())) {
			return false;
		}
		switch (message.command) {
			// The client's first message: a plain answer, since both ends are
			// built together and there is no format to negotiate.
			case CMD_HELLO:
				return reply(CMD_HELLO, STATUS_OK, nullptr, 0);
			case CMD_SET_OPTION:
				{
					const std::string joined(reinterpret_cast<char *>(payload.data()), payload.size());
					const size_t split = joined.find('\0');
					if (split == std::string::npos) {
						return reply_error(CMD_SET_OPTION, "malformed option");
					}
					const std::string key = joined.substr(0, split);
					const std::string value = joined.substr(split + 1);
					std::lock_guard<std::mutex> lock(options_mutex);
					if (value.empty()) {
						option_values.erase(key);
					} else {
						option_values[key] = value;
					}
					options_dirty.store(true);
					return reply(CMD_SET_OPTION, STATUS_OK, nullptr, 0);
				}
			case CMD_GET_DEVICES:
				{
					uint32_t port = 0;
					if (payload.size() == sizeof(port)) {
						memcpy(&port, payload.data(), sizeof(port));
					}
					auto put_u32 = [](std::vector<uint8_t> &out, uint32_t value) {
						out.insert(out.end(), reinterpret_cast<const uint8_t *>(&value), reinterpret_cast<const uint8_t *>(&value) + sizeof(value));
					};
					auto put_string = [&](std::vector<uint8_t> &out, const std::string &value) {
						put_u32(out, static_cast<uint32_t>(value.size()));
						out.insert(out.end(), value.begin(), value.end());
					};
					std::vector<uint8_t> body;
					{
						std::lock_guard<std::mutex> lock(options_mutex);
						const auto &devices = port < 4 ? port_devices[port] : std::vector<PortDeviceOption>();
						put_u32(body, static_cast<uint32_t>(devices.size()));
						for (const auto &device : devices) {
							put_u32(body, device.id);
							put_string(body, device.label);
						}
					}
					return reply(CMD_GET_DEVICES, STATUS_OK, body.data(), static_cast<uint32_t>(body.size()));
				}
			case CMD_GET_OPTIONS:
				{
					auto put_u32 = [](std::vector<uint8_t> &out, uint32_t value) {
						out.insert(out.end(), reinterpret_cast<const uint8_t *>(&value), reinterpret_cast<const uint8_t *>(&value) + sizeof(value));
					};
					auto put_string = [&](std::vector<uint8_t> &out, const std::string &value) {
						put_u32(out, static_cast<uint32_t>(value.size()));
						out.insert(out.end(), value.begin(), value.end());
					};
					std::vector<uint8_t> body;
					{
						std::lock_guard<std::mutex> lock(options_mutex);
						put_u32(body, static_cast<uint32_t>(option_definitions.size()));
						for (const auto &entry : option_definitions) {
							put_string(body, entry.first);
							put_string(body, entry.second.description);
							const auto fallback = option_defaults.find(entry.first);
							put_string(body, fallback != option_defaults.end() ? fallback->second : std::string());
							put_string(body, entry.second.category_key);
							put_string(body, entry.second.category_label);
							// -1, the "no category" order, travels as 0xffffffff
							// and the client reads it back as a signed int.
							put_u32(body, static_cast<uint32_t>(entry.second.category_order));
							put_u32(body, static_cast<uint32_t>(entry.second.values.size()));
							for (const auto &value : entry.second.values) {
								put_string(body, value.value);
								put_string(body, value.label);
							}
						}
					}
					return reply(CMD_GET_OPTIONS, STATUS_OK, body.data(), static_cast<uint32_t>(body.size()));
				}
			case CMD_INPUT:
				if (payload.size() == sizeof(InputState)) {
					std::lock_guard<std::mutex> lock(input_mutex);
					memcpy(&input, payload.data(), sizeof(input));
				}
				return true;
			case CMD_POINTER:
				if (payload.size() == sizeof(PointerState)) {
					PointerState state = {};
					memcpy(&state, payload.data(), sizeof(state));
					if (state.port < 4) {
						std::lock_guard<std::mutex> lock(input_mutex);
						pointer[state.port][0] = state.x;
						pointer[state.port][1] = state.y;
						pointer_pressed[state.port] = state.pressed != 0;
					}
				}
				return true;
			case CMD_LIGHTGUN:
				if (payload.size() == sizeof(LightgunState)) {
					LightgunState state = {};
					memcpy(&state, payload.data(), sizeof(state));
					if (state.port < 4) {
						std::lock_guard<std::mutex> lock(input_mutex);
						lightgun[state.port][0] = state.x;
						lightgun[state.port][1] = state.y;
						lightgun_flags[state.port] = state.flags;
					}
				}
				return true;
			case CMD_SENSOR:
				if (payload.size() == sizeof(SensorState)) {
					SensorState state = {};
					memcpy(&state, payload.data(), sizeof(state));
					if (state.port < 4) {
						std::lock_guard<std::mutex> lock(sensor_mutex);
						memcpy(sensor_accel[state.port], state.accel, sizeof(state.accel));
						memcpy(sensor_gyro[state.port], state.gyro, sizeof(state.gyro));
						if (trace_enabled() && (traced_sensor_frames++ % 120) == 0) {
							log_line("trace: sensor port %u accel %.3f %.3f %.3f gyro %.3f %.3f %.3f",
									state.port, state.accel[0], state.accel[1], state.accel[2],
									state.gyro[0], state.gyro[1], state.gyro[2]);
						}
					}
				}
				return true;
			case CMD_GET_FRAME:
				{
					std::lock_guard<std::mutex> lock(video_mutex);
					if (video_rgba.empty() || frame_id == 0) {
						return reply(CMD_GET_FRAME, STATUS_NO_FRAME, nullptr, 0);
					}
					struct FrameHeader {
						uint32_t frame_id;
						uint32_t width;
						uint32_t height;
					} header = { frame_id, video_width, video_height };
					Reply reply_header = { CMD_GET_FRAME, STATUS_OK, static_cast<uint32_t>(sizeof(header) + video_rgba.size()) };
					if (!write_all(client_fd, &reply_header, sizeof(reply_header)) ||
							!write_all(client_fd, &header, sizeof(header)) ||
							!write_all(client_fd, video_rgba.data(), video_rgba.size())) {
						return false;
					}
					return true;
				}
			case CMD_GET_AUDIO:
				{
					std::vector<int16_t> samples;
					{
						std::lock_guard<std::mutex> lock(audio_mutex);
						samples.assign(audio.begin(), audio.end());
						audio.clear();
					}
					return reply(CMD_GET_AUDIO, STATUS_OK, samples.data(), static_cast<uint32_t>(samples.size() * sizeof(int16_t)));
				}
			case CMD_GET_INFO:
				{
					CoreInfo info = {};
					info.frames_per_second = fps;
					info.audio_sample_rate = audio_sample_rate;
					{
						std::lock_guard<std::mutex> video_lock(video_mutex);
						// The last frame's own size, so a caller that reads the
						// size here and the frame on the next request cannot
						// disagree with a core that resizes after load.
						info.width = video_width > 0 ? video_width : base_width;
						info.height = video_height > 0 ? video_height : base_height;
						info.frame_id = frame_id;
					}
					return reply(CMD_GET_INFO, STATUS_OK, &info, sizeof(info));
				}
			case CMD_GET_RUMBLE:
				{
					std::lock_guard<std::mutex> lock(rumble_mutex);
					return reply(CMD_GET_RUMBLE, STATUS_OK, &rumble, sizeof(rumble));
				}
			case CMD_LOAD_CORE:
			case CMD_LOAD_GAME:
			case CMD_SAVE_STATE:
			case CMD_RESTORE_STATE:
			case CMD_SET_PORT_DEVICE:
			case CMD_SET_DISK_EJECTED:
			case CMD_REPLACE_DISK:
			case CMD_SET_DISK_INDEX:
			case CMD_GET_DISK_INFO:
			case CMD_STOP:
			case CMD_QUIT:
				return enqueue_core_command(message.command, payload);
			default:
				return reply_error(message.command, "unknown command");
		}
	}

	bool enqueue_core_command(uint32_t p_command, const std::vector<uint8_t> &p_payload) {
		auto command = std::make_shared<CoreCommand>();
		command->type = p_command;
		command->payload = p_payload;
		auto future = command->result.get_future();
		{
			std::lock_guard<std::mutex> lock(command_mutex);
			core_commands.push_back(command);
		}
		command_cv.notify_one();
		const auto result = future.get();
		reply(p_command, result.first, result.second.data(), static_cast<uint32_t>(result.second.size()));
		return p_command != CMD_STOP && p_command != CMD_QUIT;
	}

	static std::pair<int32_t, std::vector<uint8_t>> command_error(const std::string &p_message) {
		return { STATUS_ERROR, std::vector<uint8_t>(p_message.begin(), p_message.end()) };
	}

	std::pair<int32_t, std::vector<uint8_t>> execute_core_command(uint32_t p_command, const std::vector<uint8_t> &p_payload) {
		switch (p_command) {
			case CMD_LOAD_CORE:
				{
					const std::string path(reinterpret_cast<const char *>(p_payload.data()), p_payload.size());
					std::string error;
					if (!load_core(path, error)) {
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					std::string info = core_name + '\0' + core_version + '\0' + core_extensions;
					return { STATUS_OK, std::vector<uint8_t>(info.begin(), info.end()) };
				}
			case CMD_LOAD_GAME:
				{
					const std::string path(reinterpret_cast<const char *>(p_payload.data()), p_payload.size());
					std::string error;
					CoreInfo info = {};
					if (!start_game(path, error, info)) {
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					std::vector<uint8_t> bytes(sizeof(info));
					memcpy(bytes.data(), &info, sizeof(info));
					return { STATUS_OK, bytes };
				}
			case CMD_SAVE_STATE:
				{
					if (!serialize_size || !serialize) {
						const std::string error = "this core does not support save states";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					const size_t size = serialize_size();
					if (size == 0 || size > MAX_MESSAGE_SIZE) {
						const std::string error = "the core reported an unusable save state size";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					std::vector<uint8_t> state(size);
					if (!serialize(state.data(), size)) {
						const std::string error = "the core failed to serialize its state";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					return { STATUS_OK, state };
				}
			case CMD_RESTORE_STATE:
				{
					if (!unserialize) {
						const std::string error = "this core does not support save states";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					if (!unserialize(p_payload.data(), p_payload.size())) {
						const std::string error = "the core rejected the save state";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					// Do not re-plug the pads here: a core that updates its
					// input inside the state load deadlocks when the
					// frontend asks it from the same call. The caller plugs
					// them again as separate commands.
					return { STATUS_OK, {} };
				}
			case CMD_SET_PORT_DEVICE:
				{
					if (p_payload.size() != sizeof(PortDevice) || !set_controller_port_device) {
						const std::string error = "malformed port device";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					PortDevice request = {};
					memcpy(&request, p_payload.data(), sizeof(request));
					if (request.port >= 4) {
						const std::string error = "malformed port device";
						return { STATUS_ERROR, std::vector<uint8_t>(error.begin(), error.end()) };
					}
					{
						std::lock_guard<std::mutex> lock(input_mutex);
						port_wiring[request.port] = request.device;
					}
					set_controller_port_device(request.port, request.device);
					return { STATUS_OK, {} };
				}
			case CMD_SET_DISK_EJECTED:
				{
					if (!game_loaded.load()) {
						return command_error("No game is loaded.");
					}
					if (p_payload.size() != sizeof(DiskEject)) {
						return command_error("Malformed disc eject request.");
					}
					DiskEject request = {};
					memcpy(&request, p_payload.data(), sizeof(request));
					if (!disk_control_taken || !disk_control.set_eject_state) {
						return command_error("This core has no disc tray.");
					}
					if (!set_disk_ejected(request.ejected != 0)) {
						return command_error("The core refused the tray change.");
					}
					return { STATUS_OK, {} };
				}
			case CMD_SET_DISK_INDEX:
				{
					if (!game_loaded.load()) {
						return command_error("No game is loaded.");
					}
					if (p_payload.size() != sizeof(DiskIndex)) {
						return command_error("Malformed disc index request.");
					}
					DiskIndex request = {};
					memcpy(&request, p_payload.data(), sizeof(request));
					if (!disk_control_taken || !disk_control.set_image_index) {
						return command_error("This core has no disc tray.");
					}
					if (!set_disk_index(static_cast<int>(request.index))) {
						return command_error("The core refused the disc index.");
					}
					return { STATUS_OK, {} };
				}
			case CMD_GET_DISK_INFO:
				{
					if (!disk_control_taken) {
						return command_error("This core has no disc tray.");
					}
					// Registered but without a game: the tray is known and reads as
					// empty, the same answer the in-process session gives.
					DiskInfo info = {};
					info.ejected = is_disk_ejected() ? 1u : 0u;
					info.index = get_disk_index();
					info.count = static_cast<uint32_t>(get_disk_count());
					return { STATUS_OK, std::vector<uint8_t>(reinterpret_cast<uint8_t *>(&info), reinterpret_cast<uint8_t *>(&info) + sizeof(info)) };
				}
			case CMD_REPLACE_DISK:
				{
					if (!game_loaded.load()) {
						return command_error("No game is loaded.");
					}
					const std::string path(p_payload.begin(), p_payload.end());
					std::string error;
					if (!replace_disk(path, error)) {
						return command_error(!error.empty() ? error
								: (disk_control_taken ? "The core rejected the new disc image." : "This core has no disc tray."));
					}
					return { STATUS_OK, {} };
				}
			case CMD_STOP:
			case CMD_QUIT:
				close_core();
				return { STATUS_OK, {} };
			default:
				return { STATUS_ERROR, {} };
		}
	}

	void emu_loop() {
		using clock = std::chrono::steady_clock;
		auto next = clock::now();
		while (!stop_emu.load()) {
			std::shared_ptr<CoreCommand> command;
			{
				std::unique_lock<std::mutex> lock(command_mutex);
				auto wait = std::chrono::milliseconds(5);
				if (game_loaded.load()) {
					const double frame_seconds = 1.0 / (fps > 0.0 ? fps : 60.0);
					const auto frame = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::duration<double>(frame_seconds));
					const auto now = clock::now();
					if (next > now) {
						const auto until = std::chrono::duration_cast<std::chrono::milliseconds>(next - now) + std::chrono::milliseconds(1);
						if (until < wait) {
							wait = until;
						}
					} else {
						wait = std::chrono::milliseconds(0);
					}
				}
				command_cv.wait_for(lock, wait, [&] { return stop_emu.load() || !core_commands.empty(); });
				if (!core_commands.empty()) {
					command = core_commands.front();
					core_commands.pop_front();
				}
			}
			if (command) {
				auto result = execute_core_command(command->type, command->payload);
				command->result.set_value(result);
				if (command->type == CMD_STOP || command->type == CMD_QUIT) {
					break;
				}
				if (command->type == CMD_LOAD_GAME) {
					next = clock::now();
				}
				continue;
			}
			const auto now = clock::now();
			if (game_loaded.load() && now >= next) {
				const double frame_seconds = 1.0 / (fps > 0.0 ? fps : 60.0);
				if (run_core) {
					if (trace_enabled()) {
						log_line("trace: run_core begin");
					}
					run_core();
					if (trace_enabled()) {
						log_line("trace: run_core done");
					}
				}
				if (++frames_since_save >= 300) {
					save_ram();
					frames_since_save = 0;
				}
				next += std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(frame_seconds));
				if (next < now - std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(frame_seconds * 2.0))) {
					next = now;
				}
			}
		}
		close_core();
	}

	int run() {
		log_line("client connected");
		emu_thread = std::thread(&Host::emu_loop, this);
		bool running = true;
		while (running && !quit_requested.load()) {
			pollfd entry = { client_fd, POLLIN, 0 };
			const int ready = poll(&entry, 1, 50);
			if (ready < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;
			}
			if (ready == 0) {
				continue;
			}
			if (entry.revents & (POLLIN | POLLHUP | POLLERR)) {
				Message message = {};
				if (!read_all(client_fd, &message, sizeof(message))) {
					break;
				}
				if (message.size > MAX_MESSAGE_SIZE) {
					log_line("message too large: %u", message.size);
					break;
				}
				if (!handle_command(message)) {
					running = false;
					break;
				}
			}
		}
		stop_emu.store(true);
		command_cv.notify_all();
		if (emu_thread.joinable()) {
			emu_thread.join();
		}
		if (client_fd >= 0) {
			close(client_fd);
		}
		return 0;
	}
};

} // namespace

// The game hands over the client end and nothing else, but a frontend started
// from an anonymous RAM file inherits its own image descriptor and whatever the
// game left open. Keep the streams and the socket; drop the rest.
static void close_inherited_fds(int client_fd) {
	// Keep the standard streams and the socket; drop the rest. Iterate the
	// open descriptors instead of a hardcoded range so a high socket or a
	// low image descriptor is never missed or leaked.
	long open_max = sysconf(_SC_OPEN_MAX);
	if (open_max < 0 || open_max > 65536) {
		open_max = 1024;
	}
	for (long fd = 3; fd < open_max; fd++) {
		if (static_cast<int>(fd) == client_fd) {
			continue;
		}
		close(static_cast<int>(fd));
	}
}

int main(int argc, char **argv) {
	int client_fd = -1;
	const char *log_path = nullptr;
	Host host;
	for (int i = 1; i < argc; i++) {
		const std::string arg = argv[i];
		if (arg == "--fd" && i + 1 < argc) {
			client_fd = atoi(argv[++i]);
		} else if (arg == "--system-dir" && i + 1 < argc) {
			host.system_directory = argv[++i];
		} else if (arg == "--save-dir" && i + 1 < argc) {
			host.save_directory = argv[++i];
		} else if (arg == "--log-file" && i + 1 < argc) {
			log_path = argv[++i];
		}
	}
	if (client_fd < 0) {
		log_line("usage: %s --fd N [--system-dir DIR] [--save-dir DIR]", argv[0]);
		return 2;
	}
	close_inherited_fds(client_fd);
	if (log_path != nullptr) {
		if (FILE *file = freopen(log_path, "a", stderr)) {
			setvbuf(file, nullptr, _IONBF, 0);
		}
	}
	if (host.system_directory.empty()) {
		host.system_directory = ".";
	}
	if (host.save_directory.empty()) {
		host.save_directory = ".";
	}
	if (mkdir(host.system_directory.c_str(), 0755) != 0 && errno != EEXIST) {
		log_line("could not create system directory %s", host.system_directory.c_str());
	}
	if (mkdir(host.save_directory.c_str(), 0755) != 0 && errno != EEXIST) {
		log_line("could not create save directory %s", host.save_directory.c_str());
	}
	g_host = &host;
	// The game owns the other end: a write after it exits must fail the call,
	// not kill the host before it can release the core.
	signal(SIGPIPE, SIG_IGN);
	install_crash_handlers();
	if (!host.attach_fd(client_fd)) {
		return 1;
	}
	return host.run();
}
