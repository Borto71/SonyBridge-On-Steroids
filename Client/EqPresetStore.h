#pragma once

#include <array>
#include <string>
#include <vector>

// A user's equalizer setting, kept on this computer (the headset itself only stores one Manual curve).
// Values use the app's standard 5-band layout: clear bass and bands in [-10, 10].
struct EqPreset
{
	std::string name;
	int clearBass = 0;
	std::array<int, 5> bands = { 0, 0, 0, 0, 0 };
	int ultMode = -1;   // 0 = off, 1 = ULT 1, 2 = ULT 2; -1 = leave the headset's ULT as it is
};

// Local preset storage plus import/export. The file format is plain text so presets can be read, edited and
// shared by hand:
//
//   # SonyBridge equalizer presets
//   [Bass Head]
//   clear_bass = 7
//   bands = 0 2 0 -1 3
//   ult = 1
//
// Imported files are untrusted: every value is range-checked, unknown keys are ignored, and a malformed
// preset is skipped (and reported) rather than failing the whole file.
namespace EqPresetStore
{
	constexpr size_t MAX_NAME_LENGTH = 40;
	constexpr size_t MAX_PRESETS = 100;
	constexpr size_t MAX_FILE_BYTES = 256 * 1024;

	// $XDG_CONFIG_HOME/sonybridge/eq-presets.ini (or ~/.config/..., %APPDATA%\SonyBridge\... on Windows).
	std::string defaultStorePath();
	// ~/sonybridge-eq-presets.ini: a sensible default for Export / Import.
	std::string defaultExportPath();
	// Expands a leading "~/" to the home directory.
	std::string expandUserPath(const std::string& path);

	// Trims, strips characters that would break the file format, and caps the length. Empty if nothing is left.
	std::string sanitizeName(const std::string& name);

	std::string serialize(const std::vector<EqPreset>& presets);
	// Appends the valid presets in `text` to `out`. Returns how many were read; `warnings` lists what was skipped.
	size_t parse(const std::string& text, std::vector<EqPreset>& out, std::vector<std::string>& warnings);

	// load() succeeds with an empty list when the file doesn't exist yet. save() creates missing directories.
	bool load(const std::string& path, std::vector<EqPreset>& out, std::string& error);
	bool save(const std::string& path, const std::vector<EqPreset>& presets, std::string& error);

	// Adds the preset, replacing one with the same name (case-insensitive). False if the store is full.
	bool upsert(std::vector<EqPreset>& presets, const EqPreset& preset);
}
