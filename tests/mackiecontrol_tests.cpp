// SPDX-License-Identifier: GPL-3.0-or-later
// The Mackie Control protocol's devices (#194, docs/features/mackie-control.md): mackieControl.add, .remove, .set and
// .list keep the devices with their ports, and mackieControl.remoteInput lets the messages that come in on their inputs
// drive the mixer's channels in a channel set, the transport and the main mix bus, with the faders, LED rings and
// button LEDs following on the output.
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/volumescale.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	struct TestTrack
	{
		ObjectId track = 0;
		ObjectId channel = 0;
		size_t position = 0; // among the mixer's channels
	};

	TestTrack addTrack(Client& client)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}});
		// A new track comes last, and every track here has a channel.
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>(),
			run(client, "project.get").at("tracks").size() - 1};
	}

	Json message(int status, int channel, int data1, int data2 = 0, const std::string& port = "")
	{
		Json event = {{"status", status}, {"channel", channel}, {"data1", data1}, {"data2", data2}};
		if (!port.empty())
			event["port"] = chordPadPortHash(port);
		return event;
	}

	// One call of mackieControl.remoteInput; with no port on the events, they go to the first device.
	void input(Client& client, const Json& events)
	{
		run(client, "mackieControl.remoteInput", {{"events", events}});
	}

	void inputAt(Client& client, double time, const Json& events)
	{
		run(client, "mackieControl.remoteInput", {{"time", time}, {"events", events}});
	}

	Json list(Client& client)
	{
		return run(client, "mackieControl.list");
	}

	int addDevice(Client& client, const std::string& input = "", const std::string& output = "")
	{
		return run(client, "mackieControl.add", {{"input", input}, {"output", output}})
			.at("devices")
			.back()
			.at("id")
			.get<int>();
	}

	Json parameterOf(Client& client, const TestTrack& track, const std::string& type)
	{
		return run(client, "parameter.get", {{"channel", track.channel}, {"target", {{"type", type}}}}).at("parameter");
	}

	double panOf(Client& client, const TestTrack& track)
	{
		return parameterOf(client, track, "pan").at("value").get<double>();
	}

	double volumeOf(Client& client, const TestTrack& track)
	{
		return parameterOf(client, track, "volume").at("value").get<double>();
	}

	double volumeMin(Client& client, const TestTrack& track)
	{
		return parameterOf(client, track, "volume").at("minimum").get<double>();
	}

	double volumeMax(Client& client, const TestTrack& track)
	{
		return parameterOf(client, track, "volume").at("maximum").get<double>();
	}

	// The channel of the track at this position in the project's track list, as project.get has it.
	Json channelOf(Client& client, size_t position)
	{
		const Json project = run(client, "project.get");
		const ObjectId channel = project.at("tracks").at(position).at("channel").get<ObjectId>();
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each;
		return nullptr;
	}

	using Bytes = std::vector<int>;

	// An engine with the dummy MIDI ports Keys and Lights, and what it sent to Lights.
	struct Device
	{
		Device()
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			backend = dummy.get();
			backend->addLoopback("Keys");
			backend->addLoopback("Lights");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
			midi.push_back(std::move(dummy));
			engine = std::make_unique<Engine>(gnubase::audio::makeBackends(), "", std::move(midi));
			client = std::make_unique<Client>(*engine);
			listen();
		}

		void listen()
		{
			input = backend->openInput("Lights",
				[this](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
				{ received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size); });
		}

		// The messages since the last call. The command that sent them has answered, so they are all there.
		std::vector<Bytes> sent() { return std::exchange(received, {}); }

		gnubase::midi::DummyBackend* backend = nullptr;
		std::vector<Bytes> received; // written on the command thread, read once it has answered
		std::unique_ptr<Engine> engine;
		std::unique_ptr<Client> client;
		std::unique_ptr<gnubase::midi::Input> input;
	};
}

