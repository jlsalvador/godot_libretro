extends SceneTree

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
	var alive_before := client.is_alive()
	client.stop()
	var alive_after := client.is_alive()
	if not alive_before or alive_after:
		_fail("the host lifetime is wrong: %s -> %s" % [alive_before, alive_after])
		return
	print("Core host client passed: %d frames, %d audio frames." % [frames, audio_frames])
	quit(0)
