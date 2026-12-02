#include "CrossPlatformGUI.h"

#include "imgui_internal.h"   // ImGui::RegisterUserTexture()

#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

bool CrossPlatformGUI::performGUIPass()
{
	ImGui::NewFrame();

	bool open = true;
	ImGuiIO& io = ImGui::GetIO();

	ImGui::SetNextWindowPos({ 0, 0 });
	ImGui::SetNextWindowSize(io.DisplaySize);
	ImGui::Begin("SonyBridge", &open,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus);

	ImGui::TextDisabled("Not affiliated with Sony. Use at your own risk.");
	ImGui::Spacing();

	this->_drawErrors();
	this->_drawDeviceDiscovery();

	if (this->_bt.isConnected())
	{
		this->_pumpConnectionState();

		if (this->_synced)
		{
			this->_drawStatusHeader();
			this->_drawASMControls();
			if (this->_isV2())
			{
				this->_drawEqualizer();
				this->_drawDsee();
			}
			this->_drawOptionalFeatures();
			if (!this->_isV2())
				this->_drawSurroundControls();

			this->_sendPendingASMChanges();
		}
		else
		{
			ImGui::Spacing();
			ImGui::TextDisabled("Reading device settings %c", "|/-\\"[(int)(ImGui::GetTime() / 0.1f) & 3]);
		}
	}
	else
	{
		// A write that was pending when the link dropped must not be replayed onto the next connection:
		// the headset may have been changed in the meantime, and the replay would override it.
		if (this->_synced)
			this->_headphones.discardPendingChanges();
		// A pump that was running when the link dropped ends in a read error about the old connection;
		// collect it here so it is never mistaken for a failure of the next one.
		if (this->_notifyFuture.valid() && this->_notifyFuture.ready())
		{
			try { this->_notifyFuture.get(); } catch (const std::exception&) {}
		}
		this->_asmLevelEditPending = false;
		this->_synced = false;
		this->_probed = false;
		this->_initialized = false;
		this->_pollCounter = 0;
	}

	ImGui::End();
	ImGui::Render();

	return open;
}

void CrossPlatformGUI::_drawErrors()
{
	if (this->_mq.begin() == this->_mq.end())
		return;

	for (auto&& message : this->_mq)
		ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.45f, 1.0f), "%s", message.message.c_str());
	ImGui::Spacing();
}

void CrossPlatformGUI::_drawDeviceDiscovery()
{
	static std::vector<BluetoothDevice> connectedDevices;
	static int selectedDevice = -1;

	if (!this->_beginCard("##discovery")) { this->_endCard(); return; }

	if (this->_bt.isConnected())
	{
		ImGui::Text("Connected to %s", this->_connectedDevice.name.c_str());
		ImGui::Spacing();
		if (ImGui::Button("Disconnect"))
		{
			selectedDevice = -1;
			this->_bt.disconnect();
		}
		this->_endCard();
		return;
	}

	this->_cardTitle("Select a device");

	int temp = 0;
	for (const auto& device : connectedDevices)
	{
		std::string label = (device.name.empty() ? "Unknown Device" : device.name) + "##" + device.mac;
		ImGui::RadioButton(label.c_str(), &selectedDevice, temp++);
	}

	ImGui::Spacing();

	if (this->_connectFuture.valid())
	{
		if (this->_connectFuture.ready())
		{
			try
			{
				this->_connectFuture.get();
			}
			catch (const RecoverableException& exc)
			{
				if (exc.shouldDisconnect)
					this->_bt.disconnect();
				this->_mq.addMessage(exc.what());
			}
		}
		else
		{
			ImGui::Text("Connecting %c", "|/-\\"[(int)(ImGui::GetTime() / 0.05f) & 3]);
		}
	}
	else if (ImGui::Button("Connect"))
	{
		if (selectedDevice != -1)
		{
			this->_connectedDevice = connectedDevices[selectedDevice];
			this->_connectFuture.setFromAsync([this]() { this->_bt.connect(this->_connectedDevice.mac); });
		}
	}

	ImGui::SameLine();

	if (this->_connectedDevicesFuture.valid())
	{
		if (this->_connectedDevicesFuture.ready())
		{
			try
			{
				connectedDevices = this->_connectedDevicesFuture.get();
			}
			catch (const RecoverableException& exc)
			{
				if (exc.shouldDisconnect)
					this->_bt.disconnect();
				this->_mq.addMessage(exc.what());
			}
		}
		else
		{
			ImGui::Text("Discovering %c", "|/-\\"[(int)(ImGui::GetTime() / 0.05f) & 3]);
		}
	}
	else if (ImGui::Button("Refresh devices"))
	{
		selectedDevice = -1;
		this->_connectedDevicesFuture.setFromAsync([this]() { return this->_bt.getConnectedDevices(); });
	}

	this->_endCard();
}

