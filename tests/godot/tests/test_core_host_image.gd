extends SceneTree

## The extension carries the core host: with no host path set, the client writes
## it to an anonymous RAM file and runs it from there, so a game ships no second
## binary and nothing of the host reaches the filesystem.

func _initialize() -> void:
	call_deferred("_run_test")


func _fail(message: String) -> void:
	push_error(message)
	quit(1)


func _run_test() -> void:
	var system_directory := ProjectSettings.globalize_path("res://build/host_system")
	var save_directory := ProjectSettings.globalize_path("res://build/host_save")
	DirAccess.make_dir_recursive_absolute(system_directory)
	DirAccess.make_dir_recursive_absolute(save_directory)
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")

	# No set_host_path(): the only source left is the image inside the library.
	var client := CoreHostClient.new()
	client.set_system_directory(system_directory)
	client.set_save_directory(save_directory)
	if not client.load_core(core_path):
		_fail("the embedded host should start without a host path: " + client.get_last_error())
		return
	if client.get_core_name().is_empty():
		_fail("the embedded host reported no core name.")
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
		if frames >= 10 and audio_frames > 0:
			break
	if frames < 10:
		_fail("the embedded host produced %d frames." % frames)
		return
	if audio_frames == 0:
		_fail("the embedded host produced no audio.")
		return
	client.stop()
	if client.is_alive():
		_fail("the embedded host should die on stop.")
		return

	print("Embedded core host passed: %d frames, %d audio frames." % [frames, audio_frames])
	quit(0)
