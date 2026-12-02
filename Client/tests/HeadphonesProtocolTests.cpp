#include "BluetoothWrapper.h"
#include "CommandSerializer.h"
#include "Exceptions.h"
#include "Headphones.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace
{
class FakeV1Connector final : public IBluetoothConnector
{
public:
	int send(char* buf, size_t length) override
	{
		Buffer frame(buf, buf + length);
		if (frame.size() < 2 || frame.front() != START_MARKER || frame.back() != END_MARKER)
			throw std::runtime_error("invalid outbound frame");

		Buffer body(frame.begin() + 1, frame.end() - 1);
		auto message = CommandSerializer::unpackBtMessage(body);
		if (message.dataType != DATA_TYPE::DATA_MDR) return static_cast<int>(length);

		sentPayloads.push_back(message.payload);
		if (notificationBeforeNextAck) {
			queue({ (char)V1Command::AMBIENT_RET, 0x02, 0x11, 0x02, 0x02, 0x01, 0x00, 0x00 }, DATA_TYPE::DATA_MDR, 0);
			notificationBeforeNextAck = false;
		}
		queue({}, DATA_TYPE::ACK, 1 - message.seqNumber);
		queueResponse(message.payload);
		return static_cast<int>(length);
	}

	int recv(char* buf, size_t length) override
	{
		if (incoming.empty()) throw std::runtime_error("fake connector has no queued response");
		auto frame = std::move(incoming.front());
		incoming.pop_front();
		if (!recvPrefix.empty()) {
			frame.insert(frame.begin(), recvPrefix.begin(), recvPrefix.end());
			recvPrefix.clear();
		}
		if (frame.size() > length) throw std::runtime_error("fake response exceeds receive buffer");
		std::memcpy(buf, frame.data(), frame.size());
		return static_cast<int>(frame.size());
	}

	void connect(const std::string&) override { connected = true; }
	void disconnect() noexcept override { connected = false; }
	bool isConnected() noexcept override { return connected; }
	std::vector<BluetoothDevice> getConnectedDevices() override { return {}; }
	SonyProtocolVersion getProtocolVersion() noexcept override { return SonyProtocolVersion::V1; }

	std::vector<Buffer> sentPayloads;
	Buffer recvPrefix;
	bool notificationBeforeNextAck = false;

private:
	void queue(const Buffer& payload, DATA_TYPE type, unsigned char sequence)
	{
		incoming.push_back(CommandSerializer::packageDataForBt(payload, type, sequence));
	}

	void queueResponse(const Buffer& request)
	{
		if (request.empty()) return;
		Buffer response;
		switch ((unsigned char)request[0])
		{
		case V1Command::INIT_REQUEST: response = { (char)V1Command::INIT_REPLY, 0x00, 0x40, 0x10 }; break;
		case V1Command::FW_GET: response = { (char)V1Command::FW_RET, 0x02, 0x05, '3', '.', '0', '.', '1' }; break;
		case V1Command::BATTERY_GET: response = { (char)V1Command::BATTERY_RET, 0x00, 87, 0x00 }; break;
		case V1Command::CODEC_GET: response = { (char)V1Command::CODEC_RET, 0x00, 0x10 }; break;
		case V1Command::EQ_GET: response = { (char)V1Command::EQ_RET, 0x01, 0x10, 0x06, 10, 10, 10, 10, 10, 10 }; break;
		case V1Command::DSEE_GET: response = { (char)V1Command::DSEE_RET, 0x02, 0x00, 0x01 }; break;
		case V1Command::AMBIENT_GET: response = { (char)V1Command::AMBIENT_RET, 0x02, 0x11, 0x02, 0x02, 0x01, 0x00, 0x00 }; break;
		case V1Command::BTNMODE_GET:
			if (request.size() >= 2 && (unsigned char)request[1] == V1Command::SUB_AUTO_POWER_OFF)
				response = { (char)V1Command::BTNMODE_RET, (char)V1Command::SUB_AUTO_POWER_OFF, 0x01, 0x01, 0x01 };
			else if (request.size() >= 2 && (unsigned char)request[1] == V1Command::SUB_SPEAK_TO_CHAT)
				response = { (char)V1Command::BTNMODE_RET, (char)V1Command::SUB_SPEAK_TO_CHAT, 0x01, 0x01 };
			break;
		default: return; // SET commands only need the ACK already queued above.
		}
		if (!response.empty()) queue(response, DATA_TYPE::DATA_MDR, 0);
	}

	bool connected = true;
	std::deque<Buffer> incoming;
};

// v2-generation device scripted per test through `reply`: a request it returns an empty buffer for gets
// only the ACK, so the read times out (recv on an empty queue throws), which callers treat as "unsupported".
class FakeV2Connector final : public IBluetoothConnector
{
public:
	int send(char* buf, size_t length) override
	{
		Buffer frame(buf, buf + length);
		if (frame.size() < 2 || frame.front() != START_MARKER || frame.back() != END_MARKER)
			throw std::runtime_error("invalid outbound frame");

		Buffer body(frame.begin() + 1, frame.end() - 1);
		auto message = CommandSerializer::unpackBtMessage(body);
		if (message.dataType != DATA_TYPE::DATA_MDR) return static_cast<int>(length);

		sentPayloads.push_back(message.payload);
		queue({}, DATA_TYPE::ACK, 1 - message.seqNumber);
		auto response = reply ? reply(message.payload) : Buffer{};
		if (!response.empty()) queue(response, DATA_TYPE::DATA_MDR, 0);
		return static_cast<int>(length);
	}

	int recv(char* buf, size_t length) override
	{
		if (incoming.empty()) throw std::runtime_error("fake connector has no queued response");
		auto frame = std::move(incoming.front());
		incoming.pop_front();
		if (frame.size() > length) throw std::runtime_error("fake response exceeds receive buffer");
		std::memcpy(buf, frame.data(), frame.size());
		return static_cast<int>(frame.size());
	}

	void connect(const std::string&) override { connected = true; }
	void disconnect() noexcept override { connected = false; }
	bool isConnected() noexcept override { return connected; }
	std::vector<BluetoothDevice> getConnectedDevices() override { return {}; }
	SonyProtocolVersion getProtocolVersion() noexcept override { return SonyProtocolVersion::V2; }
	bool waitForData(int) noexcept override { return !incoming.empty(); }

	// Queues a frame the device sends on its own (e.g. after its NC/Ambient button is pressed).
	void notify(const Buffer& payload) { queue(payload, DATA_TYPE::DATA_MDR, 0); }

	std::vector<Buffer> sentPayloads;
	std::function<Buffer(const Buffer&)> reply;

	bool sent(const Buffer& payload) const
	{
		return std::find(sentPayloads.begin(), sentPayloads.end(), payload) != sentPayloads.end();
	}

private:
	void queue(const Buffer& payload, DATA_TYPE type, unsigned char sequence)
	{
		incoming.push_back(CommandSerializer::packageDataForBt(payload, type, sequence));
	}

	bool connected = true;
	std::deque<Buffer> incoming;
};

Buffer bytes(std::initializer_list<int> values)
{
	Buffer out;
	for (int v : values) out.push_back((char)v);
	return out;
}

void require(bool condition, const char* message)
{
	if (!condition) throw std::runtime_error(message);
}

// A malformed inbound frame must surface as a RecoverableException (caught at every call
// site and shown in the UI) rather than a bare std::runtime_error. If a future call site
// narrowed its catch to RecoverableException, a plain runtime_error here would reach
// std::terminate on attacker-controlled input.
template <typename Fn>
void expectRecoverable(Fn&& fn, const char* message)
{
	try { fn(); }
	catch (const RecoverableException&) { return; }
	catch (...) { throw std::runtime_error(message); }
	throw std::runtime_error(message);
}
}