void CrossPlatformGUI::_pumpConnectionState()
{
	// Phase 1 - fast post-connect reads: init handshake (v2), protocol-aware ambient read, then the
	// always-answered settings. Each read is guarded so one slow/unanswered reply can't block the others or
	// drop the link, and we always reach _synced so the UI leaves the "Reading device settings" state.
	if (!this->_synced && !this->_refreshFuture.valid())
	{
		this->_refreshFuture.setFromAsync([this]() {
			try { if (!this->_initialized) { this->_headphones.initDevice(); this->_initialized = true; } }
			catch (const std::exception&) {}
			// requestAmbientState is protocol-aware (v1 uses 66 02, v2 uses 66 17) and read-only; sending it
			// immediately gives v1 devices the handshake traffic they need to stay powered on.
			try { this->_headphones.requestAmbientState(); } catch (const std::exception&) {}
			if (this->_isV2())
			{
				// Lets requestBattery() probe the per-earbud layout first on TWS models (WF-*/LinkBuds).
				this->_headphones.setDeviceName(this->_connectedDevice.name);
				try { this->_headphones.requestBattery(); } catch (const std::exception&) {}
				try { this->_headphones.requestEqualizer(); } catch (const std::exception&) {}
				try { this->_headphones.requestDsee(); } catch (const std::exception&) {}
			}
		});
	}

	if (this->_refreshFuture.valid() && this->_refreshFuture.ready())
	{
		try { this->_refreshFuture.get(); } catch (const std::exception&) {}
		this->_syncUIFromHeadphones();
		this->_synced = true;
		this->_pollCounter = 0;
	}

	if (!this->_synced)
		return;

	// Phase 2 - probe optional capabilities in the background. Each unsupported GET times out (~2.5s), so
	// this must not gate the UI. The Feature cards read has*() live, so they appear once probing settles.
	if (this->_isV2() && !this->_probed && !this->_probeFuture.valid())
	{
		this->_probeFuture.setFromAsync([this]() { try { this->_headphones.probeCapabilities(); } catch (const std::exception&) {} });
	}
	if (this->_probeFuture.valid() && this->_probeFuture.ready())
	{
		try { this->_probeFuture.get(); } catch (const std::exception&) {}
		this->_probed = true;
		this->_uiAutoPowerOff = this->_headphones.getAutoPowerOff();
		this->_uiSpeakToChat = this->_headphones.getSpeakToChat();
		this->_uiAdaptiveVolume = this->_headphones.getAdaptiveVolume();
	}

	// Poll the button-changeable ASM state so the app reflects changes made on the headphone itself.
	if (this->_pollFuture.valid() && this->_pollFuture.ready())
	{
		try { this->_pollFuture.get(); } catch (const std::exception&) {}
	}

	// Real-time sync: read unsolicited frames (the headset's own NC/Ambient button, or the confirmation of
	// our own write) as they arrive, instead of waiting up to two seconds for the next poll.
	if (this->_notifyFuture.valid() && this->_notifyFuture.ready())
	{
		try { this->_notifyFuture.get(); }
		catch (const RecoverableException& exc)
		{
			// A closed link (headset switched off / out of range) - anything else, like a timeout on a
			// half-received frame, is left for the next read to resync from.
			if (exc.shouldDisconnect)
			{
				this->_bt.disconnect();
				this->_mq.addMessage(std::string("Disconnected due to: ") + exc.what());
				return;
			}
		}
		catch (const std::exception&) {}
	}
	if (!this->_notifyFuture.valid() && ++this->_notifyCounter >= NOTIFY_POLL_FRAMES)
	{
		this->_notifyCounter = 0;
		this->_notifyFuture.setFromAsync([this]() { return this->_bt.pumpNotifications(0); });
	}

	// Mirror any new device-reported state into the UI - unless the user has a change of their own that
	// hasn't landed yet, which must not be overwritten.
	if (this->_headphones.getAmbientRevision() != this->_seenAmbientRevision
		&& !this->_sendCommandFuture.valid() && !this->_headphones.isChanged() && !this->_asmLevelEditPending)
	{
		this->_syncAsmUIFromHeadphones();
	}

	// Same for the equalizer / ULT (the headset's ULT button, or the curve of a preset we just selected).
	if (this->_headphones.getEqualizerRevision() != this->_seenEqRevision
		&& !this->_featureCommandFuture.valid() && !this->_eqEditPending)
	{
		this->_syncEqUIFromHeadphones();
	}
	if (!this->_pollFuture.valid() && ++this->_pollCounter >= DYNAMIC_POLL_FRAMES)
	{
		this->_pollCounter = 0;

		// Battery is otherwise read once, in the post-connect phase, and never again: the header keeps
		// showing the level from the moment you connected for as long as the app stays open. Refresh it
		// on the same worker, on its own slower schedule.
		bool withBattery = false;
		this->_batteryPollCounter += DYNAMIC_POLL_FRAMES;
		if (this->_isV2() && this->_batteryPollCounter >= BATTERY_POLL_FRAMES)
		{
			this->_batteryPollCounter = 0;
			withBattery = true;
		}

		this->_pollFuture.setFromAsync([this, withBattery]() {
			this->_headphones.requestAmbientState();
			// Best effort: a device that doesn't answer the battery inquiry must not kill the poll.
			if (withBattery)
			{
				try { this->_headphones.requestBattery(); } catch (const std::exception&) {}
			}
		});
	}
}