TEST_CASE("mackieControl devices are added, changed, saved and removed", "[unit]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);

		// Defaults: no devices, the channel set at the first channel, nothing selected.
		Json initial = list(client);
		CHECK(initial.at("devices").empty());
		CHECK(initial.at("bank") == 0);
		CHECK(initial.at("selected").is_null());

		const int first = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
		const int second = addDevice(client);
		Json devices = list(client).at("devices");
		CHECK(devices.size() == 2);
		CHECK(devices[0].at("id") == first);
		CHECK(devices[0].at("name") == "Mackie Control 1");
		CHECK(devices[0].at("input") == "dummy/in/Keys");
		CHECK(devices[0].at("output") == "dummy/out/Lights");
		CHECK(devices[0].at("autoSelect") == false);
		CHECK(devices[1].at("id") == second);
		CHECK(devices[1].at("name") == "Mackie Control 2");
		CHECK(devices[1].at("input") == "");

		// A name and Enable Auto Select, and another port, are changed and kept.
		run(client, "mackieControl.set",
			{{"device", first}, {"name", "Main"}, {"input", "dummy/in/Main"}, {"autoSelect", true}});
		devices = list(client).at("devices");
		CHECK(devices[0].at("name") == "Main");
		CHECK(devices[0].at("input") == "dummy/in/Main");
		CHECK(devices[0].at("autoSelect") == true);
		CHECK(devices[1].at("name") == "Mackie Control 2");

		// Refusals: a device that isn't there, a ninth device, a member that isn't there.
		CHECK_THAT(reject(client, "mackieControl.remove", {{"device", 99}}), ContainsSubstring("no device 99"));
		CHECK_THAT(reject(client, "mackieControl.set", {{"device", 99}, {"name", "x"}}), ContainsSubstring("99"));
		for (int index = 0; index < 6; ++index)
			addDevice(client);
		CHECK_THAT(reject(client, "mackieControl.add", Json::object()), ContainsSubstring("at most 8"));
		CHECK(!client.call("mackieControl.set", {{"device", first}, {"noSuchMember", 1}}).ok());

		run(client, "mackieControl.remove", {{"device", second}});
		CHECK(list(client).at("devices").size() == 7);
	}

	// A new engine with the same settings folder has the devices back, without the session state.
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client client(again);
	const Json restored = list(client);
	CHECK(restored.at("devices").size() == 7);
	CHECK(restored.at("devices")[0].at("name") == "Main");
	CHECK(restored.at("devices")[0].at("input") == "dummy/in/Main");
	CHECK(restored.at("devices")[0].at("autoSelect") == true);
	CHECK(restored.at("bank") == 0);
	CHECK(restored.at("selected").is_null());
}

