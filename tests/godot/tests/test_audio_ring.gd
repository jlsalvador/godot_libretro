extends SceneTree

## The core produces audio in per-frame bursts and the frontend drains it at
## its own cadence. The ring must not lose or repeat samples when the core
## runs ahead (or behind) the render loop.

const AUDIO_FRAMES_PER_RUN := 800


func _initialize() -> void:
	call_deferred("_run_test")


func _run_test() -> void:
	var session := LibretroSession.new()
	var core_path := ProjectSettings.globalize_path("res://build/libretro/%s/dummy_libretro.so" % Engine.get_architecture_name())
	var rom_path := ProjectSettings.globalize_path("res://roms/sample.dmy")
	session.set_save_directory(ProjectSettings.globalize_path("res://build/audio_ring_saves"))
	if not session.load_core(core_path):
		push_error("load_core: " + session.get_last_error())
		quit(1)
		return
	if not session.load_game(rom_path):
		push_error("load_game: " + session.get_last_error())
		session.stop()
		quit(1)
		return
	var total := 0
	for i in range(20):
		session.run_frame()
	var burst: PackedVector2Array = session.call("get_audio_buffer")
	total += burst.size()
	if burst.size() != 20 * AUDIO_FRAMES_PER_RUN:
		push_error("A 20-frame burst should drain %d frames, got %d." % [20 * AUDIO_FRAMES_PER_RUN, burst.size()])
		session.stop()
		quit(1)
		return
	if not (session.call("get_audio_buffer") as PackedVector2Array).is_empty():
		push_error("Draining twice should leave the ring empty.")
		session.stop()
		quit(1)
		return
	for i in range(5):
		session.run_frame()
	total += (session.call("get_audio_buffer") as PackedVector2Array).size()
	for i in range(5):
		session.run_frame()
	total += (session.call("get_audio_buffer") as PackedVector2Array).size()
	if total != 30 * AUDIO_FRAMES_PER_RUN:
		push_error("Interleaved stops should account for 30 frames, got %d." % total)
		session.stop()
		quit(1)
		return
	session.stop()
	print("Audio ring test passed: %d frames over a 20-frame burst and interleaved drains." % total)
	quit(0)