void CrossPlatformGUI::_syncAsmUIFromHeadphones()
{
	// Read the revision first: if the state changes again while we copy it, the next frame syncs again.
	this->_seenAmbientRevision = this->_headphones.getAmbientRevision();
	this->_uiAsmOn = this->_headphones.getAmbientSoundControl();
	const bool ambient = this->_headphones.isAmbientMode();
	this->_uiAsmMode = !this->_uiAsmOn ? 0 : (ambient ? 2 : 1);
	// v2 reports the stored ambient level in every mode, so the slider always shows the level Ambient Sound
	// will resume at. v1 only reports it in Ambient Sound; otherwise the slider keeps its last value.
	if (this->_isV2() || ambient)
		this->_uiAsmLevel = this->_headphones.getAmbientLevel();
	this->_uiFocusOnVoice = this->_headphones.getFocusOnVoice();
}

void CrossPlatformGUI::_syncEqUIFromHeadphones()
{
	this->_seenEqRevision = this->_headphones.getEqualizerRevision();
	this->_uiEqPreset = (int)(unsigned char)this->_headphones.getEqualizerPreset();
	for (int i = 0; i < 5; ++i)
		this->_uiEqBands[i] = this->_headphones.getEqualizerBand(i);
	this->_uiClearBass = this->_headphones.getClearBass();
	this->_uiUltMode = this->_headphones.getUltMode();
}

void CrossPlatformGUI::_syncUIFromHeadphones()
{
	this->_uiAsmLevel = -1;
	this->_syncAsmUIFromHeadphones();
	if (this->_uiAsmLevel < 0) this->_uiAsmLevel = 10;   // v1 outside Ambient Sound: nothing reported yet

	this->_syncEqUIFromHeadphones();
	this->_uiDsee = this->_headphones.getDsee();

	this->_uiAutoPowerOff = this->_headphones.getAutoPowerOff();
	this->_uiSpeakToChat = this->_headphones.getSpeakToChat();
	this->_uiAdaptiveVolume = this->_headphones.getAdaptiveVolume();
}

std::string CrossPlatformGUI::_resourceBase()
{
#if defined(_WIN32)
	char buf[MAX_PATH];
	DWORD n = GetModuleFileNameA(NULL, buf, MAX_PATH);
	std::string p(buf, n > 0 ? n : 0);
	auto s = p.find_last_of("\\/");
	return s == std::string::npos ? std::string(".") : p.substr(0, s);
#elif defined(__linux__)
	char buf[4096];
	ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (n <= 0) return ".";
	buf[n] = '\0';
	std::string p(buf);
	auto s = p.find_last_of('/');
	return s == std::string::npos ? std::string(".") : p.substr(0, s);
#else
	return ".";
#endif
}

const CrossPlatformGUI::DeviceTexture& CrossPlatformGUI::_deviceTexture(const std::string& name)
{
	std::string slug = name;
	std::transform(slug.begin(), slug.end(), slug.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
	std::replace(slug.begin(), slug.end(), ' ', '-');

	auto it = this->_deviceTextures.find(slug);
	if (it != this->_deviceTextures.end())
		return it->second;

	DeviceTexture out;   // ok == false by default; cached even on failure so we don't retry every frame.

	const std::string base = this->_resourceBase();
	const std::string candidates[] = {
		base + "/resources/devices/" + slug + ".png",
		base + "/" + slug + ".png",
		"resources/devices/" + slug + ".png",
	};

	int w = 0, h = 0, comp = 0;
	unsigned char* pixels = nullptr;
	for (const auto& path : candidates)
	{
		pixels = stbi_load(path.c_str(), &w, &h, &comp, 4);
		if (pixels) break;
	}

	if (pixels && w > 0 && h > 0)
	{
		ImTextureData* tex = IM_NEW(ImTextureData)();
		tex->Create(ImTextureFormat_RGBA32, w, h);
		memcpy(tex->GetPixels(), pixels, (size_t)w * h * 4);
		// ImGui::UpdateTexturesEndFrame() clears and rebuilds PlatformIO.Textures from the font atlases
		// and the registered user textures on every frame, so pushing into it directly was dropped again
		// before the renderer backend ever saw the WantCreate request: the hero image stayed blank in
		// Release builds and tripped the "ImDrawCmd is referring to ImTextureData that wasn't uploaded"
		// assert in Debug. RegisterUserTexture() is the supported way in (imgui >= 1.92).
		ImGui::RegisterUserTexture(tex);

		out.ref = tex->GetTexRef();
		out.w = w;
		out.h = h;
		out.ok = true;
	}
	if (pixels)
		stbi_image_free(pixels);

	auto res = this->_deviceTextures.emplace(slug, out);
	return res.first->second;
}

void CrossPlatformGUI::_drawStatusHeader()
{
	if (!this->_beginCard("##status")) { this->_endCard(); return; }

	const DeviceTexture& hero = this->_deviceTexture(this->_connectedDevice.name);
	if (hero.ok)
	{
		const float cardW = ImGui::GetContentRegionAvail().x;
		const float maxH = 150.f;
		float scale = std::min(cardW / (float)hero.w, maxH / (float)hero.h);
		if (scale > 1.f) scale = 1.f;
		const ImVec2 sz(hero.w * scale, hero.h * scale);
		const float offx = (cardW - sz.x) * 0.5f;
		if (offx > 0.f)
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offx);
		ImGui::Image(hero.ref, sz);
		ImGui::Spacing();
	}

	ImGui::Text("%s", this->_connectedDevice.name.empty() ? "Sony Headphones" : this->_connectedDevice.name.c_str());
	ImGui::SameLine();
	ImGui::TextDisabled("(%s)", this->_isV2() ? "v2" : "v1");

	if (this->_headphones.hasDualBattery())
	{
		// An earbud that isn't reporting (docked in the case / powered down) reads -1; show a dash.
		auto budText = [](int level, bool charging) {
			char buf[32];
			if (level < 0) snprintf(buf, sizeof(buf), "--");
			else snprintf(buf, sizeof(buf), "%d%%%s", level, charging ? "+" : "");
			return std::string(buf);
		};
		ImGui::Text("Battery   L %s    R %s",
			budText(this->_headphones.getBatteryLeft(), this->_headphones.isBatteryLeftCharging()).c_str(),
			budText(this->_headphones.getBatteryRight(), this->_headphones.isBatteryRightCharging()).c_str());
		if (this->_headphones.getBatteryCase() >= 0)
			ImGui::Text("Case      %d%%%s", this->_headphones.getBatteryCase(),
				this->_headphones.isBatteryCaseCharging() ? "  (charging)" : "");
	}
	else
	{
		int batt = this->_headphones.getBatteryLevel();
		if (batt >= 0)
			ImGui::Text("Battery   %d%%%s", batt, this->_headphones.isBatteryCharging() ? "  (charging)" : "");
	}

	if (this->_headphones.hasCodec())
		ImGui::Text("Codec     %s", this->_headphones.getCodec().c_str());
	if (this->_headphones.hasFirmware())
		ImGui::TextDisabled("Firmware  %s", this->_headphones.getFirmware().c_str());

	this->_endCard();
}