TEST_CASE("the Mackie Control's faders, V-pots and buttons drive the channel set's channels", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	std::vector<TestTrack> tracks;
	tracks.reserve(10);
	for (int index = 0; index < 10; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client);
	Client listener(engine);
	while (listener.poll())
	{
	}

	// A fader (a pitch bend on the strip's channel, 14 bits) sets its channel's volume absolutely.
	input(client, Json::array({message(0xE0, 0, 127, 127)}));
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeMax(client, tracks[0])));
	input(client, Json::array({message(0xE0, 0, 0, 0)}));
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeMin(client, tracks[0])));
	input(client, Json::array({message(0xE0, 0, 0, 64)})); // 8192 of 16383
	CHECK(volumeOf(client, tracks[0]) ==
		Approx(volumeAt(8192.0 / 16383.0, volumeMax(client, tracks[0])))); // on the mixer's fader scale
	input(client, Json::array({message(0xE0, 3, 127, 127)}));
	CHECK(volumeOf(client, tracks[3]) == Approx(volumeMax(client, tracks[3])));
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeAt(8192.0 / 16383.0, volumeMax(client, tracks[0]))));

	// A V-pot (a control change 16 to 23) moves its channel's pan by its clicks.
	CHECK(panOf(client, tracks[0]) == Approx(0.0));
	input(client, Json::array({message(0xB0, 0, 16, 1)}));
	CHECK(panOf(client, tracks[0]) == Approx(2.0 / 64.0));
	input(client, Json::array({message(0xB0, 0, 16, 3)}));
	CHECK(panOf(client, tracks[0]) == Approx(8.0 / 64.0));
	input(client, Json::array({message(0xB0, 0, 16, 65)})); // counter-clockwise
	CHECK(panOf(client, tracks[0]) == Approx(6.0 / 64.0));
	input(client, Json::array({message(0xB0, 0, 17, 65)})); // the other strip's V-pot, counter-clockwise
	CHECK(panOf(client, tracks[1]) == Approx(-2.0 / 64.0));

	// The buttons switch the channel's mute, solo, record arm and listen; their releases do nothing.
	input(client, Json::array({message(0x90, 0, 16, 127), message(0x80, 0, 16, 0)}));
	CHECK(channelOf(client, 0).at("mute") == true);
	input(client, Json::array({message(0x90, 0, 8, 100)}));
	CHECK(channelOf(client, 0).at("solo") == true);
	input(client, Json::array({message(0x90, 0, 0, 100)}));
	CHECK(channelOf(client, 0).at("recordEnable") == true);
	input(client, Json::array({message(0x90, 0, 32, 100)}));
	CHECK(channelOf(client, 0).at("listen") == true);
	input(client, Json::array({message(0x90, 0, 16, 127)}));
	CHECK(channelOf(client, 0).at("mute") == false);

	// SELECT selects the channel, announced for the project window.
	input(client, Json::array({message(0x90, 0, 24 + 2, 127)}));
	CHECK(list(client).at("selected") == 2);
	bool selected = false;
	while (const auto polled = listener.poll())
		if (const auto* event = std::get_if<Event>(&*polled);
			event != nullptr && event->name == "mackieControl.selected")
		{
			selected = true;
			CHECK(event->data.at("track") == tracks[2].track);
		}
	CHECK(selected);

	// The BANK buttons shift the channel set by 8, held at the last channels; with SHIFT, by 1.
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 2); // 10 channels, 8 strips: the last set starts at 2
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 2);
	input(client, Json::array({message(0x90, 0, 46, 127)}));
	CHECK(list(client).at("bank") == 0);
	input(client, Json::array({message(0x90, 0, 70, 127), message(0x90, 0, 47, 127), message(0x80, 0, 70, 0)}));
	CHECK(list(client).at("bank") == 1);
	// The strips now show the channels from there on.
	input(client, Json::array({message(0xE0, 0, 127, 127)}));
	CHECK(volumeOf(client, tracks[1]) == Approx(volumeMax(client, tracks[1])));

	// The master fader (channel 8 of the first device) sets the main mix bus's volume.
	const Json busses = run(client, "project.get").at("busses");
	const auto mainMix =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.at("mainMix").get<bool>(); });
	REQUIRE(mainMix != busses.end());
	input(client, Json::array({message(0xE0, 8, 127, 127)}));
	const Json after = run(client, "project.get").at("busses");
	const auto mainAfter =
		std::find_if(after.begin(), after.end(), [&](const Json& bus) { return bus.at("id") == mainMix->at("id"); });
	CHECK(mainAfter->at("volume").get<double>() == Approx(run(client, "project.get").at("maxVolume").get<double>()));
	input(client, Json::array({message(0xE0, 8, 0, 0)}));
	// A pitch bend on channel 9 is no fader.
	input(client, Json::array({message(0xE0, 9, 127, 127)}));

	// The transport buttons run the transport commands.
	input(client, Json::array({message(0x90, 0, 94, 127)}));
	CHECK(run(client, "transport.get").at("playing") == true);
	input(client, Json::array({message(0x90, 0, 93, 127)}));
	CHECK(run(client, "transport.get").at("playing") == false);
	input(client, Json::array({message(0x90, 0, 95, 127)}));
	CHECK(run(client, "transport.get").at("recording") == true);
	input(client, Json::array({message(0x90, 0, 95, 127)}));
	CHECK(run(client, "transport.get").at("recording") == false);

	// Messages from another port are ignored.
	input(client, Json::array({message(0xE0, 0, 127, 127, "dummy/in/Other")}));
	CHECK(volumeOf(client, tracks[1]) == Approx(volumeMax(client, tracks[1])));

	// A run of messages is one undo step.
	const double volumeBefore = volumeOf(client, tracks[1]);
	const double panBefore = panOf(client, tracks[0]);
	const bool muteBefore = channelOf(client, 0).at("mute").get<bool>();
	const size_t before = run(client, "history.get").at("position").get<size_t>();
	inputAt(client, 1000.0,
		Json::array(
			{message(0xE0, 0, 0, 0), message(0xE0, 1, 127, 127), message(0xB0, 0, 16, 1), message(0x90, 0, 16, 127)}));
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	run(client, "history.undo");
	CHECK(volumeOf(client, tracks[1]) == Approx(volumeBefore));
	CHECK(panOf(client, tracks[0]) == Approx(panBefore));
	CHECK(channelOf(client, 0).at("mute").get<bool>() == muteBefore);
}

