extends RefCounted

## Helpers the suites share for the test dummy: the fixture the disc swap
## needs and the hash the dummy keeps of the path it was handed. Loaded with
## preload, because the harness never runs an editor pass, so a class_name
## would not be registered.


# A small file standing in for the next disc image, or why it could not be
# written. The dummy accepts any content, like it does for the ROM.
static func write_disc_image(path: String, content: String = "dummy disc two") -> String:
	var directory := DirAccess.make_dir_recursive_absolute(path.get_base_dir())
	if directory != OK and not DirAccess.dir_exists_absolute(path.get_base_dir()):
		return "could not create %s for the disc fixture (%d)" % [path.get_base_dir(), directory]
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return "could not write the disc fixture %s" % path
	file.store_string(content)
	file.close()
	return ""


# The hash the dummy keeps of the path it was handed (FNV-1a over the UTF-8
# bytes), so a suite compares the path itself and not just "some path".
static func fnv1a(text: String) -> int:
	var hash := 2166136261
	for byte in text.to_utf8_buffer():
		hash = (hash ^ byte) & 0xFFFFFFFF
		hash = (hash * 16777619) & 0xFFFFFFFF
	return hash
