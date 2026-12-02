#pragma once

#include "imgui/imgui.h"
#include "Constants.h"
#include "IBluetoothConnector.h"
#include "BluetoothWrapper.h"
#include "CommandSerializer.h"
#include "Exceptions.h"
#include "TimedMessageQueue.h"
#include "SingleInstanceFuture.h"
#include "CascadiaCodeFont.h"
#include "Headphones.h"
#include "EqPresetStore.h"

#include <future>
#include <array>
#include <map>
#include <string>

constexpr auto GUI_MAX_MESSAGES = 5;
constexpr auto GUI_HEIGHT = 660;
constexpr auto GUI_WIDTH = 460;
constexpr auto FPS = 60;
constexpr auto MS_PER_FRAME = 1000 / FPS;
constexpr auto FONT_SIZE = 16.0f;
const auto WINDOW_COLOR = ImVec4(0.09f, 0.09f, 0.11f, 1.00f);

// Physical-button changes (ASM) are polled roughly every two seconds so the app stays in sync.
constexpr auto DYNAMIC_POLL_FRAMES = FPS * 2;
// Battery moves slowly and each read costs a round trip, so it rides along with the ambient poll on a
// much slower schedule instead of getting a request of its own.
constexpr auto BATTERY_POLL_FRAMES = FPS * 30;
// Unsolicited notifications (e.g. the headset's own NC/Ambient button) are picked up this often (~100ms).
// Each check is a non-blocking look at the socket that skips itself while a command is in flight.
constexpr auto NOTIFY_POLL_FRAMES = FPS / 10;
// The ambient slider commits a value once the user releases it, or once it has stayed still this long.
// Each NC/ASM write makes the headset re-apply the mode, so sending every intermediate value of a drag
// floods the link and is audible.
constexpr auto ASM_LEVEL_DEBOUNCE_SECONDS = 0.3;

class CrossPlatformGUI
{
public:
	CrossPlatformGUI(BluetoothWrapper bt);

	//Run the GUI code once. This function should be called from a loop from one of the GUI impls (Windows, OSX, Linux...)
	//O: true if the user wants to close the window
	bool performGUIPass();
private:
	void _applyTheme();

	void _drawErrors();
	void _drawDeviceDiscovery();
	void _drawStatusHeader();
	void _drawASMControls();
	void _drawEqualizer();
	void _drawLocalPresets();
	void _drawDsee();
	void _drawOptionalFeatures();
	void _drawSurroundControls();

	// Connection lifecycle: read device state after connect, then poll button-changeable state.
	void _pumpConnectionState();
	void _syncUIFromHeadphones();
	void _syncAsmUIFromHeadphones();
	void _syncEqUIFromHeadphones();
	// Writes the ambient/NC mode chosen in the UI into the headphones' desired state. Only called on a
	// user interaction, so connecting or polling can never produce a write on its own.
	void _applyAsmModeFromUI();
	void _sendPendingASMChanges();
	// Fire an immediate-setter feature command (EQ/DSEE/auto-power-off/…) on the worker future if it's idle.
	// Returns false (and sends nothing) while another one is in flight, so callers only update the UI on true.
	template <typename F> bool _sendFeatureCommand(F&& fn);

	bool _beginCard(const char* id);
	void _endCard();
	void _cardTitle(const char* title);

	// Device hero image (loaded from resources/devices/<slug>.png, uploaded via ImGui's 1.92 texture API).
	struct DeviceTexture { ImTextureRef ref; int w = 0; int h = 0; bool ok = false; };
	const DeviceTexture& _deviceTexture(const std::string& name);
	std::string _resourceBase();

	bool _isV2() { return _bt.getProtocolVersion() == SonyProtocolVersion::V2; }
	// v2 headsets take Ambient Sound level 0 (verified on a WH-ULT900N); on v1, level 0 means Noise Cancelling.
	int _minAsmLevel() { return _isV2() ? 0 : 1; }

	BluetoothDevice _connectedDevice;
	BluetoothWrapper _bt;
	SingleInstanceFuture<std::vector<BluetoothDevice>> _connectedDevicesFuture;
	SingleInstanceFuture<void> _sendCommandFuture;
	SingleInstanceFuture<void> _featureCommandFuture;
	SingleInstanceFuture<void> _refreshFuture;
	SingleInstanceFuture<void> _probeFuture;
	SingleInstanceFuture<void> _pollFuture;
	SingleInstanceFuture<int> _notifyFuture;
	SingleInstanceFuture<void> _connectFuture;
	TimedMessageQueue _mq;
	Headphones _headphones;

	bool _initialized = false;
	bool _synced = false;
	bool _probed = false;
	int _pollCounter = 0;
	int _batteryPollCounter = 0;
	int _notifyCounter = 0;
	// Last Headphones::getAmbientRevision() the ambient UI was synced from.
	unsigned int _seenAmbientRevision = 0;
	// A slider value the user picked that hasn't been committed to the headset yet (see the debounce above).
	bool _asmLevelEditPending = false;
	double _asmLevelEditTime = 0.0;

	// UI state, synced from the device once after connect; user edits are pushed back to the headphones.
	bool _uiAsmOn = false;
	int _uiAsmMode = 0;          // 0 = Off, 1 = Noise Cancelling, 2 = Ambient Sound
	int _uiAsmLevel = 0;
	bool _uiFocusOnVoice = false;
	int _uiEqPreset = 0;
	std::array<int, 5> _uiEqBands = { 0, 0, 0, 0, 0 };
	int _uiClearBass = 0;
	int _uiUltMode = 0;
	// Last Headphones::getEqualizerRevision() the equalizer UI was synced from.
	unsigned int _seenEqRevision = 0;
	// Band slider edits not yet sent (debounced like the ambient slider).
	bool _eqEditPending = false;
	double _eqEditTime = 0.0;
	// Presets saved on this computer, plus the Import/Export path.
	std::vector<EqPreset> _localPresets;
	bool _localPresetsLoaded = false;
	int _selectedLocalPreset = -1;
	char _presetName[EqPresetStore::MAX_NAME_LENGTH + 1] = {};
	char _presetPath[512] = {};
	std::string _eqStatus;
	bool _uiDsee = false;
	int _uiAutoPowerOff = 0;
	bool _uiSpeakToChat = false;
	bool _uiAdaptiveVolume = false;
	int _uiSoundPosition = 0;
	int _uiVptType = 0;

	std::map<std::string, DeviceTexture> _deviceTextures;
};

template <typename F>
bool CrossPlatformGUI::_sendFeatureCommand(F&& fn)
{
	if (_featureCommandFuture.valid())
		return false;
	_featureCommandFuture.setFromAsync(std::forward<F>(fn));
	return true;
}