TEST_CASE("several Mackie Control devices form one continuous surface", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	std::vector<TestTrack> tracks;
	tracks.reserve(20);
	for (int index = 0; index < 20; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client, "dummy/in/Main");
	addDevice(client, "dummy/in/XT");

	// The second device's strips are the surface's 8 to 15.
	input(client, Json::array({message(0xE0, 0, 127, 127, "dummy/in/XT")}));
	CHECK(volumeOf(client, tracks[8]) == Approx(volumeMax(client, tracks[8])));
	CHECK(volumeOf(client, tracks[0]) == Approx(0.0)); // its fader didn't move
	input(client, Json::array({message(0xE0, 7, 127, 127, "dummy/in/XT")}));
	CHECK(volumeOf(client, tracks[15]) == Approx(volumeMax(client, tracks[15])));
	// The first device's strips are 0 to 7, and a message without a port goes to it.
	input(client, Json::array({message(0xE0, 7, 0, 0, "dummy/in/Main"), message(0xE0, 0, 127, 127)}));
	CHECK(volumeOf(client, tracks[7]) == Approx(volumeMin(client, tracks[7])));
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeMax(client, tracks[0])));
	// The master fader is the first device's only.
	input(client, Json::array({message(0xE0, 8, 0, 0, "dummy/in/XT")}));
	const Json busses = run(client, "project.get").at("busses");
	const auto mainMix =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.at("mainMix").get<bool>(); });
	CHECK(mainMix->at("volume").get<double>() == Approx(0.0)); // unchanged from its default
}

TEST_CASE("the Mackie Control's MIDI input drives the mixer while the engine renders", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.setPort", {{"id", "Keys"}, {"input", true}, {"visible", false}}); // opened all the same
	const auto keys = backend.openOutput("Keys");
	const auto send = [&](uint8_t status, uint8_t channel, uint8_t data1, uint8_t data2)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {static_cast<uint8_t>(status | channel), data1, data2};
		keys->send(message, gnubase::hostTime() - 1000000000);
		run(client, "audio.render", {{"frames", 64}});
	};
	const TestTrack track = addTrack(client);
	const TestTrack other = addTrack(client);
	addDevice(client, "dummy/in/Keys");

	send(0xE0, 0, 127, 127); // the first fader to the top
	CHECK(volumeOf(client, track) == Approx(volumeMax(client, track)));
	send(0xE0, 1, 0, 0); // the second fader down
	CHECK(volumeOf(client, other) == Approx(volumeMin(client, other)));
	send(0x90, 0, 16, 127); // the first strip's MUTE
	CHECK(channelOf(client, 0).at("mute") == true);
	send(0xB0, 0, 16, 1); // the first V-pot a click clockwise
	CHECK(panOf(client, track) == Approx(2.0 / 64.0));

	// With no input on the device, the port's messages stay out of it.
	run(client, "mackieControl.set", {{"device", 1}, {"input", ""}});
	send(0xE0, 0, 0, 0);
	CHECK(volumeOf(client, track) == Approx(volumeMax(client, track)));
}

