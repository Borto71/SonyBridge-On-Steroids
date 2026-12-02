#include "EqPresetStore.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace
{
	std::string trim(const std::string& s)
	{
		size_t b = 0, e = s.size();
		while (b < e && std::isspace((unsigned char)s[b])) b++;
		while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
		return s.substr(b, e - b);
	}

	std::string lower(std::string s)
	{
		for (auto& c : s) c = (char)std::tolower((unsigned char)c);
		return s;
	}

	std::string homeDir()
	{
#if defined(_WIN32)
		const char* home = std::getenv("USERPROFILE");
#else
		const char* home = std::getenv("HOME");
#endif
		return home && *home ? std::string(home) : std::string(".");
	}

	// Parses a whole token as an int in [lo, hi]. Rejects trailing garbage like "7x".
	bool parseInt(const std::string& token, int lo, int hi, int& out)
	{
		if (token.empty() || token.size() > 4) return false;
		size_t i = (token[0] == '-' || token[0] == '+') ? 1 : 0;
		if (i == token.size()) return false;
		for (size_t j = i; j < token.size(); j++)
			if (!std::isdigit((unsigned char)token[j])) return false;
		int v = std::atoi(token.c_str());
		if (v < lo || v > hi) return false;
		out = v;
		return true;
	}
}

namespace EqPresetStore
{
	std::string defaultStorePath()
	{
#if defined(_WIN32)
		const char* appData = std::getenv("APPDATA");
		std::string base = appData && *appData ? std::string(appData) : homeDir();
		return base + "\\SonyBridge\\eq-presets.ini";
#else
		const char* xdg = std::getenv("XDG_CONFIG_HOME");
		std::string base = xdg && *xdg ? std::string(xdg) : homeDir() + "/.config";
		return base + "/sonybridge/eq-presets.ini";
#endif
	}

	std::string defaultExportPath()
	{
#if defined(_WIN32)
		return homeDir() + "\\sonybridge-eq-presets.ini";
#else
		return "~/sonybridge-eq-presets.ini";
#endif
	}

	std::string expandUserPath(const std::string& path)
	{
		std::string p = trim(path);
		if (p == "~") return homeDir();
		if (p.size() >= 2 && p[0] == '~' && (p[1] == '/' || p[1] == '\\')) return homeDir() + p.substr(1);
		return p;
	}

