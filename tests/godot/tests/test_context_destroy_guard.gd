extends SceneTree

## A core that never returns from context_destroy must not freeze the
## frontend: the first stop gives up after the guard timeout and quarantines
## the session, and later stops of the same core skip the callback.

func _initialize() -> void:
	call_deferred("_run_test")


func _stop_once() -> Dictionary:
	var session := LibretroSession.new()
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")
	var save_directory := ProjectSettings.globalize_path("res://build/context_destroy_saves")
	session.set_save_directory(save_directory)
	if not session.load_core(core_path):
		return {"error": "load_core: " + session.get_last_error()}
	if not session.load_game(rom_path):
		return {"error": "load_game: " + session.get_last_error()}
	session.run_frame()
	var start := Time.get_ticks_msec()
	session.stop()
	return {"ms": Time.get_ticks_msec() - start}


func _run_test() -> void:
	OS.set_environment("DUMMY_HANG_CONTEXT_DESTROY", "1")
	var first := _stop_once()
	if first.has("error"):
		push_error(str(first["error"]))
		quit(1)
		return
	var first_ms := int(first["ms"])
	if first_ms < 450 or first_ms > 3000:
		push_error("The guard should give up after its timeout, got %d ms." % first_ms)
		quit(1)
		return
	var second := _stop_once()
	if second.has("error"):
		push_error(str(second["error"]))
		quit(1)
		return
	var second_ms := int(second["ms"])
	if second_ms > 400:
		push_error("A learned core should skip context_destroy, got %d ms." % second_ms)
		quit(1)
		return
	OS.set_environment("DUMMY_HANG_CONTEXT_DESTROY", "")
	print("Context destroy guard passed: first stop %d ms, learned stop %d ms." % [first_ms, second_ms])
	quit(0)
