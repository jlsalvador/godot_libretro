extends SceneTree

# RETRO_DEVICE_LIGHTGUN from libretro.h: the device a port must be wired to
# before a core polls the gun on it.
const RETRO_DEVICE_LIGHTGUN := 4

const DummyHelpers := preload("res://tests/dummy_helpers.gd")

## The remote client spawns the core host, loads a core and content, consumes
## frames/audio, and stops it. A crash or hang in the host must not affect
## this process.

func _initialize() -> void:
	call_deferred("_run_test")


func _fail(message: String) -> void:
	push_error(message)
	quit(1)

## The dummy paints every pixel of a frame with one 0RGB1555 color,
## 0x7C00 | (counter & 0x1F), and the host widens it to RGBA. A frame is
## therefore one repeated pixel of R=255, G=0, A=255 and a blue made of five
## bits, at the size the host announced: anything else means the reply was
## misread, shifted or truncated on the way in.
func _frame_problem(image: PackedByteArray, width: int, height: int) -> String:
	var expected := width * height * 4
	if image.size() != expected:
		return "the frame has %d bytes, not the %d of a %dx%d RGBA image" % [
				image.size(), expected, width, height]
	# The pixel is four bytes, so quarters compare whole pixels of the same
	# image: a reply read one byte off cannot make all of them equal.
	var quarter := image.size() / 4
	var first := image.slice(0, quarter)
	if first != image.slice(quarter, quarter * 2) or first != image.slice(quarter * 2, quarter * 3):
		return "the frame is not one repeated pixel"
	var pixel := image.decode_u32(0)
	var red := pixel & 0xFF
	var green := (pixel >> 8) & 0xFF
	var blue := (pixel >> 16) & 0xFF
	var alpha := (pixel >> 24) & 0xFF
	if red != 255 or green != 0 or alpha != 255:
		return "the frame pixel is R %d, G %d, A %d, not the dummy's white" % [red, green, alpha]
	var five := blue >> 3
	if blue != ((five << 3) | (five >> 2)):
		return "the frame blue is %d, not the dummy's five-bit counter" % blue
	return ""