	std::string sanitizeName(const std::string& name)
	{
		std::string out;
		for (char c : name)
		{
			auto u = (unsigned char)c;
			// Brackets and line breaks would end the [section] header; drop control characters too.
			if (c == '[' || c == ']' || u < 0x20 || u == 0x7f) continue;
			out.push_back(c);
		}
		out = trim(out);
		if (out.size() > MAX_NAME_LENGTH)
		{
			out.resize(MAX_NAME_LENGTH);
			// Don't leave half of a UTF-8 sequence at the end.
			while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80) out.pop_back();
			if (!out.empty() && ((unsigned char)out.back() & 0x80)) out.pop_back();
			out = trim(out);
		}
		return out;
	}

	std::string serialize(const std::vector<EqPreset>& presets)
	{
		std::ostringstream os;
		os << "# SonyBridge equalizer presets\n";
		os << "# clear_bass and bands (400 Hz, 1 kHz, 2.5 kHz, 6.3 kHz, 16 kHz) range from -10 to 10.\n";
		os << "# ult: 0 = off, 1 = ULT 1, 2 = ULT 2 (only used on headsets with a ULT button); -1 = don't change.\n";
		for (const auto& p : presets)
		{
			std::string name = sanitizeName(p.name);
			if (name.empty()) continue;
			os << "\n[" << name << "]\n";
			os << "clear_bass = " << std::clamp(p.clearBass, -10, 10) << "\n";
			os << "bands =";
			for (int b : p.bands) os << " " << std::clamp(b, -10, 10);
			os << "\n";
			os << "ult = " << (p.ultMode >= 0 && p.ultMode <= 2 ? p.ultMode : -1) << "\n";
		}
		return os.str();
	}

	size_t parse(const std::string& text, std::vector<EqPreset>& out, std::vector<std::string>& warnings)
	{
		std::istringstream is(text);
		std::string line;
		size_t lineNo = 0, added = 0;
		bool inPreset = false, valid = false;
		EqPreset cur;

		auto finish = [&]() {
			if (inPreset && valid)
			{
				if (upsert(out, cur)) added++;
				else warnings.push_back("Preset limit reached; skipped \"" + cur.name + "\"");
			}
			inPreset = false;
		};

		while (std::getline(is, line))
		{
			lineNo++;
			std::string t = trim(line);
			if (t.empty() || t[0] == '#' || t[0] == ';') continue;

			if (t.front() == '[')
			{
				finish();
				inPreset = true;
				valid = true;
				cur = EqPreset{};
				if (t.back() != ']')
				{
					warnings.push_back("Line " + std::to_string(lineNo) + ": malformed preset header");
					valid = false;
					continue;
				}
				cur.name = sanitizeName(t.substr(1, t.size() - 2));
				if (cur.name.empty())
				{
					warnings.push_back("Line " + std::to_string(lineNo) + ": preset without a name");
					valid = false;
				}
				continue;
			}

			if (!inPreset || !valid) continue;
			auto eq = t.find('=');
			if (eq == std::string::npos)
			{
				warnings.push_back("Line " + std::to_string(lineNo) + ": expected key = value");
				continue;
			}
			std::string key = lower(trim(t.substr(0, eq)));
			std::string value = trim(t.substr(eq + 1));

			if (key == "clear_bass")
			{
				if (!parseInt(value, -10, 10, cur.clearBass))
				{
					warnings.push_back("\"" + cur.name + "\": clear_bass must be -10..10; preset skipped");
					valid = false;
				}
			}
			else if (key == "bands")
			{
				std::istringstream vs(value);
				std::string token;
				int i = 0;
				bool ok = true;
				while (vs >> token)
				{
					if (i >= 5 || !parseInt(token, -10, 10, cur.bands[i])) { ok = false; break; }
					i++;
				}
				if (!ok || i != 5)
				{
					warnings.push_back("\"" + cur.name + "\": bands must be five values in -10..10; preset skipped");
					valid = false;
				}
			}
			else if (key == "ult")
			{
				if (!parseInt(value, -1, 2, cur.ultMode))
				{
					warnings.push_back("\"" + cur.name + "\": ult must be -1, 0, 1 or 2; ignored");
					cur.ultMode = -1;
				}
			}
			// Unknown keys are ignored so newer files still load.
		}
		finish();
		return added;
	}

	bool load(const std::string& path, std::vector<EqPreset>& out, std::string& error)
	{
		std::error_code ec;
		const std::filesystem::path p(expandUserPath(path));
		if (!std::filesystem::exists(p, ec)) return true;
		if (!std::filesystem::is_regular_file(p, ec)) { error = "Not a file: " + p.string(); return false; }
		auto size = std::filesystem::file_size(p, ec);
		if (ec || size > MAX_FILE_BYTES) { error = "Preset file is too large or unreadable: " + p.string(); return false; }

		std::ifstream in(p, std::ios::binary);
		if (!in) { error = "Couldn't open " + p.string(); return false; }
		std::ostringstream ss;
		ss << in.rdbuf();
		std::vector<std::string> warnings;
		parse(ss.str(), out, warnings);
		if (!warnings.empty()) error = warnings.front() + (warnings.size() > 1 ? " (+" + std::to_string(warnings.size() - 1) + " more)" : "");
		return true;
	}

	bool save(const std::string& path, const std::vector<EqPreset>& presets, std::string& error)
	{
		std::error_code ec;
		const std::filesystem::path p(expandUserPath(path));
		if (p.has_parent_path())
		{
			std::filesystem::create_directories(p.parent_path(), ec);
			if (ec) { error = "Couldn't create " + p.parent_path().string() + ": " + ec.message(); return false; }
		}
		// Write to a temporary file and rename it over the old one, so a crash can't leave a half-written store.
		const std::filesystem::path tmp = p.string() + ".tmp";
		{
			std::ofstream os(tmp, std::ios::binary | std::ios::trunc);
			if (!os) { error = "Couldn't write " + tmp.string(); return false; }
			os << serialize(presets);
			if (!os) { error = "Couldn't write " + tmp.string(); return false; }
		}
		std::filesystem::rename(tmp, p, ec);
		if (ec)
		{
			std::filesystem::remove(tmp, ec);
			error = "Couldn't save " + p.string();
			return false;
		}
		return true;
	}

	bool upsert(std::vector<EqPreset>& presets, const EqPreset& preset)
	{
		const std::string key = lower(preset.name);
		for (auto& p : presets)
		{
			if (lower(p.name) == key) { p = preset; return true; }
		}
		if (presets.size() >= MAX_PRESETS) return false;
		presets.push_back(preset);
		return true;
	}
}
