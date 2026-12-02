extends SceneTree

# RETRO_DEVICE_LIGHTGUN from libretro.h: the device a port must be wired to
# before a core polls the gun on it.
const RETRO_DEVICE_LIGHTGUN := 4

const DummyHelpers := preload("res://tests/dummy_helpers.gd")


# Drives the test dummy (tests/dummy/dummy_libretro.c) through the
# extension: the same session paths a real core exercises, minus real
# emulation. The dummy requests frame duping and a system-directory BIOS
# fixture lookup, and the assertions below cover those paths plus the save-RAM
# sidecar and save states.

func _initialize() -> void:
	call_deferred("_run_test")


func _run_test() -> void:
	var failures: Array[String] = []
	var arch := Engine.get_architecture_name()
	var core_path := "res://build/libretro/%s/dummy_libretro.so" % arch
	var rom_path := "res://roms/sample.dmy"
	# The next disc is a real file under res://: the core gets its content in
	# memory and the frontend resolves the path, so a made-up path would fail.
	var disc_path := "res://build/discs/disc-two.bin"
	var disc_error := DummyHelpers.write_disc_image(disc_path)
	if not disc_error.is_empty():
		push_error("dummy: " + disc_error)
		quit(1)
		return
	var disc_filesystem_path := ProjectSettings.globalize_path(disc_path)

	var session := LibretroSession.new()
	session.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	# The ordering assertions below read the frontend's answers, so the trace
	# is on for this session's whole lifetime.
	session.set_environment_trace(true)
	if not session.load_core(ProjectSettings.globalize_path(core_path)):
		push_error("dummy: failed to load: %s" % session.get_last_error())
		quit(1)
		return
	if session.get_core_name() != "Dummy":
		push_error("dummy: expected core name Dummy, got %s" % session.get_core_name())
		quit(1)
		return
	var extensions: String = session.get_core_extensions()
	if not extensions.split("|").has("dmy"):
		push_error("dummy: expected dmy in core extensions, got %s" % extensions)
		quit(1)
		return

	if not session.load_game(ProjectSettings.globalize_path(rom_path)):
		push_error("dummy: failed to load ROM: %s" % session.get_last_error())
		session.stop()
		quit(1)
		return

	# A core may ask for hardware rendering before handing over its Vulkan
	# negotiation interface (mupen64plus_next does). The frontend has to
	# accept that order; refusing it made every Vulkan core look unsupported.
	var hw_render_accepted := false
	for line in session.get_core_log_lines():
		if line.begins_with("hw render first: request=1"):
			hw_render_accepted = true
			break
	if not hw_render_accepted:
		failures.append("dummy: the frontend must accept SET_HW_RENDER asked before the negotiation interface")

	# The Vulkan device must be built after retro_load_game returned. The dummy
	# logs when its load returns, when the device factory is called and when
	# context_reset runs, so their order pins the frontend's decision: a core
	# that probes its own backend during the load (dolphin creates a temporary
	# instance and unloads its Vulkan table) would otherwise reach
	# context_reset with null entry points.
	var lines: PackedStringArray = session.get_core_log_lines()
	var load_index := _line_index(lines, "dummy: load returning")
	var create_index := _line_index(lines, "dummy: create_device")
	var reset_index := _line_index(lines, "dummy: context reset")
	if load_index < 0 or reset_index < 0:
		failures.append("dummy hw render: missing ordering markers (load=%d reset=%d)" % [load_index, reset_index])
	else:
		if not (load_index < reset_index):
			failures.append("dummy hw render: context_reset ran before retro_load_game returned (load=%d reset=%d)" % [load_index, reset_index])
		# The device factory only runs where the host has a Vulkan driver, so
		# its ordering and surface are asserted when it ran.
		if create_index >= 0:
			if not (load_index < create_index and create_index < reset_index):
				failures.append("dummy hw render: expected load < device < reset, got load=%d device=%d reset=%d" % [load_index, create_index, reset_index])
			if lines[create_index].find("during_load=0") < 0:
				failures.append("dummy hw render: the device factory ran inside retro_load_game: %s" % lines[create_index])
			# The surface itself needs VK_EXT_headless_surface, which the
			# harness host may not expose: the Frame log is where its
			# presence is checked ("device ready with a headless surface").
	var trace: PackedStringArray = session.get_environment_trace_lines()
	if _line_with_ending(trace, "SET_HW_RENDER ", " -> true") < 0:
		failures.append("dummy hw render: SET_HW_RENDER was not traced as accepted")
	if _line_with_ending(trace, "SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE ", " -> true") < 0:
		failures.append("dummy hw render: the negotiation interface was not traced as accepted")

	# Libretro's default port device is a standard gamepad, and a core such as
	# dolphin leaves the port disconnected until the frontend announces it.
	for port in range(4):
		if _line_index(lines, "dummy: port %d device 1" % port) < 0:
			failures.append("dummy input: the frontend did not set the default gamepad on port %d" % port)

	# A core can call the frontend from a thread it created (dolphin pushes
	# its audio and its log there). The thread-local session is unset on that
	# thread, so the frontend has to attribute the call to the session whose
	# core made it, or the audio and the log are dropped.
	var audio_thread_path := ProjectSettings.globalize_path("res://build/audio_thread.dmy")
	var audio_thread_file := FileAccess.open(audio_thread_path, FileAccess.WRITE)
	if audio_thread_file == null:
		failures.append("dummy audio thread: could not create the ROM")
	else:
		audio_thread_file.store_string("audio-thread rom")
		audio_thread_file.close()
		var worker_session := LibretroSession.new()
		worker_session.set_save_directory(ProjectSettings.globalize_path("res://build/audio_thread_saves"))
		if not worker_session.load_core(ProjectSettings.globalize_path(core_path)):
			failures.append("dummy audio thread: failed to load: %s" % worker_session.get_last_error())
		elif not worker_session.load_game(audio_thread_path):
			failures.append("dummy audio thread: failed to load ROM: %s" % worker_session.get_last_error())
		else:
			for _worker_frame in range(10):
				worker_session.run_frame()
			# The worker pushes from its own thread every 10 ms; each run_frame
			# clears the buffer, so let it fill after the last one.
			OS.delay_msec(50)
			var worker_audio: PackedVector2Array = worker_session.get_audio_buffer()
			if worker_audio.is_empty():
				failures.append("dummy audio thread: no audio reached the frontend from the core's thread")
			var worker_log_seen := false
			for line in worker_session.get_core_log_lines():
				if line.begins_with("dummy: audio from worker thread"):
					worker_log_seen = true
					break
			if not worker_log_seen:
				failures.append("dummy audio thread: the core's thread log was dropped")
		worker_session.stop()

	var start_time := Time.get_ticks_usec()
	var video_frames := 0
	var audio_frames := 0
	var rumble_states: Array[Vector2] = []
	for frame_index in range(120):
		session.run_frame()
		if session.get_video_frames_received() == frame_index + 1:
			video_frames = frame_index + 1
		audio_frames += session.get_audio_buffer().size()
		if rumble_states.size() < 2:
			rumble_states.append(session.get_rumble(0))
	var elapsed_ms := float(Time.get_ticks_usec() - start_time) / 1000.0
	print("dummy: %s %s, sample game 120 frames: video=%d audio=%d in %.0f ms" % [
		session.get_core_name(), session.get_core_version(),
		video_frames, audio_frames, elapsed_ms])
	if video_frames < 120 and audio_frames < 120:
		failures.append("dummy: expected 120 frames from the sample game, got %d video, %d audio" % [video_frames, audio_frames])
	# Rumble: the dummy takes the interface and alternates the two motors once
	# per run, so the pair must swap between frames with exactly one motor at
	# full strength. get_rumble() is (strong, weak).
	if not session.has_rumble_interface():
		failures.append("dummy rumble: the core did not take the rumble interface")
	elif rumble_states.size() == 2:
		var first_rumble: Vector2 = rumble_states[0]
		var second_rumble: Vector2 = rumble_states[1]
		if first_rumble != Vector2(1.0, 0.0) and first_rumble != Vector2(0.0, 1.0):
			failures.append("dummy rumble: expected one motor at full strength, got %s" % first_rumble)
		if second_rumble.x != first_rumble.y or second_rumble.y != first_rumble.x:
			failures.append("dummy rumble: strong and weak did not alternate independently (%s, %s)" % [first_rumble, second_rumble])
	else:
		failures.append("dummy rumble: no rumble states were sampled")
	# A light gun port reads the absolute aim and its buttons through its own
	# device; the dummy, like a real core, polls the gun only on a port the
	# frontend wired it to, so the port is set first. The buttons are the keys
	# set_lightgun() names.
	session.set_controller_port_device(0, RETRO_DEVICE_LIGHTGUN)
	session.set_lightgun(0, Vector2(0.5, -0.25), {
		"trigger": true, "aux_b": true, "aux_c": true, "select": true,
		"dpad_down": true, "dpad_left": true,
	})
	session.run_frame()
	var gun_state := session.create_save_state()
	if gun_state.size() < 29:
		failures.append("dummy lightgun: the state is too short (%d bytes)" % gun_state.size())
	else:
		var gun_x := gun_state.decode_s16(21)
		var gun_y := gun_state.decode_s16(23)
		var gun_flags := gun_state.decode_u32(25)
		# trigger, aux B, aux C, select, dpad down and left.
		var expected_gun_flags := (1 << 1) | (1 << 4) | (1 << 11) | (1 << 6) | (1 << 8) | (1 << 9)
		if gun_x < 16000 or gun_y > -8000 or gun_flags != expected_gun_flags:
			failures.append("dummy lightgun: expected x>16000 y<-8000 flags=%d, got x=%d y=%d flags=%d" % [
				expected_gun_flags, gun_x, gun_y, gun_flags])
		# A port the session does not have must not touch another port's gun,
		# however many buttons it is asked to press.
		session.set_lightgun(4, Vector2(-1.0, -1.0), {"trigger": true, "offscreen": true})
		session.run_frame()
		var unchanged_state := session.create_save_state()
		if unchanged_state.size() >= 29 and unchanged_state.decode_u32(25) != expected_gun_flags:
			failures.append("dummy lightgun: an out-of-range port must not touch another port's gun")
	# An aim at the far corner is still on the screen: the device reserves
	# -0x8000 for out-of-bounds, so the edge arrives as -0x7fff.
	session.set_lightgun(0, Vector2(-1.0, 1.0), {})
	session.run_frame()
	gun_state = session.create_save_state()
	if gun_state.size() >= 29:
		var edge_x := gun_state.decode_s16(21)
		var edge_y := gun_state.decode_s16(23)
		if edge_x != -32767 or edge_y != 32767:
			failures.append("dummy lightgun: the screen edge should arrive as -0x7fff..0x7fff, got x=%d y=%d" % [
				edge_x, edge_y])
	# A NaN aim is not a coordinate: it leaves the device centered instead of
	# reaching the core as an undefined conversion, and an analog axis follows
	# the same rule.
	session.set_analog_axis(0, 0, NAN)
	if session.get_analog_axis(0, 0) != 0.0:
		failures.append("dummy analog: a NaN axis should arrive centered, got %f" % session.get_analog_axis(0, 0))
	session.set_lightgun(0, Vector2(NAN, NAN), {})
	session.run_frame()
	gun_state = session.create_save_state()
	if gun_state.size() >= 29:
		var nan_x := gun_state.decode_s16(21)
		var nan_y := gun_state.decode_s16(23)
		if nan_x != 0 or nan_y != 0:
			failures.append("dummy lightgun: a NaN aim should arrive centered, got x=%d y=%d" % [nan_x, nan_y])
	# An aim off the screen is a flag of its own, and the buttons travel with
	# it: the position becomes the device's out-of-bounds point, which a core
	# reads as -0x8000 in both axes.
	session.set_lightgun(0, Vector2(0.0, 0.0), {"offscreen": true, "reload": true})
	session.run_frame()
	gun_state = session.create_save_state()
	if gun_state.size() < 29:
		failures.append("dummy lightgun: the offscreen state is too short (%d bytes)" % gun_state.size())
	else:
		var offscreen_x := gun_state.decode_s16(21)
		var offscreen_y := gun_state.decode_s16(23)
		var offscreen_flags := gun_state.decode_u32(25)
		# offscreen and reload, no other button.
		var expected_offscreen_flags := 1 | (1 << 2)
		if offscreen_flags != expected_offscreen_flags or offscreen_x != -32768 or offscreen_y != -32768:
			failures.append("dummy lightgun: expected flags=%d and -0x8000 aim for an offscreen shot, got flags=%d x=%d y=%d" % [
				expected_offscreen_flags, offscreen_flags, offscreen_x, offscreen_y])

	# The core's disc tray: this dummy is a two-disc set that installs the
	# extended interface, since the frontend answers the version query.
	var env_lines: PackedStringArray = session.get_environment_trace_lines()
	if _line_index(env_lines, "SET_DISK_CONTROL_EXT_INTERFACE") < 0:
		failures.append("dummy disk: the frontend should let the core install the extended interface")
	if not session.has_disk_control():
		failures.append("dummy disk: the session should report the core's disk control")
	if session.get_disk_count() != 2:
		failures.append("dummy disk: expected a two-disc set, got %d" % session.get_disk_count())
	if session.get_disk_index() != 0 or session.is_disk_ejected():
		failures.append("dummy disk: expected a closed tray holding disc 0, got index=%d ejected=%s" % [
			session.get_disk_index(), session.is_disk_ejected()])
	# The tray in one call, the shape the client also answers with.
	var session_tray: Dictionary = session.get_disk_info()
	if int(session_tray.get("count", 0)) != 2 or int(session_tray.get("index", -1)) != 0 \
			or bool(session_tray.get("ejected", true)):
		failures.append("dummy disk: get_disk_info should report the tray, got %s" % str(session_tray))
	# The interface only inserts into an open tray, so a closed one is refused.
	if session.set_disk_index(1):
		failures.append("dummy disk: the core must refuse an index while the tray is closed")
	# The physical sequence moves the slot itself, not just the image behind it.
	if not session.set_disk_ejected(true):
		failures.append("dummy disk: the core should open its tray")
	elif not session.set_disk_index(1):
		failures.append("dummy disk: the core should accept disc 1 while open")
	elif session.get_disk_index() != 1:
		failures.append("dummy disk: expected disc 1 while open, got %d" % session.get_disk_index())
	# An index at or past the image count is how the interface removes the
	# disk: the drive reports no current image until one is put back.
	elif not session.set_disk_index(session.get_disk_count()):
		failures.append("dummy disk: the core should accept an empty tray index")
	elif session.get_disk_index() < session.get_disk_count():
		failures.append("dummy disk: an empty tray should report no image, got %d of %d" % [
			session.get_disk_index(), session.get_disk_count()])
	elif not session.set_disk_index(1):
		failures.append("dummy disk: the core should put disc 1 back into the open tray")
	elif not session.set_disk_ejected(false):
		failures.append("dummy disk: the core should close its tray")
	elif session.is_disk_ejected() or session.get_disk_index() != 1:
		failures.append("dummy disk: expected disc 1 with the tray closed, got index=%d ejected=%s" % [
			session.get_disk_index(), session.is_disk_ejected()])
	# replace_disk() does the whole sequence on the current image: it opens the
	# tray, replaces the image and closes it again.
	if not session.replace_disk(disc_path):
		failures.append("dummy disk: the core should accept a new image")
	elif session.is_disk_ejected():
		failures.append("dummy disk: replace_disk should leave the tray closed")
	if session.replace_disk(""):
		failures.append("dummy disk: an empty path must be refused")
	var disk_state := session.create_save_state()
	if disk_state.size() < 48:
		failures.append("dummy disk: the state is too short (%d bytes)" % disk_state.size())
	else:
		var disk_flags := disk_state.decode_u32(29)
		var disk_hash := disk_state.decode_u32(33)
		var disk_index := disk_state.decode_u32(42)
		# Saw eject(true) and a replace, and closed after it: the tray is shut.
		var expected_disk_flags := (1 << 1) | (1 << 2) | (1 << 3)
		if disk_flags != expected_disk_flags or disk_hash == 0:
			failures.append("dummy disk: expected flags=%d and a path hash, got flags=%d hash=%d" % [
				expected_disk_flags, disk_flags, disk_hash])
		if disk_hash != DummyHelpers.fnv1a(disc_filesystem_path):
			failures.append("dummy disk: the core read a different path than the one given")
		if disk_index != 1 or disk_state[46] != 0:
			failures.append("dummy disk: expected disc 1 with the tray shut, got index=%d ejected=%d" % [
				disk_index, disk_state[46]])
		if disk_state[41] != 1:
			failures.append("dummy disk: the core should have installed the extended interface")

	# A swap from an empty tray still inserts the image: the frontend replaces
	# the first slot instead of the index the core reports as "no image".
	if not session.set_disk_ejected(true) or not session.set_disk_index(session.get_disk_count()):
		failures.append("dummy disk: the core should report an empty tray")
	elif not session.replace_disk(disc_path):
		failures.append("dummy disk: a swap from an empty tray should insert the image")
	elif session.get_disk_index() >= session.get_disk_count():
		failures.append("dummy disk: an inserted image should hold a valid slot, got %d of %d" % [
			session.get_disk_index(), session.get_disk_count()])

	# A core pinned to the older interface finds the same tray: the frontend
	# answers both, so both branches are covered.
	OS.set_environment("DUMMY_DISK_INTERFACE", "plain")
	var plain_session := LibretroSession.new()
	plain_session.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	plain_session.set_environment_trace(true)
	if not plain_session.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy disk plain: failed to load: %s" % plain_session.get_last_error())
	elif not plain_session.load_game(ProjectSettings.globalize_path(rom_path)):
		failures.append("dummy disk plain: failed to load the ROM: %s" % plain_session.get_last_error())
	else:
		var plain_lines: PackedStringArray = plain_session.get_environment_trace_lines()
		if _line_index(plain_lines, "SET_DISK_CONTROL_INTERFACE") < 0:
			failures.append("dummy disk plain: the core never installed the classic interface")
		if _line_index(plain_lines, "SET_DISK_CONTROL_EXT_INTERFACE") >= 0:
			failures.append("dummy disk plain: the core installed the extended interface anyway")
		if not plain_session.replace_disk(disc_path):
			failures.append("dummy disk plain: the frontend should swap the disc image")
		else:
			var plain_state := plain_session.create_save_state()
			if plain_state.size() < 48:
				failures.append("dummy disk plain: the state is too short (%d bytes)" % plain_state.size())
			elif plain_state.decode_u32(33) != DummyHelpers.fnv1a(disc_filesystem_path):
				failures.append("dummy disk plain: the core read a different path than the one given")
			elif plain_state[41] != 0:
				failures.append("dummy disk plain: the core installed the extended interface anyway")
	plain_session.stop()
	OS.unset_environment("DUMMY_DISK_INTERFACE")

	# A tray asked for before a game is loaded has nothing to open.
	var unloaded := LibretroSession.new()
	unloaded.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	if not unloaded.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy disk: the tray-less session should still load: %s" % unloaded.get_last_error())
	else:
		if unloaded.set_disk_ejected(true) or unloaded.replace_disk(disc_path):
			failures.append("dummy disk: a tray command before load_game must fail")
		if not unloaded.has_disk_control():
			failures.append("dummy disk: the core installs its interface in retro_init, before load_game")
		# Reporting the interface and calling it are different things: it is
		# registered, so the tray is known, but its callbacks only run with a game
		# loaded and the tray reads as empty until then.
		var unloaded_tray: Dictionary = unloaded.get_disk_info()
		if unloaded_tray.is_empty() or int(unloaded_tray.get("count", 0)) != 0 \
				or int(unloaded_tray.get("index", 0)) != -1:
			failures.append("dummy disk: the tray should read as empty before load_game, got %s" % str(unloaded_tray))
	unloaded.stop()

	# A tray the core refuses to open stops the swap instead of touching the
	# core: the dummy refuses the first ejection in this mode.
	OS.set_environment("DUMMY_DISK_INTERFACE", "refuse-eject")
	var refused := LibretroSession.new()
	refused.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	if not refused.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy disk refused: failed to load: %s" % refused.get_last_error())
	elif not refused.load_game(ProjectSettings.globalize_path(rom_path)):
		failures.append("dummy disk refused: failed to load the ROM: %s" % refused.get_last_error())
	else:
		if refused.replace_disk(disc_path):
			failures.append("dummy disk refused: a refused ejection must fail the swap")
		elif refused.get_last_error().is_empty():
			failures.append("dummy disk refused: the refusal should explain itself")
		if refused.is_disk_ejected():
			failures.append("dummy disk refused: the tray should have stayed closed")
		if not refused.set_disk_ejected(true):
			failures.append("dummy disk refused: only the first ejection is refused")
		refused.set_disk_ejected(false)
	refused.stop()
	OS.unset_environment("DUMMY_DISK_INTERFACE")

	# A core that asks for the content in memory (no need_fullpath) receives it
	# on a disc swap too, since the interface takes the same game info as
	# retro_load_game.
	OS.set_environment("DUMMY_NEED_FULLPATH", "0")
	var memory_core := LibretroSession.new()
	memory_core.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	if not memory_core.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy disk in memory: failed to load: %s" % memory_core.get_last_error())
	elif not memory_core.load_game(ProjectSettings.globalize_path(rom_path)):
		failures.append("dummy disk in memory: failed to load the ROM: %s" % memory_core.get_last_error())
	else:
		# An empty file is not a disc image: this core has its content read by the
		# frontend, so the swap is refused here and the reason is reported.
		var empty_disc := "res://build/discs/empty.bin"
		var empty_error := DummyHelpers.write_disc_image(empty_disc, "")
		if not empty_error.is_empty():
			failures.append("dummy disk in memory: " + empty_error)
		elif memory_core.replace_disk(empty_disc):
			failures.append("dummy disk in memory: an empty image must be refused")
		elif not memory_core.get_last_error().contains("empty"):
			failures.append("dummy disk in memory: the refusal should name the empty image, got: %s" % memory_core.get_last_error())
		elif bool(memory_core.get_disk_info().get("ejected", true)):
			failures.append("dummy disk in memory: a refused image must leave the tray closed")
		elif not memory_core.replace_disk(disc_path):
			failures.append("dummy disk in memory: the swap should carry the image content")
		else:
			var memory_state := memory_core.create_save_state()
			if memory_state.size() < 48 or memory_state.decode_u32(33) != DummyHelpers.fnv1a(disc_filesystem_path):
				failures.append("dummy disk in memory: the core read a different image than the one given")
	memory_core.stop()
	OS.unset_environment("DUMMY_NEED_FULLPATH")

	# A core that installs no disk-control interface reports no tray at all,
	# and every tray command is refused instead of pretending to work.
	OS.set_environment("DUMMY_DISK_INTERFACE", "none")
	var trayless := LibretroSession.new()
	trayless.set_save_directory(ProjectSettings.globalize_path("res://build/dummy_saves"))
	if not trayless.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy disk none: failed to load: %s" % trayless.get_last_error())
	elif not trayless.load_game(ProjectSettings.globalize_path(rom_path)):
		failures.append("dummy disk none: failed to load the ROM: %s" % trayless.get_last_error())
	else:
		if trayless.has_disk_control() or trayless.get_disk_count() != 0 or trayless.get_disk_index() != -1:
			failures.append("dummy disk none: a core without disk control must report no tray")
		if trayless.set_disk_ejected(true) or trayless.set_disk_index(0) \
				or trayless.replace_disk(disc_path):
			failures.append("dummy disk none: every tray command must fail without disk control")
	trayless.stop()
	OS.unset_environment("DUMMY_DISK_INTERFACE")

	# Save states: the dummy's state is its counters and its first video
	# byte carries them, so a restored state must reproduce the frame
	# seen thirty runs after the capture.
	var state_size := session.get_save_state_size()
	var state := session.create_save_state()
	if state_size <= 0 or state.size() != state_size:
		failures.append("dummy states: size query and capture disagree (%d vs %d)" % [state_size, state.size()])
	if state_size > 0 and not state.is_empty():
		var first_byte: int = session.get_video_frame()[2]
		for _state_frame in range(30):
			session.run_frame()
		var advanced_byte: int = session.get_video_frame()[2]
		if advanced_byte == first_byte:
			failures.append("dummy states: the frame counter did not advance")
		if not session.restore_save_state(state):
			failures.append("dummy states: restore rejected the state: %s" % session.get_last_error())
		else:
			for _state_frame in range(30):
				session.run_frame()
			if session.get_video_frame()[2] != advanced_byte:
				failures.append("dummy states: the restored state did not reproduce the advanced frame")
		var quirks_seen := false
		for line in session.get_core_log_lines():
			if line == "serialization quirks acknowledged":
				quirks_seen = true
				break
		if not quirks_seen:
			failures.append("dummy states: no serialization quirks acknowledgement in the core log")

	# A core without a loaded game cannot serialize.
	var stateless := LibretroSession.new()
	stateless.set_save_directory(ProjectSettings.globalize_path("res://build/stateless_saves"))
	if stateless.load_core(ProjectSettings.globalize_path(core_path)):
		if not stateless.create_save_state().is_empty():
			failures.append("dummy states: create without a game must fail")
		if stateless.restore_save_state(state):
			failures.append("dummy states: restore without a game must fail")
	else:
		failures.append("dummy states: failed to load: %s" % stateless.get_last_error())
	stateless.stop()
	# The dummy keeps a counter at the start of its SAVE_RAM, so the
	# sidecar must carry written data after the run; the path is read
	# before stop, which clears it.
	var save_path := session.get_save_ram_path()
	session.stop()
	var save_file := FileAccess.open(save_path, FileAccess.READ)
	if save_file == null:
		failures.append("dummy: no save file at %s" % save_path)
	else:
		var save_data := save_file.get_buffer(save_file.get_length())
		save_file.close()
		var wrote_data := false
		for save_byte in save_data:
			if save_byte != 0:
				wrote_data = true
				break
		if not wrote_data:
			failures.append("dummy: save file has no written data")

	# BIOS lookup: the dummy must find the fixture in the session's system
	# directory and report it through its log interface.
	var bios_session := LibretroSession.new()
	var bios_dir := ProjectSettings.globalize_path("res://bios")
	DirAccess.make_dir_recursive_absolute(bios_dir)
	if not _write_bios_fixture(bios_dir.path_join("sample.bios")):
		failures.append("dummy bios: could not write the BIOS fixture")
	bios_session.set_system_directory(bios_dir)
	if not bios_session.load_core(ProjectSettings.globalize_path(core_path)):
		failures.append("dummy bios: failed to load: %s" % bios_session.get_last_error())
	else:
		if not bios_session.load_game(ProjectSettings.globalize_path(rom_path)):
			failures.append("dummy bios: failed to load ROM: %s" % bios_session.get_last_error())
		else:
			for _bios_frame in range(120):
				bios_session.run_frame()
			if bios_session.get_video_frames_received() != 120:
				failures.append("dummy bios: expected 120 video frames, got %d" % [bios_session.get_video_frames_received()])
			var bios_found := false
			for line in bios_session.get_core_log_lines():
				if line.begins_with("found BIOS fixture in system directory"):
					bios_found = true
					break
			if not bios_found:
				failures.append("dummy bios: no BIOS fixture found in the system directory")
		bios_session.stop()

	# Large ROMs: the dummy declares need_fullpath, so it gets the path only
	# and a 67 MiB ROM must still reach it; the 64 MiB content cap applies to
	# cores that do not declare it and never becomes a load error by itself.
	var big_path := ProjectSettings.globalize_path("res://build/big_sparse.img")
	var big_file := FileAccess.open(big_path, FileAccess.WRITE)
	if big_file == null:
		failures.append("dummy large: could not create the large ROM file")
	else:
		big_file.seek(67 * 1024 * 1024 - 1)
		big_file.store_8(0)
		big_file.close()
		var big_session := LibretroSession.new()
		big_session.set_save_directory(ProjectSettings.globalize_path("res://build/core_load_saves"))
		if not big_session.load_core(ProjectSettings.globalize_path(core_path)):
			failures.append("dummy large: failed to load: %s" % big_session.get_last_error())
		elif not big_session.load_game(big_path):
			failures.append("dummy large: the path-only load failed: %s" % big_session.get_last_error())
		big_session.stop()

	if failures.is_empty():
		print("Dummy core loaded and ran its sample game through the extension.")
		quit(0)
	else:
		for failure in failures:
			push_error(failure)
		quit(1)


# Index of the first line that starts with prefix, or -1.
func _line_index(lines: PackedStringArray, prefix: String) -> int:
	for index in range(lines.size()):
		if lines[index].begins_with(prefix):
			return index
	return -1


# Index of the first line that starts with prefix and ends with suffix, or -1.
func _line_with_ending(lines: PackedStringArray, prefix: String, suffix: String) -> int:
	for index in range(lines.size()):
		if lines[index].begins_with(prefix) and lines[index].ends_with(suffix):
			return index
	return -1


# The fixture is a test stand-in for a BIOS file: the dummy only stats it.
func _write_bios_fixture(path: String) -> bool:
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return false
	file.store_8(0x00)
	file.store_8(0x08)
	file.store_8(0x3C)
	file.store_8(0x3F)
	file.close()
	return true