TEST_CASE("the Mackie Control's output follows the channels: faders, rings and LEDs", "[integration]")
{
	Device device;
	Client& client = *device.client;
	std::vector<TestTrack> tracks;
	tracks.reserve(10);
	for (int index = 0; index < 10; ++index)
		tracks.push_back(addTrack(client));
	const int unit = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");

	// Adding the device with an output sends what every strip shows: the faders, the rings and the LEDs, and the
	// master.
	const auto all = device.sent();
	CHECK(all.size() == (8 + 8 + (8 * 4) + 1));
	const auto has = [&](const Bytes& expected) { return std::find(all.begin(), all.end(), expected) != all.end(); };
	const auto faderOf = [&](const TestTrack& track, int strip)
	{
		// The fader stands where the mixer's fader does, on the volume scale (0 dB at three quarters).
		const double maximum = volumeMax(client, track);
		const int value = static_cast<int>(std::lround(volumePosition(volumeOf(client, track), maximum) * 16383));
		return Bytes{0xE0 | strip, value & 0x7F, value >> 7};
	};
	CHECK(has(faderOf(tracks[0], 0)));
	const double maxVolume = run(client, "project.get").at("maxVolume").get<double>();
	const int master = static_cast<int>(std::lround(volumePosition(0.0, maxVolume) * 16383));
	CHECK(has({0xE8, master & 0x7F, master >> 7})); // the master fader at 0 dB
	CHECK(has({0xB0, 48, 0x40 | 6}));               // the first ring at the center (pan 0), center LED lit
	CHECK(has({0x90, 16, 0}));                      // the first MUTE's LED off

	// A parameter change from anywhere moves the fader, a button's LED follows, only what changed goes out.
	run(client, "parameter.set",
		{{"channel", tracks[2].channel}, {"target", {{"type", "volume"}}}, {"value", -60.0}, {"held", false}});
	const int moved = static_cast<int>(std::lround(volumePosition(-60.0, maxVolume) * 16383));
	const auto afterMove = device.sent();
	CHECK(afterMove.size() == 1);
	CHECK(afterMove.front() == Bytes({0xE2, moved & 0x7F, moved >> 7}));
	run(client, "channel.set", {{"channel", tracks[0].channel}, {"mute", true}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 16, 127}});
	run(client, "channel.set", {{"channel", tracks[0].channel}, {"solo", true}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 8, 127}});
	run(client, "channel.set", {{"channel", tracks[3].channel}, {"recordEnable", true}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 127}});

	// The V-pot's ring follows the pan as a single dot, 1 to 11 around the center.
	run(client, "parameter.set",
		{{"channel", tracks[1].channel}, {"target", {{"type", "pan"}}}, {"value", 1.0}, {"held", false}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 49, 11}});

	// Selecting a channel lights its SELECT, and the channel set's shift sends everything again.
	input(client, Json::array({message(0x90, 0, 24 + 5, 127)}));
	CHECK(list(client).at("selected") == 5);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 24 + 5, 127}});
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 2);
	CHECK(device.sent().size() == (8 + 8 + (8 * 4) + 1)); // the strips show other channels now

	// Reset sends everything again, as after the communication was interrupted.
	run(client, "mackieControl.reset", {{"device", unit}});
	CHECK(device.sent().size() == (8 + 8 + (8 * 4) + 1));

	// A device without an output sends nothing: adding it holds the channel set at the first channels (10
	// channels, 16 strips), and a change of the third channel moves only the first device's fader.
	addDevice(client, "dummy/in/XT");
	CHECK(list(client).at("bank") == 0);
	device.sent(); // what the channel set's change sent
	run(client, "parameter.set",
		{{"channel", tracks[2].channel}, {"target", {{"type", "volume"}}}, {"value", -30.0}, {"held", false}});
	CHECK(device.sent().size() == 1); // only the first device's fader

	// Removing the device stops its feedback.
	run(client, "mackieControl.remove", {{"device", unit}});
	run(client, "parameter.set",
		{{"channel", tracks[2].channel}, {"target", {{"type", "volume"}}}, {"value", -20.0}, {"held", false}});
	CHECK(device.sent().empty());
}

