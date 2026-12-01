extends SceneTree

## The extension carries the core host: with no host path set, the client runs it
## from an anonymous RAM file, and from a short-lived file in the user data
## directory when that is refused. Either way a game ships no second binary.

func _initialize() -> void:
	call_deferred("_run_test")


func _fail(message: String) -> void:
	push_error(message)
	quit(1)


func _host_directory() -> String:
	return OS.get_user_data_dir().path_join("host")


func _leftovers() -> PackedStringArray:
	var directory := _host_directory()
	if not DirAccess.dir_exists_absolute(directory):
		return PackedStringArray()
	return DirAccess.get_files_at(directory)


func _run(host_file: bool) -> bool:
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
		return false
	if client.get_core_name().is_empty():
		_fail("the embedded host reported no core name.")
		return false
	if not client.load_game(rom_path):
		_fail("load_game: " + client.get_last_error())
		return false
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
		return false
	if audio_frames == 0:
		_fail("the embedded host produced no audio.")
		return false
	client.stop()
	if client.is_alive():
		_fail("the embedded host should die on stop.")
		return false
	# The file is only a way past a kernel that refuses anonymous images: the
	# host maps it and the client removes it, so nothing is left behind.
	if not _leftovers().is_empty():
		_fail("the host image stayed behind: %s" % str(_leftovers()))
		return false
	print("Embedded core host passed (%s): %d frames, %d audio frames." % [
			"file" if host_file else "memory", frames, audio_frames])
	return true


func _run_test() -> void:
	if not _run(false):
		return
	# The same start, forced through the file path a kernel without anonymous
	# files would need.
	OS.set_environment("GODOT_LIBRETRO_HOST_FILE", "1")
	if not _run(true):
		return
	OS.unset_environment("GODOT_LIBRETRO_HOST_FILE")
	quit(0)