void CrossPlatformGUI::_drawASMControls()
{
	if (!this->_beginCard("##asm")) { this->_endCard(); return; }
	this->_cardTitle("Noise Control");

	// Desired state is only written when the user actually changes something. This used to re-map the UI
	// onto the desired state on every frame, which fought the device: e.g. the ULT WEAR reports Focus on
	// Voice = 1 while in Noise Cancelling, the NC mapping forced it to 0, and the app re-sent the NC
	// command after every 2s poll - each one re-engaging ANC, which is the audible "volume" dip on open.
	bool userChanged = false;

	// The three states are mutually exclusive on the headset (one NC/ASM field), so Noise Cancelling on,
	// Ambient Sound on and both off are one choice. Noise Cancelling has no strength setting here.
	const char* modes[] = { "Off", "Noise Cancelling", "Ambient Sound" };
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const float cellW = (ImGui::GetContentRegionAvail().x - spacing * 2.f) / 3.f;
	for (int i = 0; i < 3; ++i)
	{
		if (i) ImGui::SameLine();
		bool sel = this->_uiAsmMode == i;
		if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
		if (ImGui::Button(modes[i], ImVec2(cellW, 0)) && this->_uiAsmMode != i)
		{
			this->_uiAsmMode = i;
			// The mode change carries the slider's current value, so nothing is left to debounce.
			this->_asmLevelEditPending = false;
			userChanged = true;
		}
		if (sel) ImGui::PopStyleColor();
	}

	if (this->_uiAsmMode == 2)
	{
		const int minLevel = this->_minAsmLevel();
		const int maxLevel = this->_isV2() ? 20 : 19;
		// Display-only clamp; never a reason to write to the device by itself.
		if (this->_uiAsmLevel < minLevel) this->_uiAsmLevel = minLevel;
		if (this->_uiAsmLevel > maxLevel) this->_uiAsmLevel = maxLevel;
		ImGui::Spacing();
		ImGui::TextUnformatted("Ambient Sound level");
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
		if (ImGui::SliderInt("##asmlevel", &this->_uiAsmLevel, minLevel, maxLevel, "%d"))
		{
			this->_asmLevelEditPending = true;
			this->_asmLevelEditTime = ImGui::GetTime();
		}
		const bool released = ImGui::IsItemDeactivatedAfterEdit();
		if (this->_asmLevelEditPending
			&& (released || ImGui::GetTime() - this->_asmLevelEditTime >= ASM_LEVEL_DEBOUNCE_SECONDS))
		{
			this->_asmLevelEditPending = false;
			userChanged = true;
		}

		// v1 headsets only take Focus on Voice above a minimum level; v2 headsets take it at any level.
		const bool voiceAvailable = this->_isV2() || this->_uiAsmLevel > MINIMUM_VOICE_FOCUS_STEP;
		ImGui::BeginDisabled(!voiceAvailable);
		if (ImGui::Checkbox("Focus on Voice", &this->_uiFocusOnVoice))
		{
			// Commit any pending slider value together with the checkbox in one write.
			this->_asmLevelEditPending = false;
			userChanged = true;
		}
		ImGui::EndDisabled();
	}

	if (userChanged)
		this->_applyAsmModeFromUI();

	this->_endCard();
}