TEST_CASE("a MIDI track's strip on the Mackie Control stays at fader 0 and ring 0", "[integration]")
{
	// Its volume and pan are MIDI controllers (0 to 127), not the channel parameters that the strips show (#3084).
	Device device;
	Client& client = *device.client;
	const TestTrack audio = addTrack(client);
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const auto channel = midi.at("channel").at("id").get<ObjectId>();
	const int unit = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");

	// The MIDI track is the second strip: its fader and its ring among everything that goes out.
	const Bytes fader{0xE1, 0, 0};
	const Bytes ring{0xB0, 49, 0};
	const auto checkStrip = [&](const std::string& when)
	{
		INFO(when);
		const std::vector<Bytes> all = device.sent();
		CHECK(std::count(all.begin(), all.end(), fader) == 1);
		CHECK(std::count(all.begin(), all.end(), ring) == 1);
		// Nor any other value for them.
		CHECK(std::count_if(all.begin(), all.end(), [](const Bytes& sent) { return sent[0] == 0xE1; }) == 1);
		CHECK(std::count_if(
				  all.begin(), all.end(), [](const Bytes& sent) { return sent[0] == 0xB0 && sent[1] == 49; }) == 1);
	};
	checkStrip("without a value");

	// A change of its volume or pan moves neither, and everything sent again shows them at 0, too.
	run(client, "channel.set", {{"channel", channel}, {"midiVolume", 64}});
	CHECK(device.sent().empty());
	run(client, "channel.set", {{"channel", channel}, {"midiPan", 100}});
	CHECK(device.sent().empty());
	run(client, "mackieControl.reset", {{"device", unit}});
	checkStrip("with a volume and a pan");

	// The strip's own fader changes nothing and goes back to 0, next to an audio track's, which stays where it is.
	input(client, Json::array({message(0xE0, 1, 0, 64), message(0xE0, 0, 0, 64)}));
	const std::vector<Bytes> moved = device.sent();
	CHECK(std::count(moved.begin(), moved.end(), fader) == 1);
	CHECK(std::count(moved.begin(), moved.end(), Bytes{0xE0, 0, 64}) == 1);
	CHECK(volumeOf(client, audio) == Approx(volumeAt(8192.0 / 16383.0, volumeMax(client, audio))));
	CHECK(channelOf(client, 1).at("midiVolume") == 64);
	CHECK(channelOf(client, 1).at("midiPan") == 100);
}

TEST_CASE("touching a fader selects its channel when the device has Enable Auto Select", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	std::vector<TestTrack> tracks;
	tracks.reserve(10);
	for (int index = 0; index < 10; ++index)
		tracks.push_back(addTrack(client));
	const int unit = addDevice(client);
	run(client, "mackieControl.set", {{"device", unit}, {"autoSelect", true}});
	Client listener(engine);
	while (listener.poll())
	{
	}

	// Without Enable Auto Select, a touch selects nothing.
	run(client, "mackieControl.set", {{"device", unit}, {"autoSelect", false}});
	input(client, Json::array({message(0x90, 0, 104 + 3, 127)}));
	CHECK(list(client).at("selected").is_null());

	run(client, "mackieControl.set", {{"device", unit}, {"autoSelect", true}});
	input(client, Json::array({message(0x90, 0, 104 + 3, 127), message(0x80, 0, 104 + 3, 0)}));
	CHECK(list(client).at("selected") == 3);
	bool selected = false;
	while (const auto polled = listener.poll())
		if (const auto* event = std::get_if<Event>(&*polled);
			event != nullptr && event->name == "mackieControl.selected")
		{
			selected = true;
			CHECK(event->data.at("track") == tracks[3].track);
		}
	CHECK(selected);

	// The master fader's touch (note 112) selects nothing.
	input(client, Json::array({message(0x90, 0, 112, 127)}));
	CHECK(list(client).at("selected") == 3);
}