template <typename Fn>
void expectLogicError(Fn&& fn, const char* message)
{
	try { fn(); }
	catch (const std::logic_error&) { return; }
	catch (...) { throw std::runtime_error(message); }
	throw std::runtime_error(message);
}

int main()
{
	auto fake = std::make_unique<FakeV1Connector>();
	auto* observed = fake.get();
	BluetoothWrapper bluetooth(std::move(fake));
	Headphones headphones(bluetooth);

	// RFCOMM stacks may deliver harmless transport noise before a start marker. It must not become part
	// of the checksum-protected Sony frame.
	observed->recvPrefix = { 0x00, 0x7f };
	headphones.initDevice();
	headphones.requestAmbientState();
	headphones.requestBattery();
	headphones.requestEqualizer();
	headphones.requestDsee();
	headphones.probeCapabilities();

	require(headphones.hasBattery(), "v1 battery capability was not recorded");
	require(headphones.getBatteryLevel() == 87, "v1 battery response was not parsed");
	require(headphones.hasEqualizer(), "v1 equalizer capability was not recorded");
	require(headphones.getEqualizerPreset() == EQ_PRESET::BRIGHT, "v1 equalizer response was not parsed");
	require(headphones.hasDsee() && headphones.getDsee(), "v1 DSEE response was not parsed");
	require(headphones.getAmbientSoundControl(), "v1 ANC response was not parsed");
	require(headphones.getAsmLevel() == 0, "v1 ANC response was mistaken for ambient sound");
	require(headphones.hasFirmware() && headphones.getFirmware() == "3.0.1", "v1 firmware response was not parsed");
	require(headphones.hasCodec() && headphones.getCodec() == "LDAC", "v1 codec response was not parsed");
	require(headphones.hasAutoPowerOff() && headphones.getAutoPowerOff() == 2, "v1 auto-power-off response was not parsed");
	require(headphones.hasSpeakToChat() && headphones.getSpeakToChat(), "v1 Speak-to-Chat response was not parsed");

	const auto hasV1BatteryRequest = std::any_of(observed->sentPayloads.begin(), observed->sentPayloads.end(), [](const Buffer& payload) {
		return payload.size() >= 2 && (unsigned char)payload[0] == V1Command::BATTERY_GET && payload[1] == 0x00;
	});
	const auto hasDangerousV2BatteryRequest = std::any_of(observed->sentPayloads.begin(), observed->sentPayloads.end(), [](const Buffer& payload) {
		return !payload.empty() && (unsigned char)payload[0] == V2Command::BATTERY_GET;
	});
	require(hasV1BatteryRequest, "XM4 path did not issue the v1 battery inquiry");
	require(!hasDangerousV2BatteryRequest, "XM4 path emitted v2 battery / v1 power-off opcode 0x22");

	headphones.setAmbientSoundControl(true);
	headphones.setAsmLevel(20);
	headphones.setFocusOnVoice(false);
	headphones.setChanges();
	const auto hasLevel20 = std::any_of(observed->sentPayloads.begin(), observed->sentPayloads.end(), [](const Buffer& payload) {
		return payload.size() == 8 && (unsigned char)payload[0] == V1Command::AMBIENT_SET &&
			(unsigned char)payload[7] == 20;
	});
	require(hasLevel20,
		"XM4 ambient level 20 was not serialized correctly");

	headphones.setAsmLevel(1);
	headphones.setChanges();
	const auto& ambientLevelOne = observed->sentPayloads.back();
	require(ambientLevelOne.size() == 8 && (unsigned char)ambientLevelOne[4] == 0x00 &&
		(unsigned char)ambientLevelOne[7] == 0x01,
		"XM4 ambient level 1 was mistaken for wind/noise cancellation");

	headphones.setEqualizerCustom(3, { -2, -1, 0, 1, 2 });
	require(!observed->sentPayloads.empty(), "custom EQ command was not sent");
	const auto& customEq = observed->sentPayloads.back();
	require(customEq.size() == 10 && (unsigned char)customEq[0] == V1Command::EQ_SET,
		"custom EQ did not use the v1 command");
	require((unsigned char)customEq[1] == 0x01 && (unsigned char)customEq[2] == V1Command::MANUAL_EQ,
		"custom EQ did not use the v1 subtype and manual preset byte");

	observed->notificationBeforeNextAck = true;
	headphones.setDsee(false);
	const auto& dsee = observed->sentPayloads.back();
	require(dsee.size() == 4 && (unsigned char)dsee[0] == V1Command::DSEE_SET &&
		(unsigned char)dsee[1] == 0x02 && (unsigned char)dsee[3] == 0x00,
		"DSEE did not use the v1 command layout");

	headphones.setSpeakToChat(false);
	const auto& speakToChat = observed->sentPayloads.back();
	require(speakToChat.size() == 4 && (unsigned char)speakToChat[0] == V1Command::BTNMODE_SET &&
		(unsigned char)speakToChat[1] == V1Command::SUB_SPEAK_TO_CHAT && (unsigned char)speakToChat[3] == 0x00,
		"Speak-to-Chat did not use the v1 command layout");

	// Multipoint has no proven v1 frames (GadgetBridge SonyProtocolImplV1: "Connect two devices not
	// implemented for V1"), so the XM4 path must never probe or set it.
	headphones.requestMultipoint();
	require(!headphones.hasMultipointSetting(), "multipoint capability must stay unconfirmed on v1");
	const auto hasMultipointFrame = std::any_of(observed->sentPayloads.begin(), observed->sentPayloads.end(), [](const Buffer& payload) {
		return !payload.empty() && ((unsigned char)payload[0] == V2Command::GS_GET_CAPABILITY ||
			(unsigned char)payload[0] == V2Command::GS_GET_PARAM ||
			(unsigned char)payload[0] == V2Command::GS_SET_PARAM ||
			(unsigned char)payload[0] == V2Command::SYSCTL_SET);
	});
	require(!hasMultipointFrame, "XM4 path emitted a v2 multipoint frame (d0/d6/d8/98)");
	bool multipointRejected = false;
	try { headphones.setMultipoint(true); }
	catch (const std::exception&) { multipointRejected = true; }
	require(multipointRejected, "setMultipoint on v1 must throw instead of sending");

	// --- v2 multipoint ("Connect to 2 devices"), byte layout proven by GadgetBridge on the WH-ULT900N
	// (SonyProtocolImplV2 commits 8cbc309346, e8520865f3, 5d7b37d1b7) ---
	// The setting lives in a per-model general-settings slot, found by name; the ULT900N uses D1.
	auto fakeV2 = std::make_unique<FakeV2Connector>();
	auto* observedV2 = fakeV2.get();
	observedV2->reply = [](const Buffer& request) -> Buffer {
		if (request == bytes({ 0xd0, 0xd1, 0x01 })) {
			std::string name = "MULTIPOINT_SETTING";
			Buffer response = bytes({ 0xd1, 0xd1, 0x00, 0x00, (int)name.size() });
			response.insert(response.end(), name.begin(), name.end());
			response.push_back(0x00);
			return response;
		}
		if (request == bytes({ 0xd6, 0xd1 })) return bytes({ 0xd7, 0xd1, 0x00, 0x00 }); // 00 = ON (inverted)
		return {};
	};
	BluetoothWrapper bluetoothV2(std::move(fakeV2));
	Headphones ult900n(bluetoothV2);
	ult900n.probeCapabilities();
	ult900n.requestMultipoint();

	require(ult900n.hasMultipointSetting(), "MULTIPOINT_SETTING slot D1 was not found by name");
	require(ult900n.getMultipointEnabled(), "RET d7 d1 00 00 must parse as multipoint ON (enable bit inverted)");
	require(!ult900n.hasSpeakToChat() && !ult900n.hasAdaptiveVolume(),
		"unanswered v2 probes must stay unsupported");

	ult900n.setMultipoint(false);
	require(observedV2->sentPayloads.size() >= 2, "multipoint OFF did not send both frames");
	const auto offState = observedV2->sentPayloads[observedV2->sentPayloads.size() - 2];
	const auto offCommit = observedV2->sentPayloads.back();
	require(offState == Buffer({ (char)0xd8, (char)0xd1, 0x00, 0x01 }),
		"multipoint OFF state frame must be d8 d1 00 01");
	require(offCommit == Buffer({ (char)0x98, 0x00, 0x06, 0x01 }),
		"multipoint apply commit must be the fixed 98 00 06 01");
	require(!ult900n.getMultipointEnabled(), "multipoint OFF was not mirrored locally");

	ult900n.setMultipoint(true);
	const auto onState = observedV2->sentPayloads[observedV2->sentPayloads.size() - 2];
	const auto onCommit = observedV2->sentPayloads.back();
	require(onState == Buffer({ (char)0xd8, (char)0xd1, 0x00, 0x00 }),
		"multipoint ON state frame must be d8 d1 00 00");
	require(onCommit == Buffer({ (char)0x98, 0x00, 0x06, 0x01 }),
		"multipoint ON must reuse the fixed apply commit 98 00 06 01");
	require(ult900n.getMultipointEnabled(), "multipoint ON was not mirrored locally");

	// --- WH-1000XM6 (issue #11): noise control reads via 0x19, the equalizer is the ten-band 0x04 layout.
	// Frames captured on fw 3.1.5 by marconvcm/sony-device-center (#44, #74). ---
	auto fakeXm6 = std::make_unique<FakeV2Connector>();
	auto* observedXm6 = fakeXm6.get();
	observedXm6->reply = [](const Buffer& request) -> Buffer {
		if (request == bytes({ 0x66, 0x17 })) return bytes({ 0x67, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00 });
		if (request == bytes({ 0x66, 0x19 })) return bytes({ 0x67, 0x19, 0x01, 0x01, 0x01, 0x00, 0x0a, 0x00, 0x00 });
		if (request == bytes({ 0x56, 0x04 })) return bytes({ 0x57, 0x04, 0xa0, 0x0a, 6, 6, 6, 6, 6, 6, 6, 6, 6, 12 });
		return {};
	};
	BluetoothWrapper bluetoothXm6(std::move(fakeXm6));
	Headphones xm6(bluetoothXm6);
	xm6.setDeviceName("WH-1000XM6");

	xm6.requestAmbientState();
	require(observedXm6->sent(bytes({ 0x66, 0x19 })) && !observedXm6->sent(bytes({ 0x66, 0x17 })),
		"XM6 noise control must be read via 66 19");
	require(xm6.getAmbientSoundControl() && xm6.getAsmLevel() == 10, "XM6 67 19 reply (Ambient, level 10) was not parsed");

	xm6.requestEqualizer();
	require(xm6.hasEqualizer() && xm6.isTenBandEqualizer(), "XM6 ten-band equalizer was not recognised");
	require(xm6.getEqualizerBandCount() == 10 && xm6.getEqualizerBand(0) == 6 && xm6.getEqualizerBand(9) == 12,
		"XM6 raw ten-band values were not decoded");
	require(xm6.getEqualizerPreset() == EQ_PRESET::MANUAL, "XM6 custom preset byte was not decoded");

	xm6.setEqualizerCustom(5, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 13 });
	require(observedXm6->sentPayloads.back() == bytes({ 0x58, 0x04, 0xa0, 0x0a, 0, 1, 2, 3, 4, 5, 6, 7, 8, 12 }),
		"XM6 custom EQ must be 58 04 a0 0a <10 raw bands clamped to 0..12>, no clear bass");
	xm6.setEqualizerPreset(EQ_PRESET::OFF);
	require(observedXm6->sent(bytes({ 0x58, 0x04, 0x00, 0x00 })), "XM6 preset must use inquired type 04");

	// A standard v2 equalizer reply (no ULT byte) must not be mistaken for the ULT layout.
	{
		auto fakeStd = std::make_unique<FakeV2Connector>();
		auto* std2 = fakeStd.get();
		std2->reply = [](const Buffer& request) -> Buffer {
			if (request == bytes({ 0x56, 0x00 })) return bytes({ 0x57, 0x00, 0xa0, 0x06, 0x0d, 0x08, 0x09, 0x0a, 0x0b, 0x0c });
			return {};
		};
		BluetoothWrapper btStd(std::move(fakeStd));
		Headphones standard(btStd);
		standard.setDeviceName("WH-1000XM5");
		standard.requestEqualizer();
		require(standard.hasEqualizer() && !standard.hasUltMode(), "a standard EQ reply was taken for the ULT layout");
		require(standard.getClearBass() == 3 && standard.getEqualizerBand(0) == -2 && standard.getEqualizerBand(4) == 2,
			"standard EQ reply misread");
		standard.setEqualizerCustom(1, { 1, 1, 1, 1, 1 });
		require(std2->sentPayloads.back() == bytes({ 0x58, 0x00, 0xa0, 0x06, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b }),
			"standard v2 manual EQ write changed");
		expectLogicError([&] { standard.setUltMode(1); }, "ULT must not be sendable to a headset without it");
	}

	// Any other v2 headset that answered 66 17 with zeros must not be read as "Off" either.
	auto fakeZeros = std::make_unique<FakeV2Connector>();
	fakeZeros->reply = [](const Buffer& request) -> Buffer {
		if (request == bytes({ 0x66, 0x17 })) return bytes({ 0x67, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00 });
		return {};
	};
	BluetoothWrapper bluetoothZeros(std::move(fakeZeros));
	Headphones zeros(bluetoothZeros);
	zeros.setDeviceName("WH-1000XM5");
	zeros.setAmbientSoundControl(true);
	zeros.setAsmLevel(7);
	zeros.setFocusOnVoice(false);
	zeros.setChanges();
	zeros.requestAmbientState();
	require(zeros.getAmbientSoundControl() && zeros.getAsmLevel() == 7, "a zeroed 67 17 reply overwrote the state");

	// --- P1 noise control: real-time sync from the headset's own NC/ASM notifications (69 17), the stored
	// ambient level, and the post-write settle window. Frames as captured from a WH-ULT900N (fw 2.1.0). ---
	{
		auto fakeUlt = std::make_unique<FakeV2Connector>();
		auto* ult = fakeUlt.get();
		Buffer deviceState = bytes({ 0x67, 0x17, 0x01, 0x01, 0x00, 0x01, 0x05 });   // NC, voice flag 1, stored level 5
		ult->reply = [&](const Buffer& request) -> Buffer {
			if (request == bytes({ 0x66, 0x17 })) return deviceState;
			return {};
		};
		BluetoothWrapper bt(std::move(fakeUlt));
		Headphones ultWear(bt);
		bt.setNotificationHandler([&](const Buffer& payload, DATA_TYPE) { ultWear.handleNotification(payload); });
		ultWear.setDeviceName("ULT WEAR");

		ultWear.requestAmbientState();
		require(ultWear.getAmbientSoundControl() && ultWear.getAsmLevel() == 0, "ULT WEAR NC reply was not parsed as NC");
		require(ultWear.getAmbientLevel() == 5 && !ultWear.isAmbientMode(), "the stored ambient level reported in NC mode was dropped");
		require(!ultWear.isChanged(), "reading the state must not leave a pending write");

		// Physical button -> Ambient level 12: picked up by the notification pump without any inquiry.
		auto revision = ultWear.getAmbientRevision();
		auto sentBefore = ult->sentPayloads.size();
		ult->notify(bytes({ 0x69, 0x17, 0x01, 0x01, 0x01, 0x00, 0x0c }));
		require(bt.pumpNotifications(0) == 1, "the pump did not read the queued notification");
		require(ultWear.getAsmLevel() == 12 && !ultWear.getFocusOnVoice(), "69 17 notification was not applied");
		require(ultWear.getAmbientRevision() != revision, "a notification must bump the ambient revision");
		require(ult->sentPayloads.size() == sentBefore, "reading a notification must not send any command");
		require(!ultWear.isChanged(), "an adopted notification must not leave a pending write");
		require(bt.pumpNotifications(0) == 0, "the pump must return at once when nothing is waiting");

		// Unrelated notifications (track metadata, other inquired types) are ignored.
		revision = ultWear.getAmbientRevision();
		ult->notify(bytes({ 0xa9, 0x01, 0x02, 0x03, 'a', 'b', 'c' }));
		ult->notify(bytes({ 0x69, 0x15, 0x01, 0x00, 0x00, 0x00, 0x00 }));
		bt.pumpNotifications(0);
		require(ultWear.getAmbientRevision() == revision && ultWear.getAsmLevel() == 12, "an unrelated notification changed the state");

		// A user change that hasn't been sent yet must survive a notification produced before it.
		ultWear.setAmbientSoundControl(false);
		ult->notify(bytes({ 0x69, 0x17, 0x01, 0x01, 0x01, 0x00, 0x0c }));
		bt.pumpNotifications(0);
		require(ultWear.isChanged() && ultWear.getAmbientSoundControl(), "a notification overwrote a pending user change");

		// After the write lands, the headset keeps answering 66 17 with the old mode for a moment: ignore that,
		// but trust the notification it sends once the switch is done.
		ultWear.setChanges();
		require(ult->sentPayloads.back() == bytes({ 0x68, 0x17, 0x01, 0x00, 0x01, 0x00, 0x0c }), "Off write has the wrong layout");
		deviceState = bytes({ 0x67, 0x17, 0x01, 0x01, 0x01, 0x00, 0x0c });
		ultWear.requestAmbientState();
		require(!ultWear.getAmbientSoundControl(), "a stale inquiry reply right after a write reverted the UI");
		ult->notify(bytes({ 0x69, 0x17, 0x01, 0x00, 0x01, 0x00, 0x0c }));
		bt.pumpNotifications(0);
		require(!ultWear.getAmbientSoundControl() && ultWear.getAmbientLevel() == 12, "the post-write notification was not applied");

		// Ambient Sound level 0 is a real setting on v2 (accepted and reported back by the ULT WEAR), not NC.
		ult->notify(bytes({ 0x69, 0x17, 0x01, 0x01, 0x01, 0x00, 0x00 }));
		bt.pumpNotifications(0);
		require(ultWear.isAmbientMode() && ultWear.getAmbientLevel() == 0, "Ambient Sound level 0 was read as Noise Cancelling");
		ultWear.setAmbientLevel(1);
		ultWear.setFocusOnVoice(true);
		ultWear.setChanges();
		require(ult->sentPayloads.back() == bytes({ 0x68, 0x17, 0x01, 0x01, 0x01, 0x01, 0x01 }), "Ambient level 1 + voice write has the wrong layout");
		ultWear.setAmbientLevel(0);
		ultWear.setChanges();
		require(ult->sentPayloads.back() == bytes({ 0x68, 0x17, 0x01, 0x01, 0x01, 0x01, 0x00 }), "Ambient level 0 must be sent as level 0");
		// Switching to NC keeps the stored level and voice flag (the headset keeps them too).
		ultWear.setAmbientLevel(7);
		ultWear.setChanges();
		ultWear.setAmbientMode(false);
		ultWear.setChanges();
		require(ult->sentPayloads.back() == bytes({ 0x68, 0x17, 0x01, 0x01, 0x00, 0x01, 0x07 }), "NC write must carry the stored level and voice flag");
		require(ultWear.getAsmLevel() == 0 && ultWear.getAmbientLevel() == 7, "legacy getAsmLevel() must still read 0 in NC");

		// --- P2: equalizer + ULT on the WH-ULT900N. Layout mapped on the headset (fw 2.1.0): it answers 56 00 with
		// an extra ULT byte, ignores every 58 00 write, and takes 58 03 <preset> <ult> 00 / 58 03 a0 <ult> 06 <bands>.
		ult->reply = [&](const Buffer& request) -> Buffer {
			if (request == bytes({ 0x66, 0x17 })) return deviceState;
			if (request == bytes({ 0x56, 0x00 })) return bytes({ 0x57, 0x00, 0x16, 0x01, 0x06, 0x11, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a });
			return {};
		};
		ultWear.requestEqualizer();
		require(ultWear.hasEqualizer() && ultWear.hasUltMode(), "the ULT equalizer layout was not recognised");
		require(ultWear.getEqualizerPreset() == EQ_PRESET::BASS_BOOST && ultWear.getUltMode() == 1, "preset / ULT byte misread");
		require(ultWear.getClearBass() == 7 && ultWear.getEqualizerBand(0) == 0 && ultWear.getEqualizerBand(4) == 0,
			"ULT layout bands are offset by one byte (clear bass must be +7, 400 Hz 0)");

		auto eqRevision = ultWear.getEqualizerRevision();
		ult->notify(bytes({ 0x59, 0x03, 0x16, 0x02, 0x06, 0x11, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a }));   // ULT button -> ULT 2
		bt.pumpNotifications(0);
		require(ultWear.getUltMode() == 2 && ultWear.getEqualizerRevision() != eqRevision, "ULT button notification was not applied");

		ultWear.setUltMode(0);
		require(ult->sentPayloads.back() == bytes({ 0x58, 0x03, 0x16, 0x00, 0x00 }), "ULT write must be 58 03 <preset> <ult> 00");
		ultWear.setEqualizerPreset(EQ_PRESET::BRIGHT);
		require(ult->sentPayloads.back() == bytes({ 0x58, 0x03, 0x10, 0x00, 0x00 }), "preset write must be 58 03 <preset> <ult> 00");
		ult->notify(bytes({ 0x59, 0x03, 0x10, 0x00, 0x06, 0x09, 0x0a, 0x0f, 0x11, 0x11, 0x13 }));   // Bright's curve, as sent
		bt.pumpNotifications(0);
		require(ultWear.getClearBass() == -1 && ultWear.getEqualizerBand(1) == 5 && ultWear.getEqualizerBand(4) == 9,
			"the preset curve from the notification was not applied");

		ultWear.setEqualizerCustom(3, { -2, -1, 0, 1, 2 }, 1);
		require(ult->sentPayloads.back() == bytes({ 0x58, 0x03, 0xa0, 0x01, 0x06, 0x0d, 0x08, 0x09, 0x0a, 0x0b, 0x0c }),
			"manual write must be 58 03 a0 <ult> 06 <cb+10> <b1..b5+10>");
		require(ultWear.getUltMode() == 1 && ultWear.getEqualizerPreset() == EQ_PRESET::MANUAL, "manual write state not cached");
		ultWear.setEqualizerCustom(0, { 0, 0, 0, 0, 0 });
		require((unsigned char)ult->sentPayloads.back()[3] == 1, "a manual write without a ULT value must keep the current ULT");
		for (const auto& payload : ult->sentPayloads)
			require(!(payload.size() >= 2 && (unsigned char)payload[0] == 0x58 && payload[1] == 0x00),
				"a 58 00 equalizer write was sent to the ULT WEAR, which ignores it");

		// Notifications that arrive during another command's reads are dispatched too.
		ult->notify(bytes({ 0x69, 0x17, 0x01, 0x01, 0x00, 0x01, 0x05 }));
		ultWear.requestAmbientState();   // ignored (settle window), but the queued 69 frame is read on the way
		require(ultWear.getAmbientSoundControl() && ultWear.getAsmLevel() == 0, "a notification read mid-transaction was lost");
	}

	// Malformed inbound frames on the untrusted parser path must throw the recoverable type.
	// 61 (0x3D) is the escape sentry; a lone one at buffer end and one followed by a
	// non-escapable byte are the two unescape rejection paths.
	constexpr char ESCAPE_SENTRY = 61;
	expectRecoverable([&] { CommandSerializer::unpackBtMessage(Buffer{ ESCAPE_SENTRY }); },
		"dangling escape byte did not throw RecoverableException");
	expectRecoverable([&] { CommandSerializer::unpackBtMessage(Buffer{ ESCAPE_SENTRY, 0x00 }); },
		"unexpected escaped byte did not throw RecoverableException");
	expectRecoverable([] { CommandSerializer::unpackBtMessage(Buffer{ 0x00, 0x00, 0x00 }); },
		"under-minimum-size frame did not throw RecoverableException");

	std::cout << "XM4 / multipoint / XM6 protocol tests passed\n";
	return 0;
}