void CrossPlatformGUI::_applyAsmModeFromUI()
{
	// Map UI intent onto the desired state (mirrors the macOS applyMode); setChanges() sends only the diff.
	switch (this->_uiAsmMode)
	{
	case 0:
		this->_headphones.setAmbientSoundControl(false);
		break;
	case 1:
		this->_headphones.setAmbientSoundControl(true);
		this->_headphones.setAmbientMode(false);
		// v2 keeps the Ambient Sound level and voice setting while in NC (it ignores both bytes of an NC
		// write), so leave them as they are and Ambient Sound resumes with the user's settings. v1 reads
		// voice back as off in NC, so it has to be written that way or the write never counts as done.
		if (!this->_isV2())
			this->_headphones.setFocusOnVoice(false);
		break;
	case 2:
	{
		const bool voiceAvailable = this->_isV2() || this->_uiAsmLevel > MINIMUM_VOICE_FOCUS_STEP;
		this->_headphones.setAmbientSoundControl(true);
		this->_headphones.setAmbientMode(true);
		this->_headphones.setAmbientLevel(std::max(this->_uiAsmLevel, this->_minAsmLevel()));
		this->_headphones.setFocusOnVoice(voiceAvailable && this->_uiFocusOnVoice);
		break;
	}
	}
}

void CrossPlatformGUI::_drawEqualizer()
{
	// Only expose what the headset actually answered.
	if (!this->_headphones.hasEqualizer())
		return;
	if (!this->_beginCard("##eq")) { this->_endCard(); return; }
	this->_cardTitle("Equalizer");

	static const struct { const char* name; int val; } presets[] = {
		{ "Off", 0x00 }, { "Bright", 0x10 }, { "Excited", 0x11 }, { "Mellow", 0x12 }, { "Relaxed", 0x13 },
		{ "Vocal", 0x14 }, { "Treble", 0x15 }, { "Bass", 0x16 }, { "Speech", 0x17 }, { "Manual", 0xA0 }
	};

	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const float cellW = (ImGui::GetContentRegionAvail().x - spacing * 4.f) / 5.f;
	for (int i = 0; i < 10; ++i)
	{
		if (i % 5) ImGui::SameLine();
		bool sel = this->_uiEqPreset == presets[i].val;
		if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
		if (ImGui::Button(presets[i].name, ImVec2(cellW, 0)) && !sel)
		{
			int p = presets[i].val;
			// The headset answers with the preset's curve (or, for Manual, the stored custom curve); the
			// revision sync then moves the sliders to it.
			if (this->_sendFeatureCommand([this, p]() { this->_headphones.setEqualizerPreset((EQ_PRESET)p); }))
			{
				this->_uiEqPreset = p;
				this->_eqEditPending = false;
			}
		}
		if (sel) ImGui::PopStyleColor();
	}

	// ULT bass - only on headsets whose equalizer reply carries the ULT field (WH-ULT900N).
	if (this->_headphones.hasUltMode())
	{
		ImGui::Spacing();
		ImGui::TextUnformatted("ULT bass");
		const char* ultNames[] = { "Off", "ULT 1", "ULT 2" };
		const float ultW = (ImGui::GetContentRegionAvail().x - spacing * 2.f) / 3.f;
		for (int i = 0; i < 3; ++i)
		{
			if (i) ImGui::SameLine();
			bool sel = this->_uiUltMode == i;
			if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
			std::string id = std::string(ultNames[i]) + "##ult" + std::to_string(i);
			if (ImGui::Button(id.c_str(), ImVec2(ultW, 0)) && !sel)
			{
				if (this->_sendFeatureCommand([this, i]() { this->_headphones.setUltMode(i); }))
					this->_uiUltMode = i;
			}
			if (sel) ImGui::PopStyleColor();
		}
	}

	// The bands: editable in Manual; for any other preset they show that preset's curve, read-only.
	const bool manual = this->_uiEqPreset == 0xA0;
	ImGui::Spacing();
	ImGui::TextDisabled(manual ? "Manual" : "Preset curve - choose Manual to edit");
	const char* bandNames[] = { "Clear Bass", "400", "1k", "2.5k", "6.3k", "16k" };
	int* values[] = { &this->_uiClearBass, &this->_uiEqBands[0], &this->_uiEqBands[1],
					  &this->_uiEqBands[2], &this->_uiEqBands[3], &this->_uiEqBands[4] };
	bool released = false;
	ImGui::BeginDisabled(!manual);
	for (int i = 0; i < 6; ++i)
	{
		std::string id = "##eqband" + std::to_string(i);
		std::string fmt = std::string(bandNames[i]) + "   %+d";
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
		// Range is -10..+10 on the wire: Headphones::setEqualizerCustom() clamps to that and sends
		// value+10, and requestEqualizer() decodes byte-10. A 0..10 slider could only ever boost.
		if (ImGui::SliderInt(id.c_str(), values[i], -10, 10, fmt.c_str()))
		{
			this->_eqEditPending = true;
			this->_eqEditTime = ImGui::GetTime();
		}
		if (ImGui::IsItemDeactivatedAfterEdit())
			released = true;
	}
	ImGui::EndDisabled();

	// Debounced like the ambient slider: one write when the user lets go (or pauses), not one per step. If a
	// command is still in flight the edit stays pending and goes out on a later frame instead of being lost.
	if (this->_eqEditPending && (released || ImGui::GetTime() - this->_eqEditTime >= ASM_LEVEL_DEBOUNCE_SECONDS))
	{
		std::vector<int> bands(this->_uiEqBands.begin(), this->_uiEqBands.end());
		int cb = this->_uiClearBass;
		if (this->_sendFeatureCommand([this, cb, bands]() { this->_headphones.setEqualizerCustom(cb, bands); }))
			this->_eqEditPending = false;
	}

	// Local presets use the standard 5-band layout; the WH-1000XM6's ten raw bands don't fit it.
	if (!this->_headphones.isTenBandEqualizer())
		this->_drawLocalPresets();

	this->_endCard();
}

