extends SceneTree

# RETRO_DEVICE_LIGHTGUN from libretro.h: the device a port must be wired to
# before a core polls the gun on it.
const RETRO_DEVICE_LIGHTGUN := 4

## The remote client spawns the core host, loads a core and content, consumes
## frames/audio, and stops it. A crash or hang in the host must not affect
## this process.

func _initialize() -> void:
	call_deferred("_run_test")


func _fail(message: String) -> void:
	push_error(message)
	quit(1)


func _run_test() -> void:
	var client := CoreHostClient.new()
	client.set_host_path(ProjectSettings.globalize_path("res://build/core-host/%s/godot_libretro" % Engine.get_architecture_name()))
	var system_directory := ProjectSettings.globalize_path("res://build/host_system")
	var save_directory := ProjectSettings.globalize_path("res://build/host_save")
	DirAccess.make_dir_recursive_absolute(system_directory)
	DirAccess.make_dir_recursive_absolute(save_directory)
	client.set_system_directory(system_directory)
	client.set_save_directory(save_directory)
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")
	if not client.load_core(core_path):
		_fail("load_core: " + client.get_last_error())
		return
	var options: Dictionary = client.get_core_options()
	var language: Dictionary = options.get("dummy_language", {})
	var labels: PackedStringArray = language.get("labels", PackedStringArray())
	if not labels.has("English") or not labels.has("Japanese"):
		_fail("the host should carry option labels, got %s" % str(labels))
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
	var alive_before := client.is_alive()
	client.stop()
	var alive_after := client.is_alive()
	if not alive_before or alive_after:
		_fail("the host lifetime is wrong: %s -> %s" % [alive_before, alive_after])
		return

	# Asynchronous start: begin_load returns at once and the host reports by
	# signal, so the game never waits for fork, dlopen or the core's init.
	var async_client := CoreHostClient.new()
	async_client.set_host_path(ProjectSettings.globalize_path("res://build/core-host/%s/godot_libretro" % Engine.get_architecture_name()))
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
	failed_client.set_host_path(ProjectSettings.globalize_path("res://build/core-host/%s/godot_libretro" % Engine.get_architecture_name()))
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
	cancel_client.set_host_path(ProjectSettings.globalize_path("res://build/core-host/%s/godot_libretro" % Engine.get_architecture_name()))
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

	print("Core host client passed: %d frames, %d audio frames, begin_load %d us." % [frames, audio_frames, begin_us])
	quit(0)
