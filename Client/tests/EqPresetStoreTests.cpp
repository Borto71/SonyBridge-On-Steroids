#include "EqPresetStore.h"

#include <cstdio>
#include <unistd.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
void require(bool condition, const char* message)
{
	if (!condition) throw std::runtime_error(message);
}
}

int main()
{
	// Round trip.
	std::vector<EqPreset> presets;
	EqPreset bass{ "Bass Head", 7, { 0, 2, 0, -1, 3 }, 1 };
	EqPreset flat{ "Flat", 0, { 0, 0, 0, 0, 0 }, -1 };
	require(EqPresetStore::upsert(presets, bass) && EqPresetStore::upsert(presets, flat), "upsert failed");
	std::vector<EqPreset> back;
	std::vector<std::string> warnings;
	require(EqPresetStore::parse(EqPresetStore::serialize(presets), back, warnings) == 2 && warnings.empty(), "round trip lost presets");
	require(back[0].name == "Bass Head" && back[0].clearBass == 7 && back[0].bands[1] == 2 && back[0].bands[3] == -1
		&& back[0].ultMode == 1 && back[1].ultMode == -1, "round trip changed values");

	// Same name (any case) replaces instead of duplicating.
	EqPreset bass2 = bass; bass2.name = "bass head"; bass2.clearBass = -3;
	EqPresetStore::upsert(presets, bass2);
	require(presets.size() == 2 && presets[0].clearBass == -3, "upsert must replace a preset with the same name");

	// Untrusted input: out-of-range or malformed values skip that preset only; unknown keys are ignored.
	const std::string hostile =
		"[Good]\nclear_bass = -10\nbands = 10 -10 0 5 -5\nult = 2\nfuture_key = whatever\n"
		"[TooLoud]\nclear_bass = 11\nbands = 0 0 0 0 0\n"
		"[FewBands]\nbands = 1 2 3\n"
		"[Garbage]\nbands = 1 2 3 4 5x\n"
		"[]\nbands = 0 0 0 0 0\n"
		"[Unclosed\nbands = 0 0 0 0 0\n"
		"[BadUlt]\nbands = 1 1 1 1 1\nult = 7\n"
		"stray line without a section\n";
	std::vector<EqPreset> parsed;
	warnings.clear();
	EqPresetStore::parse(hostile, parsed, warnings);
	require(parsed.size() == 2 && parsed[0].name == "Good" && parsed[0].bands[0] == 10 && parsed[0].ultMode == 2,
		"valid presets must survive next to broken ones");
	require(parsed[1].name == "BadUlt" && parsed[1].ultMode == -1, "a bad ult value must fall back to 'don't change'");
	require(warnings.size() >= 5, "skipped presets must be reported");

	// Names can't break the file format.
	require(EqPresetStore::sanitizeName("  My]\n[Preset  ") == "MyPreset", "brackets/newlines must be stripped from names");
	require(EqPresetStore::sanitizeName(std::string(200, 'a')).size() == EqPresetStore::MAX_NAME_LENGTH, "names must be capped");
	require(EqPresetStore::sanitizeName("\x01\x02  ").empty(), "a name of only control characters must be empty");

	// The store is capped.
	std::vector<EqPreset> many;
	for (size_t i = 0; i < EqPresetStore::MAX_PRESETS; i++) EqPresetStore::upsert(many, { "p" + std::to_string(i), 0, {}, -1 });
	require(!EqPresetStore::upsert(many, { "one more", 0, {}, -1 }), "the store must refuse presets past the limit");

	// Save / load through the filesystem, creating the directory.
	auto dir = std::filesystem::temp_directory_path() / ("sonybridge-eq-test-" + std::to_string(::getpid()));
	auto file = (dir / "nested" / "eq-presets.ini").string();
	std::string error;
	require(EqPresetStore::save(file, presets, error), error.c_str());
	std::vector<EqPreset> loaded;
	require(EqPresetStore::load(file, loaded, error) && loaded.size() == 2 && loaded[0].clearBass == -3, "save/load round trip failed");
	std::vector<EqPreset> none;
	require(EqPresetStore::load((dir / "missing.ini").string(), none, error) && none.empty(), "a missing store must load as empty");
	std::filesystem::remove_all(dir);

	std::cout << "EQ preset store tests passed\n";
	return 0;
}
