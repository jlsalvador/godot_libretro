/* A core host that speaks another protocol version.
 *
 * The client spawns a host with the socketpair descriptor and checks the
 * version it answers before sending anything else. A host from an older or
 * newer build is the one case a real binary cannot reproduce on demand, so
 * this stand-in answers the handshake with a version nobody uses and the
 * suite asserts the client refuses it with a message a player can read.
 *
 * Usage: the client passes the descriptor as --fd N; nothing else is read. */

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include "../src/core_host_protocol.h"

namespace {

// The descriptor the client hands to the host it spawns, given as --fd. The
// fallback is the number the client uses today, in case it ever stops naming it.
constexpr int DEFAULT_HOST_FD = 3;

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

} // namespace

int main(int argc, char **argv) {
	int host_fd = DEFAULT_HOST_FD;
	for (int index = 1; index < argc; index++) {
		if (std::strcmp(argv[index], "--fd") == 0 && index + 1 < argc) {
			host_fd = std::atoi(argv[index + 1]);
		}
	}
	godot_libretro_host::Message request = {};
	if (!read_all(host_fd, &request, sizeof(request))) {
		return 1;
	}
	if (request.command != godot_libretro_host::CMD_HELLO) {
		return 1;
	}
	// A version this extension does not speak, on purpose.
	const uint32_t version = godot_libretro_host::PROTOCOL_VERSION + 1;
	const godot_libretro_host::Reply reply = {
		request.command, godot_libretro_host::STATUS_OK, static_cast<uint32_t>(sizeof(version))
	};
	if (!write_all(host_fd, &reply, sizeof(reply))) {
		return 1;
	}
	if (!write_all(host_fd, &version, sizeof(version))) {
		return 1;
	}
	// The client should now close the connection and never talk to us again.
	return 0;
}
