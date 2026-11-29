@tool
extends EditorPlugin

## Copies the native core host beside the exported executable and keeps it
## out of the PCK. The addon ships one host per Linux architecture; an
## exported game runs the host from its own folder.

var _exporter: HostExporter


func _enter_tree() -> void:
	_exporter = HostExporter.new()
	add_export_plugin(_exporter)


func _exit_tree() -> void:
	if _exporter != null:
		remove_export_plugin(_exporter)
		_exporter = null


class HostExporter extends EditorExportPlugin:
	func _get_name() -> String:
		return "godot_libretro core host"

	func _export_begin(features: PackedStringArray, _is_debug: bool, path: String, _flags: int) -> void:
		if not features.has("linux"):
			return
		var arch := "arm64" if features.has("arm64") or features.has("aarch64") else "x86_64"
		var source := "res://addons/godot_libretro/.bin/linux/%s/godot_libretro" % arch
		if not FileAccess.file_exists(source):
			push_warning("godot_libretro: no core host for %s; the game will use the in-process session." % arch)
			return
		var target := path.get_base_dir().path_join("godot_libretro")
		var error := DirAccess.copy_absolute(ProjectSettings.globalize_path(source), target)
		if error != OK:
			push_error("godot_libretro: could not copy the core host to %s (%s)." % [target, error_string(error)])
			return
		OS.execute("chmod", ["755", target])

	func _export_file(path: String, _type: String, _features: PackedStringArray) -> void:
		if path.ends_with("/godot_libretro"):
			skip()