func _run_test() -> void:
	var client := CoreHostClient.new()
	var system_directory := ProjectSettings.globalize_path("res://build/host_system")
	var save_directory := ProjectSettings.globalize_path("res://build/host_save")
	DirAccess.make_dir_recursive_absolute(system_directory)
	DirAccess.make_dir_recursive_absolute(save_directory)
	client.set_system_directory(system_directory)
	client.set_save_directory(save_directory)
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")
	# The next disc is a real file under res://: the client resolves the path
	# before sending it and the host reads its content, so a made-up path would
	# fail on both counts.
	var disc_path := "res://build/discs/disc-two.bin"
	var disc_error := DummyHelpers.write_disc_image(disc_path)
	if not disc_error.is_empty():
		_fail(disc_error)
		return
	var disc_filesystem_path := ProjectSettings.globalize_path(disc_path)
	if not client.load_core(core_path):
		_fail("load_core: " + client.get_last_error())
		return
	var options: Dictionary = client.get_core_options()
	var language: Dictionary = options.get("dummy_language", {})
	var labels: PackedStringArray = language.get("labels", PackedStringArray())
	if not labels.has("English") or not labels.has("Japanese"):
		_fail("the host should carry option labels, got %s" % str(labels))
		return
	if str(language.get("description", "")) != "Language":
		_fail("the host should carry the categorized option's short name, got %s" % str(language))
		return
	if str(language.get("category", "")) != "core" \
			or str(language.get("category_label", "")) != "Core" \
			or int(language.get("category_order", -1)) != 0:
		_fail("the host should carry the option's category, got %s" % str(language))
		return
	var renderer: Dictionary = options.get("dummy_renderer", {})
	if str(renderer.get("description", "")) != "Renderer" \
			or str(renderer.get("category", "")) != "graphics" \
			or str(renderer.get("category_label", "")) != "Graphics > Hardware" \
			or int(renderer.get("category_order", -1)) != 1:
		_fail("the host should keep the core's category order, got %s" % str(renderer))
		return
	var cursor: Dictionary = options.get("dummy_cursor", {})
	if str(cursor.get("description", "")) != "Cursor Visible" \
			or str(cursor.get("category", "")) != "" \
			or int(cursor.get("category_order", 0)) != -1:
		_fail("an option without a category should keep its standalone name, got %s" % str(cursor))
		return
	var overclock: Dictionary = options.get("dummy_overclock", {})
	if str(overclock.get("description", "")) != "Overclock" \
			or str(overclock.get("category", "")) != "unlisted" \
			or str(overclock.get("category_label", "")) != "unlisted" \
			or int(overclock.get("category_order", 0)) != -1:
		_fail("an undeclared category should show its key, got %s" % str(overclock))
		return
	var devices: Array = client.get_port_devices(0)
	var device_labels: Array = []
	for device in devices:
		device_labels.append(str(device.get("label", "")))
	if not device_labels.has("Pad") or not device_labels.has("Gun"):
		_fail("the host should carry the core's port devices, got %s" % str(device_labels))
		return
	if not client.load_game(rom_path):
		_fail("load_game: " + client.get_last_error())
		return
	var frames := 0
	var audio_frames := 0
	for i in range(400):
		var image: PackedByteArray = client.get_video_frame()
		if not image.is_empty():
			var problem := _frame_problem(image, int(client.get_video_width()), int(client.get_video_height()))
			if not problem.is_empty():
				_fail(problem)
				return
			frames += 1
		var samples: PackedVector2Array = client.get_audio_buffer()
		audio_frames += samples.size()
		OS.delay_msec(1)
		if frames >= 20 and audio_frames > 0:
			break
	if frames < 10:
		_fail("the host produced %d frames" % frames)
		return
	if audio_frames == 0:
		_fail("the host produced no audio")
		return
	# A frontend that aims at a screen sends the pointer; the dummy keeps the
	# last one in its serialized state, so the wire is checked end to end.
	client.set_pointer(0, Vector2(0.5, -0.25), true)
	var frames_before := client.get_video_frames_received()
	var pointer_deadline := Time.get_ticks_msec() + 2000
	while client.get_video_frames_received() < frames_before + 2 and Time.get_ticks_msec() < pointer_deadline:
		OS.delay_msec(1)
	var state: PackedByteArray = client.create_save_state()
	if state.size() < 21:
		_fail("the dummy state is too short: %d bytes" % state.size())
		return
	var pointer_x := state.decode_s16(16)
	var pointer_y := state.decode_s16(18)
	if pointer_x < 16000 or pointer_y > -8000 or state[20] != 1:
		_fail("the host should forward the pointer, got x=%d y=%d pressed=%d" % [pointer_x, pointer_y, state[20]])
		return
	# A light gun port reads the same absolute aim through its own device, plus
	# the buttons a pointer does not carry. The dummy polls the gun only on a
	# port the frontend wired it to, so that comes first; the buttons are the
	# keys set_lightgun() names.
	if not client.set_controller_port_device(0, RETRO_DEVICE_LIGHTGUN):
		_fail("the host should wire the light gun to port 0")
		return
	client.set_lightgun(0, Vector2(-0.5, 0.25), {
		"trigger": true, "reload": true, "aux_a": true, "aux_c": true,
		"start": true, "dpad_up": true, "dpad_right": true,
	})
	frames_before = client.get_video_frames_received()
	var gun_deadline := Time.get_ticks_msec() + 2000
	while client.get_video_frames_received() < frames_before + 2 and Time.get_ticks_msec() < gun_deadline:
		OS.delay_msec(1)
	state = client.create_save_state()
	if state.size() < 29:
		_fail("the dummy state is too short: %d bytes" % state.size())
		return
	var gun_x := state.decode_s16(21)
	var gun_y := state.decode_s16(23)
	var gun_flags := state.decode_u32(25)
	# trigger, reload, aux A, aux C, start, dpad up and right.
	var expected_gun_flags := (1 << 1) | (1 << 2) | (1 << 3) | (1 << 11) | (1 << 5) | (1 << 7) | (1 << 10)
	if gun_x > -15000 or gun_y < 7500 or gun_flags != expected_gun_flags:
		_fail("the host should forward the light gun, got x=%d y=%d flags=%d" % [gun_x, gun_y, gun_flags])
		return
	# An aim off the screen travels as the device's out-of-bounds point, which
	# a core reads as -0x8000 in both axes, whatever position came in.
	client.set_lightgun(0, Vector2(0.5, 0.5), {"offscreen": true, "trigger": true})
	frames_before = client.get_video_frames_received()
	var offscreen_deadline := Time.get_ticks_msec() + 2000
	while client.get_video_frames_received() < frames_before + 2 and Time.get_ticks_msec() < offscreen_deadline:
		OS.delay_msec(1)
	state = client.create_save_state()
	var offscreen_flags := state.decode_u32(25)
	var offscreen_x := state.decode_s16(21)
	var offscreen_y := state.decode_s16(23)
	# offscreen and trigger, no other button.
	if offscreen_flags != (1 | (1 << 1)) or offscreen_x != -32768 or offscreen_y != -32768:
		_fail("the host should forward an offscreen shot, got flags=%d x=%d y=%d" % [
			offscreen_flags, offscreen_x, offscreen_y])
		return
	# The host owns the core's disc tray too: it reports the tray and moves the
	# slot itself, not only the image behind it.
	var disk_info: Dictionary = client.get_disk_info()
	if int(disk_info.get("count", 0)) != 2:
		_fail("the host should report the core's two discs, got %s" % str(disk_info))
		return
	if int(disk_info.get("index", -1)) != 0 or bool(disk_info.get("ejected", true)):
		_fail("the host should report a closed tray holding disc 0, got %s" % str(disk_info))
		return
	if client.set_disk_index(1):
		_fail("the core must refuse an index while the tray is closed")
		return
	if not client.has_disk_control() or client.is_disk_ejected() or client.get_disk_count() != 2:
		_fail("the host should offer the session's tray surface: control=%s ejected=%s count=%d" % [
			client.has_disk_control(), client.is_disk_ejected(), client.get_disk_count()])
		return
	if client.get_disk_index() != 0:
		_fail("the host should report disc 0 in the tray, got %d" % client.get_disk_index())
		return
	if not client.set_disk_ejected(true) or not client.set_disk_index(1):
		_fail("the host should move an open tray to disc 1")
		return
	# An index at or past the image count is how the interface removes the
	# disk: the drive reports no current image until one is put back.
	if not client.set_disk_index(client.get_disk_count()):
		_fail("the host should accept an empty tray index")
		return
	if client.get_disk_index() < client.get_disk_count():
		_fail("an empty tray should report no image, got index %d of %d" % [
			client.get_disk_index(), client.get_disk_count()])
		return
	if not client.set_disk_index(1):
		_fail("the host should put disc 1 back into the open tray")
		return
	disk_info = client.get_disk_info()
	if int(disk_info.get("index", -1)) != 1 or not bool(disk_info.get("ejected", false)):
		_fail("the host should report disc 1 in an open tray, got %s" % str(disk_info))
		return
	# replace_disk() opens the tray, replaces the image and closes it again.
	if not client.replace_disk(disc_path):
		_fail("the host should swap the disc image")
		return
	state = client.create_save_state()
	if state.size() < 48:
		_fail("the dummy state is too short: %d bytes" % state.size())
		return
	var disk_flags := state.decode_u32(29)
	var disk_hash := state.decode_u32(33)
	var expected_disk_flags := (1 << 1) | (1 << 2) | (1 << 3)
	if state[41] != 1:
		_fail("the host should let the core install the extended interface")
		return
	if disk_flags != expected_disk_flags or disk_hash != DummyHelpers.fnv1a(disc_filesystem_path):
		_fail("the host should forward the disc swap, got flags=%d hash=%d" % [disk_flags, disk_hash])
		return
	if state.decode_u32(42) != 1 or state[46] != 0:
		_fail("the host should leave disc 1 in a closed tray, got index=%d ejected=%d" % [
			state.decode_u32(42), state[46]])
		return
	# A swap from an empty tray still inserts the image: the host replaces the
	# first slot instead of the index the core reports as "no image".
	if not client.set_disk_ejected(true) or not client.set_disk_index(client.get_disk_count()):
		_fail("the host should report an empty tray")
		return
	if not client.replace_disk(disc_path):
		_fail("the host should insert an image into an empty tray: " + client.get_last_error())
		return
	if client.get_disk_index() >= client.get_disk_count():
		_fail("an inserted image should hold a valid slot, got %d of %d" % [
			client.get_disk_index(), client.get_disk_count()])
		return
	var alive_before := client.is_alive()
	client.stop()
	var alive_after := client.is_alive()
	if not alive_before or alive_after:
		_fail("the host lifetime is wrong: %s -> %s" % [alive_before, alive_after])
		return

	# Asynchronous start: begin_load returns at once and the host reports by
	# signal, so the game never waits for fork, dlopen or the core's init.
	var async_client := CoreHostClient.new()
	async_client.set_system_directory(system_directory)
	async_client.set_save_directory(save_directory)
	var finished: Array = []
	async_client.load_finished.connect(func(ok: bool) -> void: finished.append(ok))
	var begin_started := Time.get_ticks_usec()
	if not async_client.begin_load(core_path):
		_fail("begin_load: " + async_client.get_last_error())
		return
	var begin_us := Time.get_ticks_usec() - begin_started
	if begin_us > 20000:
		_fail("begin_load blocked for %d us." % begin_us)
		return
	var async_deadline := Time.get_ticks_msec() + 5000
	while finished.is_empty() and Time.get_ticks_msec() < async_deadline:
		await process_frame
	if finished.is_empty():
		_fail("begin_load never reported the finished load.")
		return
	if not finished[0]:
		_fail("begin_load failed: " + async_client.get_last_error())
		return
	if async_client.get_load_state() != CoreHostClient.LOAD_READY:
		_fail("begin_load ended in state %d." % async_client.get_load_state())
		return
	async_client.stop()
	if async_client.is_alive():
		_fail("stop should kill the asynchronously loaded host.")
		return

	# A failed asynchronous load reports it instead of throwing.
	var failed_client := CoreHostClient.new()
	failed_client.set_system_directory(system_directory)
	failed_client.set_save_directory(save_directory)
	var failed_results: Array = []
	failed_client.load_finished.connect(func(ok: bool) -> void: failed_results.append(ok))
	if not failed_client.begin_load(ProjectSettings.globalize_path("res://build/libretro/%s/missing_libretro.so" % Engine.get_architecture_name())):
		_fail("begin_load should accept the request and report the failure later.")
		return
	var failed_deadline := Time.get_ticks_msec() + 5000
	while failed_results.is_empty() and Time.get_ticks_msec() < failed_deadline:
		await process_frame
	if failed_results.is_empty() or failed_results[0]:
		_fail("A missing core must report a failed load.")
		return
	if failed_client.get_load_state() != CoreHostClient.LOAD_FAILED:
		_fail("A missing core ended in state %d." % failed_client.get_load_state())
		return
	failed_client.stop()

	# Stopping while a load runs returns promptly and leaves nothing behind.
	var cancel_client := CoreHostClient.new()
	cancel_client.set_system_directory(system_directory)
	cancel_client.set_save_directory(save_directory)
	if not cancel_client.begin_load(core_path):
		_fail("cancel: begin_load: " + cancel_client.get_last_error())
		return
	var cancel_started := Time.get_ticks_msec()
	cancel_client.stop()
	var cancel_ms := Time.get_ticks_msec() - cancel_started
	if cancel_client.is_alive() or cancel_client.get_load_state() != CoreHostClient.LOAD_IDLE:
		_fail("stop during a load left the host or the load state behind.")
		return
	if cancel_ms > 1000:
		_fail("stop during a load took %d ms." % cancel_ms)
		return
	# A core pinned to the older disk-control interface finds the same tray.
	# The host child inherits this process's environment, so the pin reaches
	# its retro_init and only the classic interface is installed.
	OS.set_environment("DUMMY_DISK_INTERFACE", "plain")
	var plain_client := CoreHostClient.new()
	plain_client.set_system_directory(system_directory)
	plain_client.set_save_directory(save_directory)
	if not plain_client.load_core(core_path):
		OS.unset_environment("DUMMY_DISK_INTERFACE")
		_fail("the host should load the dummy for the classic interface: " + plain_client.get_last_error())
		return
	OS.unset_environment("DUMMY_DISK_INTERFACE")
	if not plain_client.load_game(rom_path):
		_fail("the host should load the ROM for the classic interface: " + plain_client.get_last_error())
		return
	if not plain_client.replace_disk(disc_path):
		_fail("the host should swap the disc image through the classic interface")
		return
	var plain_state: PackedByteArray = plain_client.create_save_state()
	if plain_state.size() < 48 or plain_state.decode_u32(33) != DummyHelpers.fnv1a(disc_filesystem_path):
		_fail("the host should forward the classic disc swap, got %d bytes and hash %d" % [
			plain_state.size(), plain_state.decode_u32(33)])
		return
	if plain_state[41] != 0:
		_fail("the host should not install the extended interface when the core pins the classic one")
		return
	plain_client.stop()

	# A core that asks for the content in memory (no need_fullpath) receives it
	# on a disc swap too: the host fills the same game info it fills on load.
	OS.set_environment("DUMMY_NEED_FULLPATH", "0")
	var memory_client := CoreHostClient.new()
	memory_client.set_system_directory(system_directory)
	memory_client.set_save_directory(save_directory)
	if not memory_client.load_core(core_path):
		OS.unset_environment("DUMMY_NEED_FULLPATH")
		_fail("the host should load the dummy for the in-memory path: " + memory_client.get_last_error())
		return
	OS.unset_environment("DUMMY_NEED_FULLPATH")
	# The tray belongs to the running game: before one is loaded, the refusal
	# says so instead of blaming the core, and the tray reads as empty exactly
	# like the in-process session reports it.
	if memory_client.set_disk_ejected(true) \
			or not memory_client.get_last_error().contains("No game is loaded"):
		_fail("a tray command before load_game should say no game is loaded, got: " + memory_client.get_last_error())
		return
	if not memory_client.has_disk_control():
		_fail("the core registers its tray in retro_init, before load_game")
		return
	var idle_tray: Dictionary = memory_client.get_disk_info()
	if idle_tray.is_empty() or int(idle_tray.get("count", 0)) != 0 or int(idle_tray.get("index", 0)) != -1:
		_fail("the tray should read as empty before load_game, got %s" % str(idle_tray))
		return
	if not memory_client.load_game(rom_path):
		_fail("the host should load the ROM for the in-memory path: " + memory_client.get_last_error())
		return
	if not memory_client.replace_disk(disc_path):
		_fail("the host should carry the image content in the swap: " + memory_client.get_last_error())
		return
	var memory_state: PackedByteArray = memory_client.create_save_state()
	if memory_state.size() < 48 or memory_state.decode_u32(33) != DummyHelpers.fnv1a(disc_filesystem_path):
		_fail("the host should give the core the image it was handed")
		return
	memory_client.stop()

	# A core that installs no disk-control interface: the host must report the
	# missing tray, not an empty one, and refuse every tray command.
	OS.set_environment("DUMMY_DISK_INTERFACE", "none")
	var trayless_client := CoreHostClient.new()
	trayless_client.set_system_directory(system_directory)
	trayless_client.set_save_directory(save_directory)
	if not trayless_client.load_core(core_path):
		OS.unset_environment("DUMMY_DISK_INTERFACE")
		_fail("the host should load the dummy without a tray: " + trayless_client.get_last_error())
		return
	OS.unset_environment("DUMMY_DISK_INTERFACE")
	if not trayless_client.load_game(rom_path):
		_fail("the host should load the ROM without a tray: " + trayless_client.get_last_error())
		return
	if trayless_client.has_disk_control() or not trayless_client.get_disk_info().is_empty():
		_fail("a core without disk control must report no tray, got %s" % str(trayless_client.get_disk_info()))
		return
	if trayless_client.set_disk_ejected(true) or trayless_client.set_disk_index(0) \
			or trayless_client.replace_disk(disc_path):
		_fail("every tray command must fail when the core has no disk control")
		return
	if not trayless_client.get_last_error().contains("no disc tray"):
		_fail("the refusal should say why, got: " + trayless_client.get_last_error())
		return
	trayless_client.stop()

	print("Core host client passed: %d frames, %d audio frames, begin_load %d us." % [frames, audio_frames, begin_us])
	quit(0)
