# godot_libretro

GDExtension host for running Libretro cores inside Godot. `LibretroSession`
dlopens a core, loads a game, runs frames, and hands back video frames, audio
chunks, save RAM, core options and, for hardware-rendering cores, frames
presented through a frontend-owned Vulkan device. The caller drives the
devices a game needs: the pads, the analog sticks, the motion sensors, the
pointer and the light gun, and, for cores that install libretro's disk-control
interface, the emulated disc tray (open it, insert another disc, close it).

The release artifact is a single zip for Linux:

- `godot_libretro-linux-extension-<version>.zip`: the GDExtension for both
  architectures, debug and release, each one carrying the out-of-process core
  host for its architecture. Extract it over a Godot project root and it lands
  in `addons/godot_libretro/...`.

The artifacts target the Godot 4.8 extension API: `api_version=4.8` in the
Makefile builds against `extension_api-4-8.json`, and the addon descriptor
asks for `compatibility_minimum = "4.8"`.

## Cores

The extension is core-agnostic: it loads any Libretro core binary. Prebuilt
Linux cores are available from the official Libretro buildbot, one
`<core>_libretro.so.zip` per architecture under
`https://buildbot.libretro.com/nightly/linux/<arch>/latest/`, with `<arch>`
as `x86_64` or `aarch64`: download the zip for your architecture, unzip it,
and hand the resulting `<core>_libretro.so` to
`LibretroSession.load_core()`. The cores are separate works loaded at
runtime through the Libretro C API; the extension never links them, so their
licenses stay inside their own binaries.

## Core options

`LibretroSession.get_core_options()` (and `CoreHostClient.get_core_options()`)
returns one entry per option the core published: `description`, `values`,
`labels` and `default`, plus the option's `category`, `category_label` and
`category_order` when the core declares v2 categories. A menu can group rows
in the order the core asked for: `description` is then the short name the
core wrote for a grouped list (an option is "Scale" inside "HD Mode 7", not
"HD Mode 7 - Scale"), and it falls back to the standalone name when the option
has no category. A core without categories carries an empty key and label and
an order of `-1`, and an option that names a category the core never declared
shows that key as its label, so nothing silently drops out of the menu.

## Layout

- `src/`: the GDExtension sources (MIT, see `LICENSE`).
- `SConstruct`: builds `build/godot_libretro/<arch>/<variant>/libgodot_libretro.so`
  from objects kept per architecture and variant under `build/obj/<arch>/<variant>/`.
- `.cache/toolchains/`: the pinned cross toolchains, downloaded by `make`.
  `make clean` leaves this cache alone.
- `third_party/`: pinned submodules (godot-cpp, libretro-common).
- `tests/`: the C callback probe (`make test-probe`), the minimal dummy core
  under `tests/dummy/` that stands in for a real core, and a minimal Godot
  project under `tests/godot/` that loads the dummy through the extension
  (`make test-godot`).

## Building

Prerequisites: the submodules at their pinned commits (the Makefile
initializes them), `scons`, `zip`, the Vulkan headers (`libvulkan-dev` on
Debian/Ubuntu; only the headers are used, the extension opens libvulkan at
runtime) and about 1 GB for the toolchains.

```
make toolchains                     # download and verify both toolchains, once
make extension ARCH=arm64 TARGET=template_release
make extension-all                  # full matrix, both architectures
make test-probe                     # drive the dummy through the raw callbacks
make test-godot                     # headless harness, needs a Godot 4.8 engine
make package                        # verify, then the dist/ zip
```

The harness runs the engine the artifacts target, so it needs a 4.8 binary.
`GODOT` takes any of them: one from `PATH`, a downloaded release, or a game
project's vendored engine (`GODOT=vendor/x86_64/godot`). An engine of another
minor version is refused before the run, with the version it reported, instead
of failing later when the extension does not load.

Both architectures cross-compile on the host, so no arm64 machine and no
emulator is involved. `make dummy ARCH=arm64` builds the dummy core for
another architecture, e.g. to run the harness on a device.

`make package` needs the matrix built first: the zip takes its artifacts from
`build/godot_libretro/` and stops with the missing path if it is not there.

Builds go through ccache when it is installed (`CCACHE=` disables it, and
`CCACHE_DIR` moves the cache); the cache lives in `.ccache/`, which `make
clean` keeps, and CI enables it the same way.

## Core host (out of process)

The extension can run a core in a separate process instead of inside the
Godot process. `CoreHostClient` starts the frontend, sends the core and
content paths, and streams frames, audio and input over a socketpair the
client creates before spawning: the descriptor is connected by construction,
so there is no socket path, bind, listen or connect to wait for. The host
owns the core for its whole lifetime: a crash or a hung teardown kills only
that helper, and the client reports it and can start another one.

That frontend is the `godot_libretro` binary, and it travels inside the
extension library: the build links it as read-only data of the architecture it
serves, and the client writes it to an anonymous RAM file (`memfd`) and
executes it from `/proc/self/fd/<n>`. An exported game therefore ships no
second binary and nothing is copied next to the player.

A kernel or a sandbox that refuses to execute an anonymous file gets the same
image written to the user data directory instead, and the file is removed as
soon as the host is running. Those two are the only ways the host starts: it
always comes from the image the extension carries, so there is no host file to
place, name or keep in step.
`GODOT_LIBRETRO_HOST_FILE=1` skips the anonymous file and exercises the written
one, which is what the harness does.

Starting is asynchronous: `begin_load(core)` and `begin_load_game(rom)`
return at once and `load_finished(ok)` is emitted on the main thread when
the core or the content is ready or rejected, so a slow `dlopen` or Vulkan
init never stalls a frame. `load_core()`/`load_game()` keep the blocking
contract by waiting on the same worker, for tests and tools.

The host is built with the same pinned Buildroot toolchain as the extension,
one per architecture, and `make release` / `make package` embed each one in
its extension library. The in-process `LibretroSession` remains available for
editor runs and tests.

## Architecture and the glibc baseline

Objects live under `build/obj/<arch>/<variant>/` because the compiler is part
of the command line SCons signs them with: without the architecture in the
path, the x86-64 build and the arm64 cross build would otherwise pass the
identical command line and share objects.

The artifacts require the glibc of the toolchain's sysroot, not the one of the
machine that builds them. The toolchains here are Bootlin's `2022.08-1`
(GCC 11.3, glibc 2.35), and the libraries reference symbols up to
`GLIBC_2.34`; `readelf --version-info <library>` shows what a build needs.
Raising that baseline is a decision, not a side effect: the version, URL and
sha256 of each architecture's tarball are pinned in the Makefile.