TEST_CASE("the Mackie Control echoes the fader messages back, as its servo loop asks", "[integration]")
{
	Device device;
	Client& client = *device.client;
	std::vector<TestTrack> tracks;
	tracks.reserve(2);
	for (int index = 0; index < 2; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	device.sent(); // the initial full send

	const double maximum = run(client, "project.get").at("maxVolume").get<double>();

	// A fader move is sent back with the position the channel really has on the mixer's scale.
	input(client, Json::array({message(0xE0, 0, 0, 64)})); // 8192 of 16383
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeAt(8192.0 / 16383.0, maximum)));
	const int echo = static_cast<int>(std::lround(volumePosition(volumeOf(client, tracks[0]), maximum) * 16383));
	CHECK(device.sent() == std::vector<Bytes>{{0xE0, echo & 0x7F, echo >> 7}});

	// Sent again when the command changed nothing.
	input(client, Json::array({message(0xE0, 0, echo & 0x7F, echo >> 7)}));
	CHECK(device.sent() == std::vector<Bytes>{{0xE0, echo & 0x7F, echo >> 7}});

	// The master fader is echoed too.
	input(client, Json::array({message(0xE0, 8, 127, 127)}));
	CHECK(device.sent() == std::vector<Bytes>{{0xE8, 127, 127}});

	// A fader whose strip has no channel goes back to 0.
	input(client, Json::array({message(0xE0, 5, 127, 127)}));
	CHECK(device.sent() == std::vector<Bytes>{{0xE5, 0, 0}});
}

TEST_CASE("the Mackie Control's SELECT announces every press and follows the project window's selection", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	std::vector<TestTrack> tracks;
	tracks.reserve(6);
	for (int index = 0; index < 6; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client);
	Client listener(engine);
	while (listener.poll())
	{
	}

	const auto announced = [&]
	{
		std::vector<uint64_t> selected;
		while (const auto polled = listener.poll())
			if (const auto* event = std::get_if<Event>(&*polled);
				event != nullptr && event->name == "mackieControl.selected")
				selected.push_back(event->data.at("track").get<uint64_t>());
		return selected;
	};

	// SELECT on strip 1 selects its channel and announces the track.
	input(client, Json::array({message(0x90, 0, 24 + 0, 127)}));
	CHECK(list(client).at("selected") == 0);
	CHECK(announced() == std::vector<uint64_t>{tracks[0].track});

	// The project window selects another track (mackieControl.select, as the app calls it when the track selection
	// changes): the surface follows, without announcing a press.
	run(client, "mackieControl.select", {{"track", tracks[4].track}});
	CHECK(list(client).at("selected") == 4);
	CHECK(announced().empty());

	// SELECT on strip 1 again: the press is announced again, whatever the selection is now.
	input(client, Json::array({message(0x90, 0, 24 + 0, 127)}));
	CHECK(list(client).at("selected") == 0);
	CHECK(announced() == std::vector<uint64_t>{tracks[0].track});

	// A track before the selected one is removed: the selection follows the channel.
	input(client, Json::array({message(0x90, 0, 24 + 2, 127)}));
	CHECK(list(client).at("selected") == 2);
	announced();
	run(client, "track.remove", {{"track", tracks[0].track}});
	CHECK(list(client).at("selected") == 1); // the same channel, one position up

	// An empty project window selection selects nothing; a track that isn't there is refused.
	run(client, "mackieControl.select", {{"track", nullptr}});
	CHECK(list(client).at("selected").is_null());
	CHECK_THAT(reject(client, "mackieControl.select", {{"track", 99}}), ContainsSubstring("no track 99"));
}

