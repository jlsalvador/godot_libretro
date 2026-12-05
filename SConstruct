#!/usr/bin/env python

import os

godot_cpp_dir = os.environ.get("GODOT_CPP_DIR", "third_party/godot-cpp")

# An external SDK toolchain can replace the host compiler, so the extension
# builds without a container. TOOLCHAIN is the root of the toolchain and
# TOOLCHAIN_TRIPLE the prefix of its tools (e.g. the Bootlin tarballs, whose
# sysroot decides the glibc baseline the artifacts require). godot-cpp imports
# a preconfigured `env` when the top-level SConstruct exports one, which is what
# puts the toolchain in place before its compiler detection runs: setting the
# tools afterwards would leave the flags chosen for the host compiler.
toolchain = os.environ.get("TOOLCHAIN", "")
toolchain_triple = os.environ.get("TOOLCHAIN_TRIPLE", "")
if toolchain:
	def toolchain_tool(name):
		return os.path.join(toolchain, "bin", "%s-%s" % (toolchain_triple, name))

	env = Environment(tools=["default"])
	env["CC"] = toolchain_tool("gcc")
	env["CXX"] = toolchain_tool("g++")
	env["LINK"] = env["CXX"]
	env["SHLINK"] = env["CXX"]
	env["AR"] = toolchain_tool("ar")
	env["AS"] = toolchain_tool("as")
	env["NM"] = toolchain_tool("nm")
	env["RANLIB"] = toolchain_tool("ranlib")
	env["STRIP"] = toolchain_tool("strip")
	Export("env")

env = SConscript(os.path.join(godot_cpp_dir, "SConstruct"))

# The extension links libstdc++ and libgcc statically. Without this, their
# symbols stay in the dynamic table and can interpose on the host process:
# pulling std::filesystem in exported std::__codecvt_utf8_base and friends,
# a host with its own VR runtime resolved them from its client library and
# crashed while creating its instance on ARM64. --exclude-libs hides
# archive symbols while the extension's own godot_libretro_init stays
# exported.
env.Append(LINKFLAGS=["-Wl,--exclude-libs,ALL"])

# SCons runs every action with $ENV, and an Environment built by hand (here or
# by godot-cpp, which then only fixes PATH) starts with none of it: a compiler
# cache would see its built-in defaults instead of CCACHE_DIR and HOME.
# Only the entries the build needs are passed through, never the whole host
# environment.
allowed_env = ["PATH", "HOME", "CCACHE_DIR", "CCACHE_COMPILERCHECK", "CCACHE_BASEDIR", "CCACHE_SLOPPINESS", "TOOLCHAIN", "TOOLCHAIN_TRIPLE", "VULKAN_INCLUDE", "HOST_BLOB", "GODOT_CPP_DIR"]
env["ENV"] = {key: os.environ[key] for key in allowed_env if key in os.environ}

# An optional compiler cache in front of the tools the build chose, host or
# toolchain. A toolchain restored from a cache has fresh mtimes, so the caller
# sets CCACHE_COMPILERCHECK=content when it relies on one.
ccache = os.environ.get("CCACHE", "")
if ccache:
	for name in ["CC", "CXX", "LINK", "SHLINK"]:
		if env[name]:
			env[name] = ccache + " " + env[name]

# A cross toolchain's sysroot does not carry the Vulkan headers, and the host
# include directory must not leak into a cross build (its glibc headers would
# shadow the target's). The caller points this at a directory holding only the
# Vulkan header folders (vulkan/ and vk_video/).
vulkan_include = os.environ.get("VULKAN_INCLUDE", "")
if vulkan_include:
	env.Append(CPPPATH=[vulkan_include])

# libretro.h (and libretro_vulkan.h) come from our own pinned
# libretro-common submodule: the single header source of the extension,
# the C callback probe and the test dummy.
env.Append(
	CPPPATH=[
		"src",
		"third_party/libretro-common/include",
	],
	LIBS=["dl"],
)

target = env["target"]
variant = "debug" if target in ["editor", "template_debug"] else "release"
output_dir = "build/godot_libretro/%s/%s" % (env["arch"], variant)
os.makedirs(output_dir, exist_ok=True)

# Objects live in a directory keyed by architecture and variant. godot-cpp
# already names its own objects that way; ours would otherwise be plain
# src/*.cpp.os, shared by every build: SCons decides by signature of the
# command line and file contents, and two toolchains that pass the very same
# command line (the native container of one architecture and a cross compiler)
# would otherwise share objects, so an x86-64 object could be reused for the
# arm64 library. duplicate=0 keeps src/ clean.
obj_dir = "build/obj/%s/%s" % (env["arch"], variant)
env.VariantDir(obj_dir, "src", duplicate=0)
sources = [os.path.join(obj_dir, node.name) for node in Glob("src/*.cpp")]

# The out-of-process core host travels inside the extension library: the caller
# builds it for the target architecture and points HOST_BLOB at the assembly
# file that turns it into read-only data, so an exported game carries the host
# in the extension instead of shipping a second binary beside it. That image is
# the only host the client runs, so a build without one is an error.
host_blob = os.environ.get("HOST_BLOB", "")
if not host_blob:
	raise SystemExit("HOST_BLOB is not set: the extension has to carry the core host")
if not os.path.isfile(host_blob):
	raise SystemExit("HOST_BLOB is missing: %s" % host_blob)
sources.append(host_blob)

library = env.SharedLibrary(
	"%s/libgodot_libretro%s" % (output_dir, env["SHLIBSUFFIX"]),
	source=sources,
)
env.NoCache(library)
Default(library)