void CrossPlatformGUI::_drawLocalPresets()
{
	if (!this->_localPresetsLoaded)
	{
		this->_localPresetsLoaded = true;
		std::string error;
		if (!EqPresetStore::load(EqPresetStore::defaultStorePath(), this->_localPresets, error) || !error.empty())
			this->_eqStatus = error;
		std::snprintf(this->_presetPath, sizeof(this->_presetPath), "%s", EqPresetStore::defaultExportPath().c_str());
	}
	const bool hasUlt = this->_headphones.hasUltMode();
	auto saveStore = [this]() {
		std::string error;
		if (!EqPresetStore::save(EqPresetStore::defaultStorePath(), this->_localPresets, error))
		{
			this->_eqStatus = error;
			return false;
		}
		return true;
	};

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();
	ImGui::TextUnformatted("My presets");

	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	if (this->_localPresets.empty())
	{
		ImGui::TextDisabled("None saved yet: set the sound you like, name it, Save.");
	}
	else
	{
		if (this->_selectedLocalPreset >= (int)this->_localPresets.size())
			this->_selectedLocalPreset = -1;
		const char* preview = this->_selectedLocalPreset >= 0 ? this->_localPresets[this->_selectedLocalPreset].name.c_str() : "Choose a preset";
		const float buttonsW = 150.f;
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonsW - spacing);
		if (ImGui::BeginCombo("##localpresets", preview))
		{
			for (int i = 0; i < (int)this->_localPresets.size(); ++i)
			{
				std::string label = this->_localPresets[i].name + "##lp" + std::to_string(i);
				if (ImGui::Selectable(label.c_str(), i == this->_selectedLocalPreset))
					this->_selectedLocalPreset = i;
			}
			ImGui::EndCombo();
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(this->_selectedLocalPreset < 0);
		if (ImGui::Button("Apply", ImVec2((buttonsW - spacing) / 2.f, 0)))
		{
			const EqPreset p = this->_localPresets[this->_selectedLocalPreset];
			std::vector<int> bands(p.bands.begin(), p.bands.end());
			int ult = hasUlt ? p.ultMode : -1;
			// One write: Manual with the preset's bands (and its ULT setting, on headsets that have ULT).
			if (this->_sendFeatureCommand([this, p, bands, ult]() { this->_headphones.setEqualizerCustom(p.clearBass, bands, ult); }))
			{
				this->_eqEditPending = false;
				this->_uiEqPreset = 0xA0;
				this->_uiClearBass = p.clearBass;
				for (int i = 0; i < 5; ++i) this->_uiEqBands[i] = p.bands[i];
				if (ult >= 0) this->_uiUltMode = ult;
				this->_eqStatus = "Applied \"" + p.name + "\"";
			}
		}
		ImGui::SameLine();
		if (ImGui::Button("Delete", ImVec2((buttonsW - spacing) / 2.f, 0)))
		{
			std::string name = this->_localPresets[this->_selectedLocalPreset].name;
			this->_localPresets.erase(this->_localPresets.begin() + this->_selectedLocalPreset);
			this->_selectedLocalPreset = -1;
			if (saveStore()) this->_eqStatus = "Deleted \"" + name + "\"";
		}
		ImGui::EndDisabled();
	}

	// Save the current sound (bands, and ULT where the headset has it) under a name.
	const float saveW = 150.f;
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - saveW - spacing);
	ImGui::InputTextWithHint("##presetname", "Preset name", this->_presetName, sizeof(this->_presetName));
	ImGui::SameLine();
	if (ImGui::Button("Save current", ImVec2(saveW, 0)))
	{
		EqPreset p;
		p.name = EqPresetStore::sanitizeName(this->_presetName);
		p.clearBass = this->_uiClearBass;
		for (int i = 0; i < 5; ++i) p.bands[i] = this->_uiEqBands[i];
		p.ultMode = hasUlt ? this->_uiUltMode : -1;
		if (p.name.empty())
			this->_eqStatus = "Type a name for the preset first.";
		else if (!EqPresetStore::upsert(this->_localPresets, p))
			this->_eqStatus = "You can keep at most " + std::to_string(EqPresetStore::MAX_PRESETS) + " presets.";
		else if (saveStore())
		{
			this->_eqStatus = "Saved \"" + p.name + "\"";
			this->_presetName[0] = '\0';
			for (int i = 0; i < (int)this->_localPresets.size(); ++i)
				if (this->_localPresets[i].name == p.name) this->_selectedLocalPreset = i;
		}
	}

	// Import / export, to share presets or move them to another computer.
	const float ioW = 150.f;
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - ioW - spacing);
	ImGui::InputText("##presetpath", this->_presetPath, sizeof(this->_presetPath));
	ImGui::SameLine();
	if (ImGui::Button("Import", ImVec2((ioW - spacing) / 2.f, 0)))
	{
		std::vector<EqPreset> imported;
		std::vector<std::string> warnings;
		std::string error;
		const std::string path = EqPresetStore::expandUserPath(this->_presetPath);
		std::error_code ec;
		if (!std::filesystem::exists(path, ec))
			this->_eqStatus = "No file at " + path;
		else if (!EqPresetStore::load(path, imported, error))
			this->_eqStatus = error;
		else
		{
			size_t added = 0;
			for (const auto& p : imported)
				if (EqPresetStore::upsert(this->_localPresets, p)) added++;
			if (saveStore())
				this->_eqStatus = "Imported " + std::to_string(added) + " preset" + (added == 1 ? "" : "s")
					+ (error.empty() ? "" : " - " + error);
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Export", ImVec2((ioW - spacing) / 2.f, 0)))
	{
		std::string error;
		const std::string path = EqPresetStore::expandUserPath(this->_presetPath);
		if (EqPresetStore::save(path, this->_localPresets, error))
			this->_eqStatus = "Exported " + std::to_string(this->_localPresets.size()) + " presets to " + path;
		else
			this->_eqStatus = error;
	}

	if (!this->_eqStatus.empty())
		ImGui::TextWrapped("%s", this->_eqStatus.c_str());
}

void CrossPlatformGUI::_drawDsee()
{
	if (!this->_beginCard("##dsee")) { this->_endCard(); return; }
	this->_cardTitle("DSEE Upscaling");

	if (ImGui::Checkbox("Enable DSEE", &this->_uiDsee))
	{
		bool v = this->_uiDsee;
		this->_sendFeatureCommand([this, v]() { this->_headphones.setDsee(v); });
	}

	this->_endCard();
}

void CrossPlatformGUI::_drawOptionalFeatures()
{
	const bool any = this->_headphones.hasAutoPowerOff() || this->_headphones.hasSpeakToChat() ||
					 this->_headphones.hasAdaptiveVolume();
	if (!any)
		return;

	if (!this->_beginCard("##features")) { this->_endCard(); return; }
	this->_cardTitle("Features");

	if (this->_headphones.hasAutoPowerOff())
	{
		ImGui::TextUnformatted("Auto Power-Off");
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
		if (ImGui::Combo("##apo", &this->_uiAutoPowerOff,
			"Off\0After 5 min\0After 30 min\0After 1 hour\0After 3 hours\0When taken off\0\0"))
		{
			int idx = this->_uiAutoPowerOff;
			this->_sendFeatureCommand([this, idx]() { this->_headphones.setAutoPowerOff(idx); });
		}
	}

	if (this->_headphones.hasSpeakToChat())
	{
		if (ImGui::Checkbox("Speak-to-Chat", &this->_uiSpeakToChat))
		{
			bool v = this->_uiSpeakToChat;
			this->_sendFeatureCommand([this, v]() { this->_headphones.setSpeakToChat(v); });
		}
	}

	if (this->_headphones.hasAdaptiveVolume())
	{
		if (ImGui::Checkbox("Adaptive Volume Control", &this->_uiAdaptiveVolume))
		{
			bool v = this->_uiAdaptiveVolume;
			this->_sendFeatureCommand([this, v]() { this->_headphones.setAdaptiveVolume(v); });
		}
	}

	this->_endCard();
}

void CrossPlatformGUI::_drawSurroundControls()
{
	if (!this->_beginCard("##vpt")) { this->_endCard(); return; }
	this->_cardTitle("Virtual Sound");

	ImGui::TextDisabled("Only one may be used at a time");

	bool userChanged = false;

	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
	if (ImGui::Combo("##pos", &this->_uiSoundPosition,
		"Off\0Front Left\0Front Right\0Front\0Rear Left\0Rear Right\0\0"))
	{
		this->_uiVptType = 0;
		userChanged = true;
	}

	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
	if (ImGui::Combo("##vpt", &this->_uiVptType,
		"Off\0Outdoor Festival\0Arena\0Concert Hall\0Club\0\0"))
	{
		this->_uiSoundPosition = 0;
		userChanged = true;
	}

	// The surround state is never read from the device, so only a user choice may produce a write.
	if (userChanged)
	{
		this->_headphones.setSurroundPosition(SOUND_POSITION_PRESET_ARRAY[this->_uiSoundPosition]);
		this->_headphones.setVptType(this->_uiVptType);
	}

	this->_endCard();
}

void CrossPlatformGUI::_sendPendingASMChanges()
{
	if (this->_featureCommandFuture.valid() && this->_featureCommandFuture.ready())
	{
		try { this->_featureCommandFuture.get(); }
		catch (const RecoverableException& e)
		{
			if (e.shouldDisconnect) this->_bt.disconnect();
			this->_mq.addMessage(e.what());
			this->_syncEqUIFromHeadphones();   // the write didn't land: show what the headset really has
		}
		catch (const std::exception& e)
		{
			this->_mq.addMessage(e.what());
			this->_syncEqUIFromHeadphones();
		}
	}

	if (this->_sendCommandFuture.valid() && this->_sendCommandFuture.ready())
	{
		try
		{
			this->_sendCommandFuture.get();
		}
		catch (const RecoverableException& exc)
		{
			// Without this the change stays pending, isChanged() stays true and the same write is
			// re-sent every frame for the rest of the session. Resync the UI from the last known state.
			this->_headphones.discardPendingChanges();
			this->_syncAsmUIFromHeadphones();
			std::string prefix;
			if (exc.shouldDisconnect)
			{
				this->_bt.disconnect();
				prefix = "Disconnected due to: ";
			}
			this->_mq.addMessage(prefix + exc.what());
		}
		catch (const std::exception& e)
		{
			this->_headphones.discardPendingChanges();
			this->_syncAsmUIFromHeadphones();
			this->_mq.addMessage(e.what());
		}
	}
	else if (!this->_sendCommandFuture.valid() && this->_headphones.isChanged())
	{
		this->_sendCommandFuture.setFromAsync([this]() { this->_headphones.setChanges(); });
	}
}

bool CrossPlatformGUI::_beginCard(const char* id)
{
	return ImGui::BeginChild(id, ImVec2(0.f, 0.f),
		ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
}

void CrossPlatformGUI::_endCard()
{
	ImGui::EndChild();
	ImGui::Spacing();
}

void CrossPlatformGUI::_cardTitle(const char* title)
{
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.63f, 0.72f, 1.0f));
	ImGui::TextUnformatted(title);
	ImGui::PopStyleColor();
	ImGui::Spacing();
}