TEST_CASE("the Mackie Control's SELECT LED follows its channel", "[integration]")
{
	Device device;
	Client& client = *device.client;
	std::vector<TestTrack> tracks;
	tracks.reserve(4);
	for (int index = 0; index < 4; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	device.sent(); // the initial full send

	// SELECT on strip 2 lights its LED.
	input(client, Json::array({message(0x90, 0, 24 + 2, 127)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 24 + 2, 127}});

	// A track before the selected one is removed: the LED moves with the channel to the strip before, and the
	// strip that now has no channel goes fader 0 and ring 0.
	run(client, "track.remove", {{"track", tracks[0].track}});
	CHECK(list(client).at("selected") == 1);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 24 + 1, 127}, {0x90, 24 + 2, 0}, {0xE3, 0, 0}, {0xB0, 48 + 3, 0}});
}

TEST_CASE("the Mackie Control's channel set is held when channels go away", "[integration]")
{
	Device device;
	Client& client = *device.client;
	std::vector<TestTrack> tracks;
	tracks.reserve(10);
	for (int index = 0; index < 10; ++index)
		tracks.push_back(addTrack(client));
	const int unit = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	device.sent(); // the initial full send

	// Shift to the last channel set: bank 2 of 10 channels and 8 strips.
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 2);
	device.sent();

	// Tracks removed down to 5 channels: the bank stops at the last channels, here 0.
	for (int index = 0; index < 5; ++index)
		run(client, "track.remove", {{"track", tracks[index].track}});
	CHECK(list(client).at("bank") == 0);
	device.sent(); // what the removals sent

	// The strips without a channel show fader 0 and ring 0, as the faders and LEDs do.
	run(client, "mackieControl.reset", {{"device", unit}});
	const auto all = device.sent();
	const auto has = [&](const Bytes& expected) { return std::find(all.begin(), all.end(), expected) != all.end(); };
	CHECK(all.size() == (8 + 8 + (8 * 4) + 1));
	CHECK(has({0xE5, 0, 0}));
	CHECK(has({0xB0, 48 + 5, 0}));
	CHECK(!has({0xB0, 48 + 5, 0x40 | 6}));
}

TEST_CASE("a refused button on a Mackie Control strip loses none of the batch", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "track.add", {{"type", "group"}}); // strip 0: a group channel has no record arm
	std::vector<TestTrack> tracks;
	tracks.reserve(10);
	for (int index = 0; index < 10; ++index)
		tracks.push_back(addTrack(client)); // strips 1 to 8, 11 channels in all
	addDevice(client);
	run(client, "transport.play");

	// REC on the group's strip is refused by channel.set, and loses none of the batch: the fader move before it and
	// the MUTE and STOP after it still apply.
	input(client,
		Json::array({message(0xE0, 1, 127, 127), message(0x90, 0, 0, 127), message(0x90, 0, 16 + 1, 127),
			message(0x90, 0, 93, 127)}));
	CHECK(volumeOf(client, tracks[0]) == Approx(volumeMax(client, tracks[0])));
	CHECK(channelOf(client, 1).at("mute") == true);
	CHECK(channelOf(client, 0).at("recordEnable") == false); // unchanged, and no error
	CHECK(run(client, "transport.get").at("playing") == false);

	// The release of SHIFT after a refused button is taken too: BANK RIGHT now shifts by 8, held at the last
	// channels (11 channels, 8 strips: bank 3), not by 1.
	input(client, Json::array({message(0x90, 0, 70, 127), message(0x90, 0, 0, 127), message(0x80, 0, 70, 0)}));
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 3);
}
