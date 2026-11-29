extends SceneTree

## run_frame on a dedicated thread while the main thread drives input and
## stops the session: the extension serializes both without deadlocking.

var _worker: Thread
var _frames := 0


func _initialize() -> void:
	call_deferred("_run_test")


func _loop(session: LibretroSession) -> void:
	while session.is_game_loaded():
		session.set_joypad_button(0, 0, true)
		session.set_analog_axis(0, 0, 0.5)
		session.run_frame()
		_frames += 1
		OS.delay_usec(1000)


func _run_test() -> void:
	var session := LibretroSession.new()
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")
	session.set_save_directory(ProjectSettings.globalize_path("res://build/core_thread_saves"))
	if not session.load_core(core_path):
		push_error("load_core: " + session.get_last_error())
		quit(1)
		return
	if not session.load_game(rom_path):
		push_error("load_game: " + session.get_last_error())
		session.stop()
		quit(1)
		return
	_worker = Thread.new()
	_worker.start(_loop.bind(session))
	OS.delay_msec(250)
	var start := Time.get_ticks_msec()
	session.stop()
	var stop_ms := Time.get_ticks_msec() - start
	_worker.wait_to_finish()
	if _frames < 1:
		push_error("The emulation thread never ran a frame.")
		quit(1)
		return
	if stop_ms > 2000:
		push_error("stop blocked for %d ms behind the emulation thread." % stop_ms)
		quit(1)
		return
	print("Core thread test passed: %d frames, stop %d ms." % [_frames, stop_ms])
	quit(0)
