// CLI probe for godot_libretro: spawns the host, loads a core and
// content, consumes frames/audio, and stops it. Development harness only.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/core_host_protocol.h"

using namespace godot_libretro_host;

namespace {

// One end of a socketpair, inherited by the host before exec: connected by
// construction, so there is nothing to connect to or wait for.
int spawn_host(const std::string &host_path, const std::string &system_dir, const std::string &save_dir, pid_t &child) {
	int fds[2] = { -1, -1 };
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
		return -1;
	}
	child = fork();
	if (child < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (child == 0) {
		// Keep fd 3 as the host end; close the other copy, and never close
		// the descriptor we just placed on 3.
		if (fds[1] != 3) {
			dup2(fds[1], 3);
			close(fds[1]);
		}
		if (fds[0] != 3) {
			close(fds[0]);
		}
		execl(host_path.c_str(), host_path.c_str(), "--fd", "3",
				"--system-dir", system_dir.c_str(), "--save-dir", save_dir.c_str(), static_cast<char *>(nullptr));
		_exit(127);
	}
	close(fds[1]);
	return fds[0];
}

bool write_all(int fd, const void *data, size_t size) {
	const auto *bytes = static_cast<const uint8_t *>(data);
	while (size > 0) {
		const ssize_t written = write(fd, bytes, size);
		if (written <= 0) {
			return false;
		}
		bytes += written;
		size -= static_cast<size_t>(written);
	}
	return true;
}

bool read_all(int fd, void *data, size_t size) {
	auto *bytes = static_cast<uint8_t *>(data);
	while (size > 0) {
		const ssize_t got = read(fd, bytes, size);
		if (got <= 0) {
			return false;
		}
		bytes += got;
		size -= static_cast<size_t>(got);
	}
	return true;
}

bool request(int fd, uint32_t command, const void *payload, uint32_t size, Reply &reply, std::vector<uint8_t> &body) {
	const Message message = { command, size };
	if (!write_all(fd, &message, sizeof(message))) {
		return false;
	}
	if (size > 0 && !write_all(fd, payload, size)) {
		return false;
	}
	if (!read_all(fd, &reply, sizeof(reply))) {
		return false;
	}
	body.resize(reply.size);
	return body.empty() || read_all(fd, body.data(), body.size());
}

bool request(int fd, uint32_t command, const std::string &payload, Reply &reply, std::vector<uint8_t> &body) {
	return request(fd, command, payload.data(), static_cast<uint32_t>(payload.size()), reply, body);
}

std::string error_of(const std::vector<uint8_t> &body) {
	return std::string(reinterpret_cast<const char *>(body.data()), body.size());
}

} // namespace

int main(int argc, char **argv) {
	if (argc < 6) {
		fprintf(stderr, "usage: %s <host> <core> <rom> <system-dir> <save-dir> [frames]\n", argv[0]);
		return 2;
	}
	const std::string host_path = argv[1];
	const std::string core_path = argv[2];
	const std::string rom_path = argv[3];
	const std::string system_dir = argv[4];
	const std::string save_dir = argv[5];
	const int wanted_frames = argc > 6 ? atoi(argv[6]) : 120;
	pid_t child = -1;
	const int fd = spawn_host(host_path, system_dir, save_dir, child);
	if (fd < 0) {
		fprintf(stderr, "probe: could not connect to the host\n");
		kill(child, SIGKILL);
		return 1;
	}
	Reply reply = {};
	std::vector<uint8_t> body;
	if (!request(fd, CMD_HELLO, nullptr, 0, reply, body) || reply.status != STATUS_OK) {
		fprintf(stderr, "probe: HELLO failed\n");
		return 1;
	}
	uint32_t version = 0;
	if (body.size() == sizeof(version)) {
		memcpy(&version, body.data(), sizeof(version));
	}
	printf("probe: protocol %u\n", version);
	if (!request(fd, CMD_LOAD_CORE, core_path, reply, body) || reply.status != STATUS_OK) {
		fprintf(stderr, "probe: LOAD_CORE failed: %s\n", error_of(body).c_str());
		return 1;
	}
	if (const char *options = getenv("PROBE_OPTIONS")) {
		std::string remaining = options;
		while (!remaining.empty()) {
			const size_t split = remaining.find(';');
			const std::string entry = split == std::string::npos ? remaining : remaining.substr(0, split);
			remaining = split == std::string::npos ? "" : remaining.substr(split + 1);
			const size_t equals = entry.find('=');
			if (equals == std::string::npos) {
				continue;
			}
			std::string payload = entry.substr(0, equals) + '\0' + entry.substr(equals + 1);
			request(fd, CMD_SET_OPTION, payload, reply, body);
		}
	}
	if (!request(fd, CMD_LOAD_GAME, rom_path, reply, body) || reply.status != STATUS_OK) {
		fprintf(stderr, "probe: LOAD_GAME failed: %s\n", error_of(body).c_str());
		return 1;
	}
	CoreInfo info = {};
	if (body.size() == sizeof(info)) {
		memcpy(&info, body.data(), sizeof(info));
	}
	printf("probe: loaded, %.2f fps, %.0f Hz, %ux%u\n", info.frames_per_second, info.audio_sample_rate, info.width, info.height);

	int frames = 0;
	uint32_t last_frame_id = 0;
	size_t audio_samples = 0;
	const auto start = std::chrono::steady_clock::now();
	while (frames < wanted_frames) {
		InputState input = {};
		if ((frames / 30) % 2 == 0) {
			input.buttons[0] = 1u << 3;
		}
		const Message message = { CMD_INPUT, sizeof(input) };
		write_all(fd, &message, sizeof(message));
		write_all(fd, &input, sizeof(input));

		if (request(fd, CMD_GET_AUDIO, nullptr, 0, reply, body) && reply.status == STATUS_OK) {
			audio_samples += body.size() / 2;
		}
		if (request(fd, CMD_GET_FRAME, nullptr, 0, reply, body) && reply.status == STATUS_OK) {
			if (body.size() >= 12) {
				uint32_t id = 0;
				uint32_t width = 0;
				uint32_t height = 0;
				memcpy(&id, body.data(), sizeof(id));
				memcpy(&width, body.data() + 4, sizeof(width));
				memcpy(&height, body.data() + 8, sizeof(height));
				if (frames == 0) {
					printf("probe: first frame %ux%u id=%u bytes=%zu\n", width, height, id, body.size());
				}
				if (id != last_frame_id) {
					last_frame_id = id;
					frames++;
				}
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	printf("probe: %d frames in %.2f s (%.1f fps), %zu audio samples\n", frames, elapsed, frames / elapsed, audio_samples);
	const auto stop_start = std::chrono::steady_clock::now();
	request(fd, CMD_STOP, nullptr, 0, reply, body);
	const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_start).count();
	close(fd);
	int status = 0;
	for (int i = 0; i < 50; i++) {
		if (waitpid(child, &status, WNOHANG) == child) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	printf("probe: stop %lld ms, child status %d\n", static_cast<long long>(stop_ms), status);
	return 0;
}