void CrossPlatformGUI::_applyTheme()
{
	ImGui::StyleColorsDark();
	ImGuiStyle& s = ImGui::GetStyle();

	s.WindowRounding = 0.f;
	s.ChildRounding = 10.f;
	s.FrameRounding = 8.f;
	s.GrabRounding = 8.f;
	s.PopupRounding = 8.f;
	s.ScrollbarRounding = 8.f;
	s.WindowPadding = ImVec2(16, 16);
	s.FramePadding = ImVec2(12, 7);
	s.ItemSpacing = ImVec2(10, 10);
	s.ItemInnerSpacing = ImVec2(8, 6);
	s.ChildBorderSize = 1.f;

	const ImVec4 accent = ImVec4(0.26f, 0.55f, 0.96f, 1.00f);
	const ImVec4 accentHi = ImVec4(0.36f, 0.63f, 1.00f, 1.00f);

	ImVec4* c = s.Colors;
	c[ImGuiCol_WindowBg] = WINDOW_COLOR;
	c[ImGuiCol_ChildBg] = ImVec4(0.13f, 0.13f, 0.15f, 1.00f);
	c[ImGuiCol_PopupBg] = ImVec4(0.13f, 0.13f, 0.15f, 1.00f);
	c[ImGuiCol_Border] = ImVec4(1.f, 1.f, 1.f, 0.06f);
	c[ImGuiCol_FrameBg] = ImVec4(0.20f, 0.20f, 0.23f, 1.00f);
	c[ImGuiCol_FrameBgHovered] = ImVec4(0.25f, 0.25f, 0.29f, 1.00f);
	c[ImGuiCol_FrameBgActive] = ImVec4(0.28f, 0.28f, 0.32f, 1.00f);
	c[ImGuiCol_Text] = ImVec4(0.94f, 0.94f, 0.96f, 1.00f);
	c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.50f, 0.56f, 1.00f);
	c[ImGuiCol_Button] = ImVec4(0.22f, 0.22f, 0.26f, 1.00f);
	c[ImGuiCol_ButtonHovered] = ImVec4(0.28f, 0.28f, 0.33f, 1.00f);
	c[ImGuiCol_ButtonActive] = accent;
	c[ImGuiCol_CheckMark] = accent;
	c[ImGuiCol_SliderGrab] = accent;
	c[ImGuiCol_SliderGrabActive] = accentHi;
	c[ImGuiCol_Header] = ImVec4(0.22f, 0.22f, 0.26f, 1.00f);
	c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.26f, 0.31f, 1.00f);
	c[ImGuiCol_HeaderActive] = accent;
	c[ImGuiCol_Separator] = ImVec4(1.f, 1.f, 1.f, 0.06f);
	c[ImGuiCol_ScrollbarBg] = ImVec4(0.f, 0.f, 0.f, 0.f);
}

CrossPlatformGUI::CrossPlatformGUI(BluetoothWrapper bt) : _bt(std::move(bt)), _headphones(_bt)
{
	// Every frame the headset sends goes past Headphones, so NC/Ambient changes made on the headset itself
	// show up in the app as they happen.
	this->_bt.setNotificationHandler([this](const Buffer& payload, DATA_TYPE) { this->_headphones.handleNotification(payload); });

	this->_applyTheme();

	ImGuiIO& io = ImGui::GetIO();
	this->_mq = TimedMessageQueue(GUI_MAX_MESSAGES);
	this->_connectedDevicesFuture.setFromAsync([this]() { return this->_bt.getConnectedDevices(); });

	io.IniFilename = nullptr;
	io.WantSaveIniSettings = false;

	//AddFontFromMemory will own the pointer, so there's no leak
	char* fileData = new char[sizeof(CascadiaCodeTTF)];
	memcpy(fileData, CascadiaCodeTTF, sizeof(CascadiaCodeTTF));
	ImFont* font = io.Fonts->AddFontFromMemoryTTF(reinterpret_cast<void*>(fileData), sizeof(CascadiaCodeTTF), FONT_SIZE);
	IM_ASSERT(font != NULL);
}
