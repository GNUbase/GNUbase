// SPDX-License-Identifier: GPL-3.0-or-later
// The Mackie Control protocol's devices (#194, docs/features/mackie-control.md): mackieControl.add, .remove, .set and
// .list keep the devices with their ports, and mackieControl.remoteInput lets the messages that come in on their inputs
// drive the mixer's channels in a channel set, the transport and the main mix bus, with the faders, LED rings and
// button LEDs following on the output.
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/volumescale.h"
#include "engine/engine.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/commandholds.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

	// The main mix bus's id, as project.get lists the busses.
	ObjectId mainMixBus(Client& client)
	{
		const Json busses = run(client, "project.get").at("busses");
		for (const Json& bus : busses)
			if (bus.at("mainMix") == true)
				return bus.at("id").get<ObjectId>();
		return 0;
	}

	// The lane of a track or of a bus with this target, as automationLane.list lists it, or null.
	Json laneOf(Client& client, ObjectId owner, bool ofTheBus, const Json& target)
	{
		const Json lanes = ofTheBus ? run(client, "automationLane.list", {{"bus", owner}}).at("lanes")
									: run(client, "automationLane.list", {{"track", owner}}).at("lanes");
		for (const Json& each : lanes)
			if (each.at("target") == target)
				return each;
		return {nullptr};
	}

	// Whether a lane's write pass goes on, as automation.get's writingLanes says.
	bool writingLane(Client& client, const Json& lane)
	{
		const Json ids = run(client, "automation.get").at("writingLanes");
		return lane != Json(nullptr) && std::find(ids.begin(), ids.end(), lane.at("id")) != ids.end();
	}

	// A lane's point, in the order of the positions.
	struct WrittenPoint
	{
		int64_t position = 0;
		double value = 0.0;
	};

	std::vector<WrittenPoint> pointsOf(const Json& lane)
	{
		std::vector<WrittenPoint> points;
		if (lane == Json(nullptr))
			return points;
		for (const Json& point : lane.at("points"))
			points.push_back({point.at("position").get<int64_t>(), point.at("value").get<double>()});
		std::sort(points.begin(), points.end(),
			[](const WrittenPoint& a, const WrittenPoint& b) { return a.position < b.position; });
		return points;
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
				{
					const std::scoped_lock lock(receivedMutex);
					received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
				});
		}

		std::vector<Bytes> takeReceived()
		{
			const std::scoped_lock lock(receivedMutex);
			return std::exchange(received, {});
		}

		void clearReceived()
		{
			const std::scoped_lock lock(receivedMutex);
			received.clear();
		}

		// The messages of the strips and the master fader since the last call: the faders, rings and LEDs, without what
		// the master section and the displays show (Screen). The command that sent them has answered, so they are all
		// there.
		std::vector<Bytes> sent()
		{
			std::vector<Bytes> strips = takeReceived();
			strips.erase(std::remove_if(strips.begin(), strips.end(),
							 [](const Bytes& message)
							 {
								 return message[0] == 0xF0 || message[0] == 0xD0 ||
									 (message[0] == 0xB0 && message[1] >= 64) ||
									 (message[0] == 0x90 && message[1] >= 40);
							 }),
				strips.end());
			return strips;
		}

		gnubase::midi::DummyBackend* backend = nullptr;
		std::mutex receivedMutex;
		std::vector<Bytes> received; // guarded by receivedMutex
		std::unique_ptr<Engine> engine;
		std::unique_ptr<Client> client;
		std::unique_ptr<gnubase::midi::Input> input;
	};

	// What a device shows, from every message it got.
	struct Screen
	{
		void take(const std::vector<Bytes>& messages)
		{
			for (const Bytes& message : messages)
				if (message[0] == 0xF0 && message.size() > 6 && message[5] == 0x12)
				{
					// F0 00 00 66 <model> 12 <offset> <text> F7
					for (size_t i = 7; i + 1 < message.size(); ++i)
						text.at(static_cast<size_t>(message[6]) + i - 7) = static_cast<char>(message[i]);
				}
				else if (message[0] == 0x90)
				{
					leds[message[1]] = message[2];
				}
				else if (message[0] == 0xB0 && message[1] >= 64 && message[1] < 74)
				{
					// The digits count from the right; bit 6 is the dot.
					digits.at(static_cast<size_t>(73 - message[1])) =
						static_cast<char>((message[2] & 0x3F) == 0x20 ? ' ' : (message[2] & 0x0F) + '0');
				}
				else if (message[0] == 0xB0)
				{
					rings[message[1] - 48] = message[2];
				}
		}
		std::string upper() const { return text.substr(0, 56); }
		std::string lower() const { return text.substr(56); }
		std::string upperCell(size_t strip) const { return text.substr(strip * 7, 7); }

		std::string text = std::string(112, '#');
		std::string digits = std::string(10, '#');
		std::map<int, int> leds;
		std::map<int, int> rings;
	};

	// A device with a main unit connected, whose screen follows it.
	struct Unit : Device
	{
		explicit Unit(int tracks)
		{
			for (int index = 0; index < tracks; ++index)
				channels.push_back(addTrack(*client));
			run(*client, "track.set", {{"track", channels.front().track}, {"name", "Drums 01"}});
			id = addDevice(*client, "dummy/in/Keys", "dummy/out/Lights");
			// After the device's first meter mode it ignores its display for 600 ms: the first refresh starts the
			// hold and the second sends the text again.
			run(*client, "mackieControl.refresh", {{"time", 0.0}});
			run(*client, "mackieControl.refresh", {{"time", 600.0}});
		}

		const Screen& look()
		{
			screen.take(takeReceived());
			return screen;
		}
		void press(std::initializer_list<int> notes, double time = 0.0)
		{
			Json events = Json::array();
			for (const int note : notes)
				events.push_back(message(0x90, 0, note, 127));
			for (const int note : notes)
				events.push_back(message(0x80, 0, note, 0));
			inputAt(*client, time, events);
		}
		void turn(int strip, int clicks, double time = 0.0)
		{
			inputAt(*client, time, Json::array({message(0xB0, 0, 16 + strip, clicks < 0 ? 0x40 - clicks : clicks)}));
		}
		double value(size_t track, const Json& target)
		{
			return run(*client, "parameter.get", {{"channel", channels.at(track).channel}, {"target", target}})
				.at("parameter")
				.at("value")
				.get<double>();
		}

		std::vector<TestTrack> channels;
		Screen screen;
		int id = 0;
	};

	constexpr int g_shift = 83; // the note of SHIFT

	Json strip(int parameter)
	{
		return {{"type", "strip"}, {"parameter", parameter}};
	}

	Json sendOf(const char* type, int number)
	{
		return {{"type", type}, {"number", number}};
	}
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

	// The buttons switch the channel's mute, solo, record arm and monitoring; their releases do nothing.
	input(client, Json::array({message(0x90, 0, 16, 127), message(0x80, 0, 16, 0)}));
	CHECK(channelOf(client, 0).at("mute") == true);
	input(client, Json::array({message(0x90, 0, 8, 100)}));
	CHECK(channelOf(client, 0).at("solo") == true);
	input(client, Json::array({message(0x90, 0, 0, 100)}));
	CHECK(channelOf(client, 0).at("recordEnable") == true);
	input(client, Json::array({message(0x90, 0, 32, 100)}));
	CHECK(channelOf(client, 0).at("monitor") == true);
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
	input(client, Json::array({message(0x90, 0, 83, 127), message(0x90, 0, 47, 127), message(0x80, 0, 83, 0)}));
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
	input(client, Json::array({message(0x90, 0, 83, 127), message(0x90, 0, 0, 127), message(0x80, 0, 83, 0)}));
	input(client, Json::array({message(0x90, 0, 47, 127)}));
	CHECK(list(client).at("bank") == 3);
}

TEST_CASE("a refused route on a Mackie Control strip loses none of the batch", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	// Strip 0 is a group's channel, which has no input; strip 1 an audio track's, and strip 2 another group's.
	run(client, "track.add", {{"type", "group"}});
	const TestTrack track = addTrack(client);
	run(client, "track.add", {{"type", "group"}});
	addDevice(client);

	// FIRST and twice CHANNEL RIGHT: the input bus page. A turn on the group's V-pot there, a fader move and the
	// audio track's MUTE in one call: the turn changes nothing, and neither of the other two is lost.
	input(client, Json::array({message(0x90, 0, 40, 127), message(0x90, 0, 49, 127), message(0x90, 0, 49, 127)}));
	input(client, Json::array({message(0xE0, 1, 127, 127), message(0xB0, 0, 16, 8), message(0x90, 0, 17, 127)}));
	CHECK(volumeOf(client, track) == Approx(volumeMax(client, track)));
	CHECK(channelOf(client, 1).at("mute") == true);
	CHECK(channelOf(client, 0).at("input") == 0);

	// A channel that went away, and two routes that together make a loop, are skipped as the description says, and
	// the MUTE after them still applies.
	const ObjectId first = channelOf(client, 0).at("id").get<ObjectId>();
	const ObjectId second = channelOf(client, 2).at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", first}, {"output", second}});
	const Json applied = run(client, "mackieControl.setChannels",
		{{"changes",
			Json::array({{{"channel", 999999}, {"route", "output"}, {"destination", 0}},
				{{"channel", second}, {"route", "output"}, {"destination", first}},
				{{"channel", track.channel}, {"state", "mute"}, {"value", false}}})}});
	CHECK(applied.at("applied") == 1);
	CHECK(channelOf(client, 1).at("mute") == false);
	CHECK(channelOf(client, 2).at("output") != first);
}

TEST_CASE("a linked send's pan on a Mackie Control strip loses none of the batch", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	addTrack(client);
	const TestTrack second = addTrack(client);
	addDevice(client);
	// Its first send follows its channel's pan, as audio.linkSendPanners gives new tracks.
	run(client, "channel.set",
		{{"channel", second.channel}, {"sends", Json::array({{{"send", 1}, {"linkPan", true}}})}});
	REQUIRE(channelOf(client, 1).at("sends").at(0).at("linkPan") == true);

	// SHIFT and LAST, then three times CHANNEL RIGHT: the pan of a send of each channel. Its V-pot does nothing
	// there, and the fader move and the other strip's MUTE of the same call still apply.
	input(client,
		Json::array({message(0x90, 0, g_shift, 127), message(0x90, 0, 41, 127), message(0x80, 0, g_shift, 0),
			message(0x90, 0, 49, 127), message(0x90, 0, 49, 127), message(0x90, 0, 49, 127)}));
	REQUIRE(list(client).at("page") == 3);
	input(client, Json::array({message(0xE0, 1, 127, 127), message(0xB0, 1, 17, 8), message(0x90, 0, 16, 127)}));
	CHECK(volumeOf(client, second) == Approx(volumeMax(client, second)));
	CHECK(channelOf(client, 0).at("mute") == true);
	CHECK(channelOf(client, 1).at("sends").at(0).at("pan") == 0.0);
}

TEST_CASE("a Mackie Control V-pot steps past a destination that a direct routing slot has", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const Json taken = run(client, "track.add", {{"type", "group"}});
	const ObjectId takenChannel = taken.at("channel").at("id").get<ObjectId>();
	run(client, "track.set", {{"track", taken.at("track").at("id")}, {"name", "Taken"}});
	const Json free = run(client, "track.add", {{"type", "group"}});
	const ObjectId freeChannel = free.at("channel").at("id").get<ObjectId>();
	run(client, "track.set", {{"track", free.at("track").at("id")}, {"name", "Free"}});
	// The second direct routing slot already plays into the first group, which channel.set refuses to repeat.
	run(client, "channel.set",
		{{"channel", track.channel},
			{"directRouting", {{"routes", Json::array({{{"slot", 2}, {"destination", takenChannel}}})}}}});
	addDevice(client);

	// FIRST: the output busses. Three clicks to the right reach the second group: the one a slot has is no choice,
	// so that the V-pot goes past it.
	input(client,
		Json::array(
			{message(0x90, 0, 40, 127), message(0xB0, 0, 16, 1), message(0xB0, 0, 16, 1), message(0xB0, 0, 16, 1)}));
	CHECK(channelOf(client, 0).at("output") == freeChannel);
	// And the output it plays into now is one of the choices, which holds.
	CHECK(channelOf(client, 0).at("directRouting").at("routes").at(1).at("destination") == takenChannel);
	CHECK(list(client).at("page") == 0);
}

TEST_CASE("with FLIP, a Mackie Control fader stands at a send's pan and at its destination", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "cue.add", {{"name", "Cue A"}});
	std::vector<ObjectId> groups;
	for (const char* name : {"Group 01", "Group 02"})
	{
		const Json group = run(client, "track.add", {{"type", "group"}});
		run(client, "track.set", {{"track", group.at("track").at("id")}, {"name", name}});
		groups.push_back(group.at("channel").at("id").get<ObjectId>());
	}
	const double maximum = run(client, "project.get").at("maxVolume").get<double>();
	const auto send = [&](size_t track) { return channelOf(client, track).at("sends").at(0); };

	// SHIFT and LAST, then three times CHANNEL RIGHT: the pan of a send of each channel. With FLIP the fader
	// controls it, and stands where the pan is.
	unit.press({g_shift, 41});
	unit.press({49});
	unit.press({49});
	unit.press({49});
	unit.press({50});
	unit.look();
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 0, 0, 0)})); // the bottom: the pan to the left
	CHECK(send(0).at("pan") == Approx(-1.0));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE0, 0, 0}});

	// The bus destination is the next page: the middle of the fader is the first of the two groups, and the fader
	// stands there, half way between none and the last group.
	unit.press({49});
	unit.look();
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 0, 0, 64)}));
	CHECK(send(0).at("destination") == groups.at(0));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE0, 0, 0x40}});

	// SHIFT and SENDS: a cue send of each channel, whose level and panning the fader controls with FLIP too.
	unit.press({g_shift, 76});
	CHECK(list(client).at("mode") == "cueSends");
	unit.look();
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 0, 0, 64)}));
	const double level = channelOf(client, 0).at("cueSends").at(0).at("level").get<double>();
	constexpr int range = 16383; // the faders' 14-bit range
	const int at = static_cast<int>(std::lround(volumePosition(level, maximum) * range));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE0, at & 0x7F, at >> 7}});
	unit.press({49});
	unit.press({49});
	unit.press({49}); // the pan
	unit.look();
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 0, 127, 127)}));
	CHECK(channelOf(client, 0).at("cueSends").at(0).at("pan") == Approx(1.0));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE0, 127, 127}});
}

TEST_CASE("two V-pot clicks of a Mackie Control choice in one call move two places", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	std::vector<ObjectId> groups;
	for (const char* name : {"Group 01", "Group 02"})
	{
		const Json group = run(client, "track.add", {{"type", "group"}});
		run(client, "track.set", {{"track", group.at("track").at("id")}, {"name", name}});
		groups.push_back(group.at("channel").at("id").get<ObjectId>());
	}

	// FIRST: the output busses, of which the channel plays into the main mix. Two clicks to the right in one call
	// pass both groups, so that the second counts from where the first left the choice.
	unit.press({40});
	const ObjectId before = channelOf(client, 0).at("output").get<ObjectId>();
	REQUIRE(before != groups.at(0));
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 16, 1), message(0xB0, 0, 16, 1)}));
	CHECK(channelOf(client, 0).at("output") == groups.at(1));
	// And back the same way in one call.
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 16, 0x40 | 2), message(0xB0, 0, 16, 0x40 | 1)}));
	CHECK(channelOf(client, 0).at("output") == before);
}

TEST_CASE("the Mackie Control's input bus page offers the output busses", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	const Json busses = run(client, "project.get").at("busses");
	const ObjectId input = busses[0].at("id").get<ObjectId>();
	const ObjectId output = busses[1].at("id").get<ObjectId>();
	const ObjectId channel = unit.channels[0].channel;
	const auto recorded = [&] { return channelOf(client, 0).at("input").get<ObjectId>(); };

	// A track that records what an output bus plays (reference manual pp. 472-473): its V-pot turns on from there,
	// and its ring shows where it is.
	run(client, "channel.set", {{"channel", channel}, {"output", 0}, {"input", output}});
	unit.press({40});
	unit.press({49});
	unit.press({49});
	CHECK(unit.look().rings.at(0) != 0);
	unit.turn(0, -1);
	CHECK(recorded() == input);
	unit.turn(0, 1);
	CHECK(recorded() == output);
	CHECK_THAT(unit.look().upperCell(0), ContainsSubstring("Stereo"));

	// A destination that the choices don't have, such as a child bus, shows its name; a click to the right goes on
	// to the first destination and one to the left back to none.
	const ObjectId child = run(client, "bus.add",
		{{"direction", "input"}, {"name", "Child 01"}, {"channels", 1}, {"parent", input},
			{"parentChannels", Json::array({0})}})
							   .at("bus")
							   .at("id")
							   .get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"input", child}});
	CHECK(unit.look().upperCell(0) == "Child01");
	CHECK(unit.look().rings.at(0) == 0);
	unit.turn(0, 1);
	CHECK(recorded() == input);
	run(client, "channel.set", {{"channel", channel}, {"input", child}});
	unit.turn(0, -1);
	CHECK(recorded() == 0);
}

TEST_CASE("mackieControl.setChannels refuses a change without what its setting needs", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const Json group = run(client, "track.add", {{"type", "group"}});
	const ObjectId groupChannel = group.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set",
		{{"channel", track.channel}, {"sends", Json::array({{{"send", 1}, {"destination", groupChannel}}})}});

	// A send's panning needs its mode and amount, and its destination the destination; a route needs its own, so
	// that a forgotten one doesn't silently disconnect the channel.
	const std::string refused = "a change has";
	CHECK_THAT(reject(client, "mackieControl.setChannels",
				   {{"changes", Json::array({{{"channel", track.channel}, {"send", 1}, {"setting", "pan"}}})}}),
		ContainsSubstring(refused));
	CHECK_THAT(
		reject(client, "mackieControl.setChannels",
			{{"changes", Json::array({{{"channel", track.channel}, {"send", 1}, {"setting", "pan"}, {"amount", 4}}})}}),
		ContainsSubstring(refused));
	CHECK_THAT(reject(client, "mackieControl.setChannels",
				   {{"changes", Json::array({{{"channel", track.channel}, {"send", 1}, {"setting", "destination"}}})}}),
		ContainsSubstring(refused));
	CHECK_THAT(reject(client, "mackieControl.setChannels",
				   {{"changes", Json::array({{{"channel", track.channel}, {"route", "output"}}})}}),
		ContainsSubstring(refused));
	CHECK(channelOf(client, 0).at("sends").at(0).at("destination") == groupChannel);
	// With what they need, they apply.
	CHECK(run(client, "mackieControl.setChannels",
			  {{"changes",
				  Json::array({{{"channel", track.channel}, {"send", 1}, {"setting", "pan"}, {"mode", "absolute"},
								   {"amount", 0.75}},
					  {{"channel", track.channel}, {"route", "output"}, {"destination", 0}}})}})
			  .at("applied") == 2);
	CHECK(channelOf(client, 0).at("sends").at(0).at("pan") == Approx(0.5));
	CHECK(channelOf(client, 0).at("output") == 0);
}

TEST_CASE("the Mackie Control's displays show the page, the channels and a moved V-pot's value", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	CHECK(unit.look().upper() == "Pan              Left-Right                   Page:01/02");
	// Names are shortened so that their numbers stay.
	const std::string second = run(client, "project.get").at("tracks").at(1).at("name").get<std::string>();
	CHECK(unit.look().lower().substr(0, 7) == "Drum01 ");
	CHECK(unit.look().lower().at(7) == second.front());
	CHECK(unit.look().lower().substr(14) == std::string(42, ' '));

	// A V-pot that moves shows its value for two seconds.
	unit.turn(1, 32, 1000.0);
	CHECK(unit.value(1, {{"type", "pan"}}) == Approx(1.0));
	CHECK_THAT(unit.look().upperCell(1), ContainsSubstring("1"));
	CHECK(unit.look().upperCell(0) == "Pan    ");
	run(client, "mackieControl.refresh", {{"time", 2900.0}});
	CHECK_THAT(unit.look().upperCell(1), ContainsSubstring("1"));
	run(client, "mackieControl.refresh", {{"time", 3000.0}});
	CHECK(unit.look().upper() == "Pan              Left-Right                   Page:01/02");

	// NAME/VALUE shows all of them until it is pressed again.
	unit.press({52});
	CHECK_THAT(unit.look().upperCell(0), ContainsSubstring("0"));
	CHECK_THAT(unit.look().upperCell(1), ContainsSubstring("1"));
	CHECK(unit.look().upperCell(2) == "       ");
	unit.press({52});
	CHECK(unit.look().upperCell(0) == "Pan    ");

	// Reset sends the whole display again, after the meter modes it sends again make the text wait once more.
	unit.screen = {};
	run(client, "mackieControl.reset", {{"device", unit.id}});
	run(client, "mackieControl.refresh", {{"time", 3500.0}});
	unit.look();
	run(client, "mackieControl.refresh", {{"time", 4100.0}});
	CHECK(unit.look().upper() == "Pan              Left-Right                   Page:01/02");

	// An extender's display goes on with the next strips, under its own model number, and has no time display.
	run(client, "mackieControl.set", {{"device", unit.id}, {"output", ""}});
	unit.clearReceived();
	addDevice(client, "dummy/in/XT", "dummy/out/Lights");
	const std::vector<Bytes> extender = unit.takeReceived();
	CHECK(std::all_of(extender.begin(), extender.end(),
		[](const Bytes& message) { return message[0] != 0xF0 || message[4] == 0x15; }));
	CHECK(std::none_of(
		extender.begin(), extender.end(), [](const Bytes& message) { return message[0] == 0xB0 && message[1] >= 64; }));
}

TEST_CASE("the Mackie Control's V-pots set the sends of the selected channel and of the channel set", "[integration]")
{
	Unit unit(3);
	Client& client = *unit.client;
	run(client, "mackieControl.select", {{"track", unit.channels[1].track}});

	// LAST: the selected channel's sends, their levels on page 1, their switches on page 2, pre-fader on page 3 and
	// where they go on page 4.
	unit.press({41});
	CHECK(list(client).at("mode") == "sends");
	CHECK(unit.look().upper().substr(0, 14) == "Level 1Level 2");
	CHECK(unit.look().lower().substr(0, 7) == "FX Send");
	CHECK(unit.look().lower().substr(46) == "Page:01/08");
	CHECK(unit.look().leds.at(41) == 127);
	CHECK(unit.look().leds.at(42) == 0);
	const double before = unit.value(1, sendOf("sendLevel", 2));
	unit.turn(1, -4);
	CHECK(unit.value(1, sendOf("sendLevel", 2)) < before);
	CHECK(unit.value(1, sendOf("sendLevel", 1)) == Approx(before));
	unit.press({49});
	CHECK(list(client).at("page") == 1);
	unit.turn(1, 1);
	CHECK(unit.value(1, sendOf("sendOn", 2)) == 1.0);
	CHECK(unit.look().rings.at(1) == (0x20 | 11));
	unit.turn(1, -1);
	CHECK(unit.value(1, sendOf("sendOn", 2)) == 0.0);
	unit.press({49});
	unit.turn(0, 1);
	CHECK(unit.value(1, sendOf("sendPreFader", 1)) == 1.0);
	// SHIFT and the CHANNEL buttons go to the last and the first page, which hold.
	unit.press({g_shift, 49});
	CHECK(list(client).at("page") == 7);
	unit.press({49});
	CHECK(list(client).at("page") == 7);
	unit.press({g_shift, 48});
	CHECK(list(client).at("page") == 0);

	// SHIFT and LAST: one send of each channel, the next one with each further press.
	unit.press({g_shift, 41});
	CHECK(list(client).at("mode") == "channelSends");
	CHECK(unit.look().leds.at(41) == 1); // it blinks
	unit.press({g_shift, 41});
	CHECK(list(client).at("item") == 1);
	CHECK(unit.look().upper() == "FX Send2         Level                        Page:01/06");
	unit.turn(2, -8);
	CHECK(unit.value(2, sendOf("sendLevel", 2)) < before);
	CHECK(unit.value(0, sendOf("sendLevel", 2)) == Approx(before));
}

TEST_CASE("the Mackie Control's V-pots set the equalizer, the strip and the routing", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "mackieControl.select", {{"track", unit.channels[0].track}});

	// EQ: frequency and gain, and after a push the quality and the switch.
	unit.press({44});
	CHECK(unit.look().upper() == "EQ1FreqEQ1GainEQ2FreqEQ2GainEQ3FreqEQ3GainEQ4FreqEQ4Gain");
	CHECK(unit.look().lower() == "EQ               Drums 01                     Page:01/01");
	const double frequency = unit.value(0, strip(13));
	unit.turn(0, 8);
	// Logarithmic: as many octaves up from everywhere.
	const Json described =
		run(client, "parameter.get", {{"channel", unit.channels[0].channel}, {"target", strip(13)}}).at("parameter");
	const double octaves = described.at("maximum").get<double>() / described.at("minimum").get<double>();
	CHECK(unit.value(0, strip(13)) == Approx(frequency * std::pow(octaves, 8.0 / 64.0)));
	unit.turn(1, 8);
	CHECK(unit.value(0, strip(14)) == Approx(6.0)); // of 48 dB
	unit.press({32 + 1});
	CHECK(unit.look().upperCell(1) == "EQ1 On ");
	unit.turn(1, 1);
	CHECK(unit.value(0, strip(11)) == 1.0);
	CHECK(unit.value(0, strip(14)) == Approx(6.0));
	unit.press({32 + 1});
	CHECK(unit.look().upperCell(1) == "EQ1Gain");

	// SHIFT and EQ: the same on two pages.
	unit.press({g_shift, 44});
	unit.press({49});
	CHECK(unit.look().upperCell(1) == "EQ1 On ");
	CHECK(unit.look().lower().substr(46) == "Page:02/02");

	// DYN/FX/AUX: V-pot 1 selects the module, V-pot 2 switches it, and its parameters are on page 2.
	unit.press({45});
	CHECK(unit.look().upper().substr(0, 18) == " Gate    Off  Gate");
	unit.turn(0, 3);
	CHECK(list(client).at("item") == 1);
	CHECK(unit.look().upper().substr(14, 10) == "Compressor");
	unit.turn(1, 1);
	CHECK(unit.value(0, strip(60)) == 1.0);
	unit.press({49});
	CHECK(unit.look().upperCell(0) == "Thresho");
	CHECK(unit.look().lower().substr(0, 10) == "Compressor");
	const double threshold = unit.value(0, strip(61));
	unit.turn(0, -8);
	CHECK(unit.value(0, strip(61)) < threshold);
	// The compressor's type is on V-pot 6 and the limiter's on V-pot 3 whatever the type, and behind the settings that
	// the standard compressor and the brickwall limiter had first, so that those stay on their V-pots.
	const auto turned = [&unit, &client](int pot, int parameter)
	{
		const Json before =
			run(client, "parameter.get", {{"channel", unit.channels[0].channel}, {"target", strip(parameter)}})
				.at("parameter");
		unit.turn(pot, before.at("value") == before.at("maximum") ? -8 : 8);
		return unit.value(0, strip(parameter)) != before.at("value").get<double>();
	};
	const auto choose = [&unit, &client](const char* module, const char* type)
	{ run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"strip", {{module, {{"type", type}}}}}}); };
	// Turns each parameter's V-pot, from the first on the page on.
	const auto page = [&turned](const std::vector<int>& parameters)
	{
		for (size_t pot = 0; pot < parameters.size(); ++pot)
		{
			INFO("parameter " << parameters[pot]);
			CHECK(turned(static_cast<int>(pot), parameters[pot]));
		}
	};
	page({61, 62, 63, 64, 65});
	CHECK(turned(5, 66));
	// The tube compressor's settings (#3423), with the type where it was, and its side-chain switch at the end.
	choose("compressor", "tube");
	page({160, 161, 162, 163, 164});
	CHECK(turned(5, 66));
	choose("compressor", "tube");
	unit.press({49});
	CHECK(turned(7, 111));
	unit.press({48});
	choose("compressor", "vintage");
	page({180, 181, 182, 183, 184});
	CHECK(unit.look().upperCell(5) == " Type  ");
	CHECK(turned(6, 185));
	unit.press({48});
	unit.turn(0, 3);
	CHECK(list(client).at("item") == 2);
	unit.press({49});
	page({71, 72});
	CHECK(unit.look().upperCell(2) == " Type  ");
	CHECK(turned(3, 78));
	CHECK(unit.look().upperCell(4) == "       ");
	choose("limiter", "maximizer");
	page({74, 75});
	CHECK(turned(3, 76));
	CHECK(turned(4, 77));
	CHECK(turned(6, 150));
	CHECK(turned(7, 151));
	choose("limiter", "standard");
	page({152, 153});
	CHECK(turned(3, 154));
	CHECK(turned(4, 155));
	CHECK(turned(2, 73));
	// The gate's page ends with its side-chain switch.
	unit.press({48});
	unit.turn(0, -3);
	unit.turn(0, -3);
	CHECK(list(client).at("item") == 0);
	unit.press({49, 49});
	CHECK(turned(1, 110));

	// FIRST: the channels' output and input busses, their monitoring, input gain and phase.
	unit.press({40});
	CHECK(unit.look().upper().substr(17, 10) == "Output Bus");
	CHECK(unit.look().upper().substr(46) == "Page:01/05");
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 7) == "Monitor");
	unit.turn(1, 1);
	CHECK(channelOf(client, 1).at("monitor") == true);
	unit.turn(1, -1);
	CHECK(channelOf(client, 1).at("monitor") == false);
	unit.press({49});
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 10) == "Input Gain");
	unit.turn(1, 8);
	CHECK(unit.value(1, strip(0)) > 0.0);
}

TEST_CASE("the Mackie Control's V-pots set plugins, instruments and quick controls", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	const ObjectId channel = unit.channels[0].channel;
	const auto insert = [&](ObjectId on, const char* plugin)
	{ return run(client, "plugin.insert", {{"channel", on}, {"plugin", plugin}}).at("slot").at("id").get<ObjectId>(); };
	insert(channel, "builtin:eq");
	const ObjectId compressor = insert(channel, "builtin:compressor");
	run(client, "mackieControl.select", {{"track", unit.channels[0].track}});

	// PLUG-INS: V-pot 1 selects the slot, V-pot 2 switches it off and on, and its parameters are on the next pages.
	unit.press({43});
	CHECK(unit.look().upper().substr(0, 14) == " IFX 1   On   ");
	CHECK(unit.look().lower().substr(0, 25) == "Inserts          Drums 01");
	unit.turn(0, 1);
	unit.turn(0, 1); // held at the last one
	CHECK(list(client).at("item") == 1);
	CHECK(unit.look().upper().substr(14, 10) == "Compressor");
	unit.turn(1, -1);
	CHECK(run(client, "plugin.get", {{"slot", compressor}}).at("slot").at("active") == false);
	CHECK(unit.look().upperCell(1) == "  Off  ");
	unit.turn(1, 1);
	CHECK(run(client, "plugin.get", {{"slot", compressor}}).at("slot").at("active") == true);
	unit.press({49});
	Json first;
	const Json listed = run(client, "parameter.list", {{"channel", channel}});
	for (const Json& parameter : listed.at("parameters"))
		if (first.is_null() && parameter.at("target").value("slot", ObjectId{0}) == compressor)
			first = parameter;
	REQUIRE(!first.is_null());
	unit.turn(0, first.at("value") == first.at("maximum") ? -8 : 8);
	CHECK(unit.value(0, first.at("target")) != first.at("value").get<double>());

	// MASTER: the main mix's inserts.
	const Json busses = run(client, "project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.at("mainMix").get<bool>(); });
	const ObjectId bus = main->at("id").get<ObjectId>();
	const ObjectId limiter = insert(bus, "builtin:limiter");
	unit.press({81});
	CHECK(unit.look().upper().substr(0, 21) == " MFX 1   On   Limiter");
	unit.press({49});
	const Json all = run(client, "parameter.list", {{"channel", bus}}).at("parameters");
	REQUIRE(all.front().at("target").at("slot") == limiter);
	unit.turn(0, all.front().at("value") == all.front().at("maximum") ? -8 : 8);
	CHECK(run(client, "parameter.get", {{"channel", bus}, {"target", all.front().at("target")}})
			  .at("parameter")
			  .at("value") != all.front().at("value"));

	// SENDS: the first insert of the effect channel that V-pot 1 selects, none here at first.
	unit.press({76});
	CHECK(unit.look().upper().substr(14, 10) == "Not Loaded");
	insert(run(client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>(), "builtin:eq");
	const ObjectId effect = run(client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId dynamics = insert(effect, "builtin:compressor");
	unit.turn(0, 1);
	CHECK(list(client).at("item") == 1);
	CHECK(unit.look().upper().substr(14, 10) == "Compressor");
	unit.turn(1, -1);
	CHECK(run(client, "plugin.get", {{"slot", dynamics}}).at("slot").at("active") == false);
	unit.press({49});
	Json its;
	const Json effectParameters = run(client, "parameter.list", {{"channel", effect}});
	for (const Json& parameter : effectParameters.at("parameters"))
		if (its.is_null() && parameter.at("target").value("slot", ObjectId{0}) == dynamics)
			its = parameter;
	REQUIRE(!its.is_null());
	unit.turn(0, its.at("value") == its.at("maximum") ? -8 : 8);
	CHECK(
		run(client, "parameter.get", {{"channel", effect}, {"target", its.at("target")}}).at("parameter").at("value") !=
		its.at("value"));

	// INSTRUMENT: the selected channel's instrument; with SHIFT, any instrument.
	const Json added = run(client, "track.add", {{"type", "instrument"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId player = added.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", player}, {"instrument", "testSynth"}});
	unit.press({80});
	CHECK(unit.look().upper().substr(14, 10) == "Not Loaded");
	unit.press({g_shift, 80});
	CHECK(list(client).at("mode") == "instruments");
	unit.press({49});
	const auto instrument = [&](size_t index)
	{
		std::vector<Json> found;
		const Json listedThere = run(client, "parameter.list", {{"channel", player}});
		for (const Json& parameter : listedThere.at("parameters"))
			if (parameter.at("target").at("type") == "instrument")
				found.push_back(parameter);
		return found.at(index);
	};
	const Json old = instrument(0);
	unit.turn(0, old.at("value") == old.at("maximum") ? -8 : 8);
	CHECK(instrument(0).at("value") != old.at("value"));

	// SHIFT and MASTER: the selected track's quick controls.
	run(client, "quickControl.assign", {{"track", track}, {"slot", 2}, {"target", {{"type", "pan"}}}});
	run(client, "mackieControl.select", {{"track", track}});
	unit.press({g_shift, 81});
	CHECK(list(client).at("mode") == "quickControls");
	CHECK(unit.look().upperCell(2) == "  Pan  ");
	CHECK(unit.look().leds.at(81) == 1);
	unit.turn(2, 16);
	CHECK(run(client, "parameter.get", {{"channel", player}, {"target", {{"type", "pan"}}}})
			  .at("parameter")
			  .at("value") == Approx(0.5));
	unit.turn(3, 16); // an empty slot
}

TEST_CASE("the Mackie Control's FLIP switches the faders and the V-pots, and MOTORS holds the faders", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	unit.press({50});
	CHECK(list(client).at("flip") == true);
	CHECK(unit.look().leds.at(50) == 127);

	// The fader sets the pan, and the V-pot the volume.
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 1, 127, 127)}));
	CHECK(unit.value(1, {{"type", "pan"}}) == Approx(1.0));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE1, 127, 127}});
	unit.turn(1, -16);
	const double maximum = run(client, "project.get").at("maxVolume").get<double>();
	CHECK(unit.value(1, {{"type", "volume"}}) == Approx(volumeAt(volumePosition(0.0, maximum) - 0.25, maximum)));
	CHECK(unit.value(1, {{"type", "pan"}}) == Approx(1.0));
	unit.press({50});

	// With the motors off, the faders stay where they are; on again, they move to where they belong.
	unit.press({79});
	unit.sent();
	run(client, "parameter.set",
		{{"channel", unit.channels[0].channel}, {"target", {{"type", "volume"}}}, {"value", -60.0}});
	CHECK(unit.sent().empty());
	unit.press({79});
	const int low = static_cast<int>(std::lround(volumePosition(-60.0, maximum) * 16383));
	const std::vector<Bytes> moved = unit.sent();
	CHECK(std::find(moved.begin(), moved.end(), Bytes{0xE0, low & 0x7F, low >> 7}) != moved.end());
}

TEST_CASE(
	"with FLIP, a plugin parameter in Hz sends the Mackie Control's fader back to where it was put", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	const ObjectId channel = unit.channels[0].channel;
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	constexpr uint32_t reported = 1234;
	run(client, "plugin.parameters",
		{{"slots",
			{{{"slot", slot},
				{"parameters",
					{{{"id", reported}, {"name", "Cutoff"}, {"module", ""}, {"unit", "Hz"}, {"minimum", 20.0},
						{"maximum", 20000.0}, {"default", 1000.0}, {"stepCount", 0}, {"stepped", false},
						{"automatable", true}, {"hidden", false}, {"readOnly", false}, {"value", 1000.0}}}}}}}});
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", reported}};
	run(client, "quickControl.assign", {{"track", unit.channels[0].track}, {"slot", 0}, {"target", target}});
	run(client, "mackieControl.select", {{"track", unit.channels[0].track}});
	unit.press({g_shift, 81}); // the quick controls
	CHECK(list(client).at("mode") == "quickControls");
	unit.look();
	unit.press({50});
	unit.sent();
	inputAt(client, 0.0, Json::array({message(0xE0, 0, 0, 64)})); // the middle
	CHECK(unit.value(0, target) == Approx(std::sqrt(20.0 * 20000.0)).epsilon(0.001));
	CHECK(unit.sent() == std::vector<Bytes>{{0xE0, 0, 64}});
	// The V-pot's ring stands in the middle too.
	unit.press({50});
	CHECK(unit.look().rings.at(0) == (0x20 | 6));
}

TEST_CASE("the Mackie Control's V-pots and display go by the value that the automation plays", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	const TestTrack track = unit.channels[0];
	const Json level = sendOf("sendLevel", 1);
	run(client, "parameter.set", {{"channel", track.channel}, {"target", level}, {"value", 0.0}});
	const Json lane = run(client, "automationLane.add", {{"track", track.track}, {"target", level}}).at("lane");
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	REQUIRE(unit.value(0, level) == 0.0); // the static value
	run(client, "mackieControl.select", {{"track", track.track}});
	unit.press({41}); // the selected channel's sends
	unit.press({52}); // NAME/VALUE
	CHECK_THAT(unit.look().upperCell(0), ContainsSubstring("-6"));

	const double maximum = run(client, "project.get").at("maxVolume").get<double>();
	const auto down = [&](int clicks) { return volumeAt(volumePosition(-6.0, maximum) - (clicks / 64.0), maximum); };
	unit.turn(0, -1, 1000.0);
	CHECK(unit.value(0, level) == Approx(down(1)));
	// The clicks of one movement add up; after a pause, the next one starts from the played value again.
	unit.turn(0, -1, 1400.0);
	unit.turn(0, -1, 1800.0);
	CHECK(unit.value(0, level) == Approx(down(3)));
	unit.turn(0, -1, 2400.0);
	CHECK(unit.value(0, level) == Approx(down(1)));
	// The clicks of one batch add up, whether a button stands between them or not.
	const Json click = message(0xB0, 0, 16, 0x41);
	inputAt(client, 3000.0, Json::array({click, click}));
	CHECK(unit.value(0, level) == Approx(down(2)));
	inputAt(client, 4000.0, Json::array({click, message(0x90, 0, 89, 127), click}));
	CHECK(unit.value(0, level) == Approx(down(2)));

	// Linked channels move by as much as the played value did, not by as much as the static one.
	run(client, "linkGroup.add", {{"channels", {track.channel, unit.channels[1].channel}}, {"volume", true}});
	const Json volume = {{"type", "volume"}};
	const Json fader = run(client, "automationLane.add", {{"track", track.track}, {"target", volume}}).at("lane");
	run(client, "automationPoint.add",
		{{"lane", fader.at("id")}, {"points", {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}}}});
	const auto moveFader = [&](double decibels, double time)
	{
		const int at = static_cast<int>(std::lround(volumePosition(decibels, maximum) * 16383));
		inputAt(client, time, Json::array({message(0xE0, 0, at & 0x7F, at >> 7)}));
		CHECK(unit.value(0, volume) == Approx(decibels).margin(0.01));
	};
	moveFader(-20.0, 5000.0);
	CHECK(unit.value(1, volume) == Approx(0.0).margin(0.01));
	// A movement of several inputs moves them by its whole way once, not by the way from the played value each time.
	moveFader(-22.0, 6000.0);
	moveFader(-24.0, 6400.0);
	moveFader(-26.0, 6800.0);
	CHECK(unit.value(1, volume) == Approx(-6.0).margin(0.02));
	// After a pause, the next movement counts from the played value again.
	moveFader(-24.0, 7400.0);
	CHECK(unit.value(1, volume) == Approx(-10.0).margin(0.02));
}

TEST_CASE("the Mackie Control's transport section runs the transport, the locators and the markers", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	const auto transport = [&](const char* member) { return run(client, "transport.get").at(member); };
	run(client, "project.set", {{"sampleRate", 48000}});
	CHECK(unit.look().digits == "  1 1 1  0");
	CHECK(unit.look().leds.at(114) == 127); // BEATS
	CHECK(unit.look().leds.at(93) == 127);  // STOP

	// The wheel moves the cursor by sixteenths, at 120 bpm 6000 samples, not before the project's start.
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 60, 5), message(0xB0, 0, 60, 2)}));
	CHECK(transport("position") == 42000);
	CHECK(unit.look().digits == "  1 2 4  0");
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 60, 0x40 | 1)}));
	CHECK(transport("position") == 36000);
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 60, 0x40 | 20)}));
	CHECK(transport("position") == 0);

	// SHIFT and LEFT and RIGHT set the locators to the cursor, without it they go there.
	run(client, "transport.locate", {{"position", 48000}});
	unit.press({g_shift, 84});
	run(client, "transport.locate", {{"position", 96000}});
	unit.press({g_shift, 85});
	CHECK(transport("left") == 48000);
	CHECK(transport("right") == 96000);
	unit.press({84});
	CHECK(transport("position") == 48000);
	unit.press({85});
	CHECK(transport("position") == 96000);

	// CYCLE and PUNCH switch, and their LEDs follow.
	const bool cycle = transport("cycle").get<bool>();
	unit.press({86});
	CHECK(transport("cycle") == !cycle);
	CHECK(unit.look().leds.at(86) == (cycle ? 0 : 127));
	unit.press({87});
	CHECK(transport("punchIn") == true);
	CHECK(unit.look().leds.at(87) == 127);
	unit.press({87});

	// ADD adds a marker at the cursor; PREVIOUS and NEXT go to them.
	unit.press({89});
	run(client, "transport.locate", {{"position", 24000}});
	unit.press({89});
	CHECK(run(client, "marker.list").at("markers").size() == 2);
	unit.press({90});
	CHECK(transport("position") == 96000);
	unit.press({88});
	CHECK(transport("position") == 24000);

	// REWIND and FAST FWD move by a second, and wind while they are held; with SHIFT they go to the ends.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 92, 127)}));
	CHECK(transport("position") == 72000);
	run(client, "mackieControl.refresh", {{"time", 1300.0}});
	CHECK(transport("position") == 72000);
	run(client, "mackieControl.refresh", {{"time", 1550.0}});
	CHECK(transport("position") == 120000); // four seconds a second
	inputAt(client, 1600.0, Json::array({message(0x80, 0, 92, 0)}));
	run(client, "mackieControl.refresh", {{"time", 2000.0}});
	CHECK(transport("position") == 120000);
	unit.press({91});
	CHECK(transport("position") == 72000);
	unit.press({g_shift, 91});
	CHECK(transport("position") == 0);
	// A device that is unplugged while the button is held doesn't wind on.
	inputAt(client, 3000.0, Json::array({message(0x90, 0, 92, 127)}));
	unit.backend->addLoopback("Another");
	run(client, "midi.refresh");
	run(client, "mackieControl.refresh", {{"time", 9000.0}});
	CHECK(transport("position") == 48000);
	// Neither does one that gets another input or is removed while REWIND, FAST FWD or SHIFT is held.
	run(client, "transport.locate", {{"position", 0}});
	inputAt(client, 10000.0, Json::array({message(0x90, 0, 92, 127), message(0x90, 0, g_shift, 127)}));
	run(client, "mackieControl.set", {{"device", unit.id}, {"input", ""}});
	run(client, "mackieControl.refresh", {{"time", 12000.0}});
	CHECK(transport("position") == 48000);
	run(client, "transport.locate", {{"position", 96000}});
	unit.press({91}, 12000.0); // without SHIFT, which would go to the project's start
	CHECK(transport("position") == 48000);
	run(client, "transport.locate", {{"position", 0}});
	const int second = addDevice(client);
	inputAt(client, 13000.0, Json::array({message(0x90, 0, 92, 127)}));
	run(client, "mackieControl.remove", {{"device", second}});
	run(client, "mackieControl.refresh", {{"time", 15000.0}});
	CHECK(transport("position") == 48000);
	run(client, "transport.locate", {{"position", 0}});

	// SMPTE/BEATS switches to timecode, also the project's display, and the wheel to frames.
	unit.press({53});
	CHECK(run(client, "project.get").at("timeFormat") == "timecode");
	CHECK(unit.look().leds.at(113) == 127);
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 60, 30)}));
	CHECK(transport("position") == 57600); // at 25 frames per second
	CHECK(unit.look().digits == "  00001 05");

	// STOP while the transport stands goes back to where playback started.
	run(client, "transport.locate", {{"position", 24000}});
	unit.press({94});
	CHECK(unit.look().leds.at(94) == 127);
	CHECK(unit.look().leds.at(93) == 0);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "audio.render", {{"frames", 6400}});
	unit.press({93});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(transport("position") != 24000);
	unit.press({93});
	CHECK(transport("position") == 24000);

	// A recording that is locked goes on, and the fader move in the same batch is not lost.
	run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"recordEnable", false}});
	run(client, "transport.set", {{"lockRecord", true}});
	unit.press({95});
	run(client, "audio.render", {{"frames", 64}});
	inputAt(client, 0.0, Json::array({message(0x90, 0, 93, 127), message(0xE0, 0, 0, 0)}));
	CHECK(transport("playing") == true);
	CHECK(unit.value(0, {{"type", "volume"}}) == Approx(volumeMin(client, unit.channels[0])));
}

TEST_CASE("the Mackie Control's master section undoes, defeats solos, switches automation and channel types", "[unit]")
{
	Unit unit(3);
	Client& client = *unit.client;
	const auto shown = [&] { return list(client).at("selected"); };

	// UNDO and REDO.
	run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"mute", true}});
	unit.press({70});
	CHECK(channelOf(client, 0).at("mute") == false);
	unit.press({71});
	CHECK(channelOf(client, 0).at("mute") == true);

	// SOLO DEFEAT ends every solo, with SHIFT every mute. The RUDE SOLO LED is lit while there is one.
	unit.press({8 + 1});
	CHECK(channelOf(client, 1).at("solo") == true);
	CHECK(unit.look().leds.at(115) == 127);
	unit.press({82});
	CHECK(channelOf(client, 1).at("solo") == false);
	CHECK(unit.look().leds.at(115) == 0);
	unit.press({g_shift, 82});
	CHECK(channelOf(client, 0).at("mute") == false);

	// SHIFT and PROJECT make the SOLO buttons listen buttons; SHIFT and MIXER end every listen.
	unit.press({g_shift, 77});
	unit.press({8 + 1});
	CHECK(channelOf(client, 1).at("listen") == true);
	CHECK(channelOf(client, 1).at("solo") == false);
	CHECK(unit.look().leds.at(8 + 1) == 127);
	unit.press({g_shift, 78});
	CHECK(channelOf(client, 1).at("listen") == false);

	// WRITE and READ switch the selected track's automation.
	unit.press({24 + 1});
	unit.press({75});
	CHECK(run(client, "project.get").at("tracks").at(1).at("writeAutomation") == true);
	CHECK(unit.look().leds.at(75) == 127);
	run(client, "automationLane.add", {{"track", unit.channels[1].track}, {"target", {{"type", "volume"}}}});
	const auto reads = [&] { return run(client, "project.get").at("automation").at(0).at("read").get<bool>(); };
	const bool read = reads();
	CHECK(unit.look().leds.at(74) == (read ? 127 : 0));
	unit.press({74});
	CHECK(reads() != read);

	// SHIFT and the right FADER BANKS section's buttons show one type of channel: 3 the groups, 1 all.
	run(client, "track.add", {{"type", "group"}});
	unit.press({g_shift, 62 + 2});
	CHECK(shown().is_null()); // the selected channel isn't among them
	unit.press({16});
	CHECK(channelOf(client, 3).at("mute") == true);
	CHECK(channelOf(client, 0).at("mute") == false);
	unit.press({g_shift, 62});
	CHECK(shown() == 1);
}

TEST_CASE("the Mackie Control's function buttons run their user commands", "[unit]")
{
	const gnubase::test::TempDir dir;
	const Json commands = Json::array(
		{{{"button", "F1"},
			 {"target", {{"type", "command"}, {"command", "transport.set"}, {"parameters", {{"metronome", true}}}}}},
			{{"button", "Shift+F1"}, {"target", {{"type", "uiCommand"}, {"command", "window.pool"}}}},
			{{"button", "FootSwitch2"}, {"target", {{"type", "command"}, {"command", "no.such"}}}}});
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const int unit = addDevice(client);
		run(client, "mackieControl.set", {{"device", unit}, {"commands", commands}});
		CHECK_THAT(reject(client, "mackieControl.set",
					   {{"device", unit}, {"commands", Json::array({commands[0], commands[0]})}}),
			ContainsSubstring("F1"));
		Json other = commands[0];
		other["button"] = "F9";
		reject(client, "mackieControl.set", {{"device", unit}, {"commands", Json::array({other})}});
	}
	// They are saved with the device.
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(list(client).at("devices").at(0).at("commands") == commands);
	Client listener(engine);
	const auto announced = [&]
	{
		std::vector<std::string> names;
		while (const auto polled = listener.poll())
			if (const auto* event = std::get_if<Event>(&*polled);
				event != nullptr && event->name == "mackieControl.uiCommand")
				names.push_back(event->data.at("command").get<std::string>());
		return names;
	};
	announced();

	input(client, Json::array({message(0x90, 0, 54, 127), message(0x80, 0, 54, 0)}));
	CHECK(run(client, "transport.get").at("metronome") == true);
	CHECK(announced().empty());
	input(client,
		Json::array({message(0x90, 0, g_shift, 127), message(0x90, 0, 54, 127), message(0x80, 0, g_shift, 0),
			message(0x90, 0, 55, 127), message(0x90, 0, 103, 127)})); // F2 has none, the foot switch's isn't there
	CHECK(announced() == std::vector<std::string>{"window.pool"});

	// The buttons of the user interface: MIXER, EDIT, SAVE, REVERT, and the navigation buttons, which zoom in zoom
	// mode.
	input(client,
		Json::array(
			{message(0x90, 0, 78, 127), message(0x90, 0, 51, 127), message(0x90, 0, 72, 127), message(0x90, 0, 73, 127),
				message(0x90, 0, 97, 127), message(0x90, 0, 100, 127), message(0x90, 0, 97, 127)}));
	CHECK(announced() ==
		std::vector<std::string>{"window.mixer", "window.channelSettingsToggle", "file.save", "file.revert",
			"track.selectNext", "zoom.inVertically"});
}

TEST_CASE("the Mackie Control's master fader follows the main mix bus's volume automation", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	const Json project = run(client, "project.get");
	ObjectId bus = 0;
	for (const Json& each : project.at("busses"))
		if (each.at("mainMix") == true)
			bus = each.at("id").get<ObjectId>();
	REQUIRE(bus != 0);
	const double maximum = project.at("maxVolume").get<double>();
	const Json volume = {{"type", "volume"}};
	run(client, "bus.set", {{"bus", bus}, {"volume", 0.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"bus", bus}, {"target", volume}}).at("lane").at("id").get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}}}});
	const auto masterFader = [&](double decibels)
	{
		const int at = static_cast<int>(std::lround(volumePosition(decibels, maximum) * 16383));
		return Bytes{0xE8, at & 0x7F, at >> 7};
	};
	run(client, "mackieControl.reset", {{"device", unit.id}});
	std::vector<Bytes> sent = unit.sent();
	CHECK(std::find(sent.begin(), sent.end(), masterFader(-20.0)) != sent.end());
	// The lane is also what automation.values announces for the bus.
	bool announced = false;
	const Json values = run(client, "automation.values");
	for (const Json& each : values.at("channels"))
		if (each.value("bus", ObjectId{0}) == bus)
			for (const Json& value : each.at("values"))
				if (value.at("target") == volume)
					announced = value.at("value") == -20.0;
	CHECK(announced);
	// When the lane stops reading, the static volume comes back.
	run(client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(client, "mackieControl.reset", {{"device", unit.id}});
	sent = unit.sent();
	const int at = static_cast<int>(std::lround(volumePosition(0.0, maximum) * 16383));
	CHECK(std::find(sent.begin(), sent.end(), Bytes{0xE8, at & 0x7F, at >> 7}) != sent.end());
}

TEST_CASE("the Mackie Control's level meters and SIGNAL LEDs follow the signal", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"monitor", true}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 9600}});
	const Json measured =
		run(client, "meter.get", {{"channels", Json::array({unit.channels[0].channel})}}).at("channels").at(0);
	REQUIRE(measured.at("peak").at(0).is_number());
	run(client, "mackieControl.reset", {{"device", unit.id}});
	const std::vector<Bytes> all = unit.takeReceived();
	run(client, "transport.stop");
	const auto has = [&all](const Bytes& expected) { return std::find(all.begin(), all.end(), expected) != all.end(); };
	// The SIGNAL LED is driven by the channel pressure meter message; the channel without a signal stays at 0.
	int level0 = -1;
	int level1 = -1;
	for (const Bytes& message : all)
		if (message.size() == 2 && message[0] == 0xD0)
		{
			if ((message[1] >> 4) == 0)
				level0 = message[1] & 0x0F;
			if ((message[1] >> 4) == 1)
				level1 = message[1] & 0x0F;
		}
	CHECK(level0 > 0);
	CHECK(level1 == 0);
	// The hardware meters show in the displays only with SHIFT and SMPTE/BEATS: the channel meter mode has bit 2.
	CHECK(has({0xF0, 0x00, 0x00, 0x66, 0x14, 0x21, 0x01, 0xF7}));
	CHECK(has({0xF0, 0x00, 0x00, 0x66, 0x14, 0x20, 0, 0x01, 0xF7}));
	unit.clearReceived();
	unit.press({g_shift, 53});
	const std::vector<Bytes> on = unit.takeReceived();
	CHECK(std::find(on.begin(), on.end(), Bytes{0xF0, 0x00, 0x00, 0x66, 0x14, 0x20, 0, 0x05, 0xF7}) != on.end());
	unit.press({g_shift, 53});
	const std::vector<Bytes> off = unit.takeReceived();
	CHECK(std::find(off.begin(), off.end(), Bytes{0xF0, 0x00, 0x00, 0x66, 0x14, 0x20, 0, 0x01, 0xF7}) != off.end());
	// A level above 0 is sent again with every refresh: the device lowers its bars by itself.
	unit.press({g_shift, 53}); // the meters on again, at time 0
	unit.clearReceived();
	run(client, "mackieControl.refresh", {{"time", 1000.0}});
	const std::vector<Bytes> firstRefresh = unit.takeReceived();
	run(client, "mackieControl.refresh", {{"time", 1040.0}});
	const std::vector<Bytes> secondRefresh = unit.takeReceived();
	const auto levelOf = [](const std::vector<Bytes>& messages)
	{
		for (const Bytes& message : messages)
			if (message.size() == 2 && message[0] == 0xD0 && (message[1] >> 4) == 0)
				return message[1] & 0x0F;
		return -1;
	};
	CHECK(levelOf(firstRefresh) > 0);
	CHECK(levelOf(secondRefresh) == levelOf(firstRefresh));
}

TEST_CASE("the Mackie Control holds its display text back after a meter mode change", "[integration]")
{
	Device device;
	Client& client = *device.client;
	addTrack(client);
	addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	const auto displayMessages = [](const std::vector<Bytes>& messages)
	{
		return static_cast<int>(std::count_if(messages.begin(), messages.end(),
			[](const Bytes& message) { return message.size() > 6 && message[0] == 0xF0 && message[5] == 0x12; }));
	};
	Screen screen;
	const auto take = [&]
	{
		const std::vector<Bytes> messages = device.takeReceived();
		screen.take(messages);
		return messages;
	};
	// The first feedback sends the meter mode; the text waits for the 600 ms the device ignores its display, from
	// the refresh after the mode change.
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 100.0}});
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 300.0}});
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 700.0}});
	CHECK(displayMessages(take()) > 0);
	// SHIFT and SMPTE/BEATS change the mode: a display change in the following 600 ms waits too.
	inputAt(client, 1000.0,
		Json::array({message(0x90, 0, g_shift, 127), message(0x90, 0, 53, 127), message(0x80, 0, g_shift, 0),
			message(0x80, 0, 53, 0)}));
	inputAt(client, 1100.0, Json::array({message(0x90, 0, 49, 127), message(0x80, 0, 49, 0)}));
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 1300.0}});
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 1600.0}});
	CHECK(displayMessages(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 1900.0}});
	const std::vector<Bytes> shown = take();
	CHECK(displayMessages(shown) > 0);
	CHECK(screen.upper().substr(46) == "Page:02/02");
}

TEST_CASE("the Mackie Control holds its display text again after a reset and when the device returns", "[integration]")
{
	Device device;
	Client& client = *device.client;
	addTrack(client);
	const int id = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	const auto displays = [](const std::vector<Bytes>& messages)
	{
		return static_cast<int>(std::count_if(messages.begin(), messages.end(),
			[](const Bytes& message) { return message.size() > 6 && message[0] == 0xF0 && message[5] == 0x12; }));
	};
	const auto modes = [](const std::vector<Bytes>& messages)
	{
		return static_cast<int>(std::count_if(messages.begin(), messages.end(),
			[](const Bytes& message) { return message.size() == 9 && message[0] == 0xF0 && message[5] == 0x20; }));
	};
	const auto take = [&] { return device.takeReceived(); };
	const std::vector<Bytes> first = take();
	CHECK(modes(first) == 8);
	CHECK(displays(first) == 0);
	run(client, "mackieControl.refresh", {{"time", 100.0}});
	CHECK(displays(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 700.0}});
	CHECK(displays(take()) > 0);
	// Reset sends the meter modes again, and they hold the text back once more.
	run(client, "mackieControl.reset", {{"device", id}});
	const std::vector<Bytes> reset = take();
	CHECK(modes(reset) == 8);
	CHECK(displays(reset) == 0);
	run(client, "mackieControl.refresh", {{"time", 1000.0}});
	CHECK(displays(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 1600.0}});
	CHECK(displays(take()) > 0);
	// The device unplugged and back gets the meter modes again, which hold its text back as well.
	device.input.reset();
	device.backend->removeLoopback("Lights");
	run(client, "midi.refresh");
	gnubase::test::whileCommandsHeld(*device.engine,
		[&]
		{
			device.backend->addLoopback("Lights");
			device.listen();
			device.clearReceived();
		});
	run(client, "midi.refresh");
	const std::vector<Bytes> back = take();
	CHECK(modes(back) == 8);
	CHECK(displays(back) == 0);
	run(client, "mackieControl.refresh", {{"time", 2000.0}});
	CHECK(displays(take()) == 0);
	run(client, "mackieControl.refresh", {{"time", 2600.0}});
	CHECK(displays(take()) > 0);
}

TEST_CASE("a channel set shift on the Mackie Control sends no meter mode and its names at once", "[integration]")
{
	Unit unit(9);
	Client& client = *unit.client;
	run(client, "track.set", {{"track", unit.channels[1].track}, {"name", "Drums 02"}});
	unit.clearReceived();
	unit.press({47}); // BANK RIGHT shifts the channel set by eight channels
	CHECK(list(client).at("bank") == 1);
	const std::vector<Bytes> messages = unit.takeReceived();
	CHECK(std::count_if(messages.begin(), messages.end(), [](const Bytes& message)
			  { return message.size() == 9 && message[0] == 0xF0 && message[5] == 0x20; }) == 0);
	Screen screen;
	screen.take(messages);
	CHECK(screen.lower().substr(0, 6) == "Drum02");
}

TEST_CASE("the Mackie Control with only an input winds and stops its jog playback", "[integration][realtime]")
{
	Device device;
	Client& client = *device.client;
	run(client, "project.set", {{"sampleRate", 48000}});
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	addDevice(client, "dummy/in/Keys");
	run(client, "audio.start");
	const auto position = [&] { return run(client, "transport.get").at("position").get<int64_t>(); };
	run(client, "transport.locate", {{"position", 480000}});
	// REWIND held: the engine posts refresh even though the device has no output, so it keeps winding.
	run(client, "mackieControl.remoteInput", {{"events", Json::array({message(0x90, 0, 91, 127)})}});
	const auto windDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (position() > 480000 - (48000 * 3) && std::chrono::steady_clock::now() < windDeadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(position() <= 480000 - (48000 * 3));
	run(client, "mackieControl.remoteInput", {{"events", Json::array({message(0x80, 0, 91, 0)})}});
	// The jog wheel starts playback, and refresh stops it again when the wheel stands still.
	run(client, "transport.locate", {{"position", 0}});
	run(client, "mackieControl.remoteInput",
		{{"events", Json::array({message(0x90, 0, 101, 127), message(0x80, 0, 101, 0), message(0xB0, 0, 60, 1)})}});
	CHECK(run(client, "transport.get").at("playing") == true);
	const auto jogDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (run(client, "transport.get").at("playing") == true && std::chrono::steady_clock::now() < jogDeadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(position() == 6000);
	run(client, "audio.stop");
}

TEST_CASE("the Mackie Control's Relay Click sets the device's relay click option", "[unit]")
{
	Device device;
	Client& client = *device.client;
	addTrack(client);
	const int id = addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	const auto setting = [&](int value)
	{
		const std::vector<Bytes> all = device.takeReceived();
		const Bytes expected{0xF0, 0x00, 0x00, 0x66, 0x14, 0x0A, value, 0xF7};
		return std::find(all.begin(), all.end(), expected) != all.end();
	};
	// The setting goes out once with the first feedback, off while the option is off, and no click per press.
	CHECK(setting(0));
	const auto clicks = [&]
	{
		const std::vector<Bytes> all = device.takeReceived();
		return std::any_of(all.begin(), all.end(),
			[](const Bytes& message) { return message.size() == 8 && message[5] == 0x0A && message[6] <= 1; });
	};
	run(client, "mackieControl.set", {{"device", id}, {"relayClick", true}});
	CHECK(setting(1));
	for (const int note : {93, 95, 86})
		run(client, "mackieControl.remoteInput",
			{{"events", Json::array({message(0x90, 0, note, 127), message(0x80, 0, note, 0)})}});
	CHECK(!clicks());
	run(client, "mackieControl.set", {{"device", id}, {"relayClick", false}});
	CHECK(setting(0));
	CHECK(!clicks());
}

TEST_CASE("the Mackie Control's user commands support Smart Switch Delay", "[unit]")
{
	Unit unit(1);
	Client& client = *unit.client;
	const Json commands = Json::array({{{"button", "F1"},
		{"target",
			{{"type", "command"}, {"command", "transport.toggle"}, {"parameters", {{"setting", "metronome"}}}}}}});
	run(client, "mackieControl.set", {{"device", unit.id}, {"commands", commands}, {"smartSwitchDelay", 300}});
	const auto metronome = [&] { return run(client, "transport.get").at("metronome").get<bool>(); };
	const bool before = metronome();
	// A short press stays switched when released.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 54, 127)}));
	CHECK(metronome() != before);
	inputAt(client, 1100.0, Json::array({message(0x80, 0, 54, 0)}));
	CHECK(metronome() != before);
	// A press held at least the delay switches back on release.
	inputAt(client, 2000.0, Json::array({message(0x90, 0, 54, 127)}));
	CHECK(metronome() == before);
	inputAt(client, 2500.0, Json::array({message(0x80, 0, 54, 0)}));
	CHECK(metronome() != before);
	// With the delay off, a release never switches back.
	run(client, "mackieControl.set", {{"device", unit.id}, {"smartSwitchDelay", 0}});
	inputAt(client, 3000.0, Json::array({message(0x90, 0, 54, 127)}));
	CHECK(metronome() == before);
	inputAt(client, 5000.0, Json::array({message(0x80, 0, 54, 0)}));
	CHECK(metronome() == before);
	// A command that does something once, such as adding a marker, runs once however long the button is held.
	const Json adding = Json::array({{{"button", "F2"},
		{"target", {{"type", "command"}, {"command", "marker.add"}, {"parameters", Json::object()}}}}});
	run(client, "mackieControl.set", {{"device", unit.id}, {"commands", adding}, {"smartSwitchDelay", 300}});
	const auto markers = [&] { return run(client, "marker.list").at("markers").size(); };
	const size_t count = markers();
	inputAt(client, 6000.0, Json::array({message(0x90, 0, 55, 127)}));
	CHECK(markers() == count + 1);
	inputAt(client, 6600.0, Json::array({message(0x80, 0, 55, 0)}));
	CHECK(markers() == count + 1);
}

TEST_CASE("the Mackie Control's SHIFT and LAST page switches all sends", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "parameter.set",
		{{"channel", unit.channels[0].channel}, {"target", sendOf("sendOn", 1)}, {"value", 1.0}, {"held", false}});
	run(client, "parameter.set",
		{{"channel", unit.channels[0].channel}, {"target", sendOf("sendOn", 2)}, {"value", 1.0}, {"held", false}});
	unit.press({g_shift, 41});
	CHECK(list(client).at("mode") == "channelSends");
	unit.press({49});
	unit.press({49});
	unit.press({49});
	unit.press({49});
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 9) == "All Sends");
	unit.turn(0, -1);
	CHECK(unit.value(0, sendOf("sendOn", 1)) == 0.0);
	CHECK(unit.value(0, sendOf("sendOn", 2)) == 0.0);
	CHECK(unit.value(0, sendOf("sendOn", 16)) == 0.0);
	unit.turn(0, 1);
	CHECK(unit.value(0, sendOf("sendOn", 1)) == 1.0);
	CHECK(unit.value(0, sendOf("sendOn", 16)) == 1.0);
	CHECK(unit.value(1, sendOf("sendOn", 1)) == 0.0);
}

TEST_CASE("the Mackie Control's sends set their panning and their bus destination", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "mackieControl.select", {{"track", unit.channels[0].track}});
	// A group channel that the sends can go to.
	const Json group = run(client, "track.add", {{"type", "group"}});
	const ObjectId groupChannel = group.at("channel").at("id").get<ObjectId>();
	run(client, "track.set", {{"track", group.at("track").at("id")}, {"name", "Group 01"}});
	const auto send = [&](const TestTrack& track, int number)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == track.channel)
				return channel.at("sends").at(static_cast<size_t>(number - 1));
		return Json();
	};

	// SHIFT and LAST: page 04 pans one send of each channel, page 05 says where it goes, page 06 switches all.
	unit.press({g_shift, 41});
	CHECK(list(client).at("mode") == "channelSends");
	CHECK(unit.look().upper().substr(0, 8) == "FX Send1");
	CHECK(unit.look().upper().substr(46) == "Page:01/06");
	unit.press({49});
	unit.press({49});
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 3) == "Pan");
	CHECK(unit.look().upper().substr(46) == "Page:04/06");
	unit.turn(0, 8);
	CHECK(send(unit.channels[0], 1).at("pan").get<double>() > 0.0);
	CHECK(send(unit.channels[1], 1).at("pan").get<double>() == 0.0);
	CHECK((unit.look().rings.at(0) & 0x0F) > 6); // the ring's dot is right of the center
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 8) == "Bus Dest");
	CHECK(unit.look().upper().substr(46) == "Page:05/06");
	unit.turn(0, 1);
	CHECK(send(unit.channels[0], 1).at("destination") == groupChannel);
	CHECK(unit.look().upperCell(0) == "Group01");
	unit.turn(0, -1);
	CHECK(send(unit.channels[0], 1).at("destination") == 0);
	CHECK(unit.look().upperCell(0) == "No Dest");
	// The choices hold at their last and their first. SHIFT and the CHANNEL buttons go back to page 01.
	unit.turn(0, 2);
	CHECK(send(unit.channels[0], 1).at("destination") == groupChannel); // held at the last
	unit.turn(0, -2);
	CHECK(send(unit.channels[0], 1).at("destination") == 0); // and at the first
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 9) == "All Sends");
	unit.turn(0, 1);
	CHECK(send(unit.channels[0], 1).at("on") == true);

	// LAST: the destination of each send of the selected channel, on page 04 of each group of eight.
	unit.press({41});
	CHECK(list(client).at("mode") == "sends");
	CHECK(unit.look().lower().substr(46) == "Page:01/08");
	unit.press({49});
	unit.press({49});
	unit.press({49});
	CHECK(unit.look().lower().substr(46) == "Page:04/08");
	CHECK(unit.look().upper().substr(0, 6) == "Dest 1");
	CHECK(unit.look().upper().substr(7, 6) == "Dest 2");
	unit.turn(1, 1);
	CHECK(send(unit.channels[0], 2).at("destination") == groupChannel);
	CHECK(unit.look().upperCell(1) == "Group01");
	unit.turn(1, -1);
	CHECK(send(unit.channels[0], 2).at("destination") == 0);
}

TEST_CASE("the Mackie Control's routing selects the output and input busses", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "mackieControl.select", {{"track", unit.channels[0].track}});
	const ObjectId inputBus =
		run(client, "bus.add", {{"direction", "input"}, {"name", "In 01"}}).at("bus").at("id").get<ObjectId>();
	const Json group = run(client, "track.add", {{"type", "group"}});
	const ObjectId groupChannel = group.at("channel").at("id").get<ObjectId>();
	run(client, "track.set", {{"track", group.at("track").at("id")}, {"name", "Group 01"}});
	const auto route = [&](size_t position, const char* key)
	{ return channelOf(client, position).at(key).get<ObjectId>(); };

	// FIRST: the output busses of the channel set, the monitoring, the input busses, the input gain and the phase.
	unit.press({40});
	CHECK(list(client).at("mode") == "routing");
	CHECK(unit.look().upper().substr(0, 7) == "Routing");
	CHECK(unit.look().upper().substr(17, 10) == "Output Bus");
	CHECK(unit.look().upper().substr(46) == "Page:01/05");
	run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"output", 0}});
	unit.turn(0, 1);
	const ObjectId outputBus = route(0, "output");
	CHECK(outputBus != 0);
	CHECK(outputBus != unit.channels[0].channel);
	unit.turn(0, 1);
	CHECK(route(0, "output") == groupChannel);
	CHECK(unit.look().upperCell(0) == "Group01");
	unit.turn(0, 2); // held at the last choice
	CHECK(route(0, "output") == groupChannel);
	unit.turn(0, -2);
	unit.turn(0, -1);
	CHECK(route(0, "output") == 0);
	CHECK(unit.look().upperCell(0).substr(0, 6) == "No Bus");
	CHECK(route(1, "output") != 0); // the other strip's channel keeps its output

	unit.press({49});
	CHECK(unit.look().upper().substr(17, 7) == "Monitor");
	CHECK(unit.look().upper().substr(46) == "Page:02/05");
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 9) == "Input Bus");
	CHECK(unit.look().upper().substr(46) == "Page:03/05");
	// A new channel records from the first input bus, so the first choice after none is that one.
	run(client, "channel.set", {{"channel", unit.channels[0].channel}, {"input", 0}});
	unit.turn(0, 1);
	CHECK(route(0, "input") != 0);
	const ObjectId firstInput = route(0, "input");
	unit.turn(0, 1);
	CHECK(route(0, "input") == inputBus);
	CHECK(unit.look().upperCell(0).substr(1, 5) == "In 01");
	unit.turn(0, -1);
	CHECK(route(0, "input") == firstInput);
	unit.turn(0, -1);
	CHECK(route(0, "input") == 0);
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 10) == "Input Gain");
	CHECK(unit.look().upper().substr(46) == "Page:04/05");
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 11) == "Input Phase");
	CHECK(unit.look().upper().substr(46) == "Page:05/05");
	unit.press({49}); // the last page holds
	CHECK(unit.look().upper().substr(17, 11) == "Input Phase");
	CHECK(unit.look().upper().substr(46) == "Page:05/05");
}

TEST_CASE("the Mackie Control's SHIFT and SENDS set the cue sends", "[integration]")
{
	Unit unit(2);
	Client& client = *unit.client;
	run(client, "cue.add", {{"name", "Cue A"}});
	unit.press({g_shift, 76});
	CHECK(list(client).at("mode") == "cueSends");
	CHECK(unit.look().leds.at(76) == 1); // the SENDS button blinks with SHIFT
	CHECK(unit.look().upper().substr(0, 5) == "Cue A");
	CHECK(unit.look().upper().substr(17, 5) == "Level");
	const auto cue = [&](const TestTrack& track, int slot)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == track.channel)
				for (const Json& send : channel.at("cueSends"))
					if (send.at("cue") == slot)
						return send;
		return Json();
	};
	unit.turn(0, -8);
	CHECK(cue(unit.channels[0], 1).at("level").get<double>() < 0.0);
	CHECK(cue(unit.channels[1], 1).at("level").get<double>() == 0.0);
	unit.press({49});
	CHECK(unit.look().upper().substr(17, 6) == "Enable");
	unit.turn(0, 1);
	CHECK(cue(unit.channels[0], 1).at("on") == true);
	unit.turn(0, -1);
	CHECK(cue(unit.channels[0], 1).at("on") == false);
	unit.press({49});
	unit.turn(0, 1);
	CHECK(cue(unit.channels[0], 1).at("preFader") == true);
	unit.press({49});
	unit.turn(0, 8);
	CHECK(cue(unit.channels[0], 1).at("pan").get<double>() > 0.0);
	unit.press({49});
	unit.turn(0, 1);
	CHECK(cue(unit.channels[0], 1).at("on") == true);
	unit.turn(0, -1);
	CHECK(cue(unit.channels[0], 1).at("on") == false);
	// SHIFT and SENDS again goes on to the next cue send.
	unit.press({g_shift, 76});
	CHECK(list(client).at("item") == 1);
}

TEST_CASE("the Mackie Control's SCRUB button jogs playback with the wheel", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	run(client, "project.set", {{"sampleRate", 48000}});
	unit.press({101});
	CHECK(unit.look().leds.at(101) == 127);
	inputAt(client, 1000.0, Json::array({message(0xB0, 0, 60, 4)}));
	CHECK(run(client, "transport.get").at("playing") == true);
	CHECK(run(client, "transport.get").at("position") == 24000);
	run(client, "mackieControl.refresh", {{"time", 2000.0}});
	CHECK(run(client, "transport.get").at("playing") == false);
	unit.press({101});
	CHECK(unit.look().leds.at(101) == 0);
	inputAt(client, 3000.0, Json::array({message(0xB0, 0, 60, 1)}));
	CHECK(run(client, "transport.get").at("playing") == false);
}

TEST_CASE("the Mackie Control's jog wheel counts from where it last moved the cursor", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	run(client, "project.set", {{"sampleRate", 48000}});
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "transport.locate", {{"position", 48000}});
	unit.press({101});
	inputAt(client, 1000.0, Json::array({message(0xB0, 0, 60, 0x40 | 1)}));
	CHECK(run(client, "transport.get").at("position") == 42000);
	CHECK(run(client, "transport.get").at("playing") == true);
	run(client, "audio.render", {{"frames", 9600}}); // 200 ms of playback
	CHECK(run(client, "transport.get").at("position") == 51600);
	// A click back counts from the wheel's last place, not from where playback ran on to.
	inputAt(client, 1400.0, Json::array({message(0xB0, 0, 60, 0x40 | 1)}));
	CHECK(run(client, "transport.get").at("position") == 36000);
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "mackieControl.refresh", {{"time", 1800.0}});
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("position") == 36000); // stopped at the wheel's place, not 300 ms later
}

TEST_CASE("the Mackie Control's jog wheel counts from the cursor when playback was not started by it", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	run(client, "project.set", {{"sampleRate", 48000}});
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "transport.locate", {{"position", 48000}});
	unit.press({94});  // PLAY
	unit.press({101}); // SCRUB
	CHECK(run(client, "transport.get").at("playing") == true);
	inputAt(client, 1000.0, Json::array({message(0xB0, 0, 60, 0x40 | 1)}));
	CHECK(run(client, "transport.get").at("position") == 42000);
	run(client, "audio.render", {{"frames", 96000}}); // two seconds of playback
	CHECK(run(client, "transport.get").at("position") == 138000);
	// The wheel has stood still for longer than its release time: the click counts from the cursor.
	inputAt(client, 3000.0, Json::array({message(0xB0, 0, 60, 0x40 | 1)}));
	CHECK(run(client, "transport.get").at("position") == 132000);
	CHECK(run(client, "transport.get").at("playing") == true);
	run(client, "transport.stop");
}

TEST_CASE("the Mackie Control's time display follows playback on its own", "[integration]")
{
	Unit unit(1);
	Client& client = *unit.client;
	if (GENERATE(false, true)) // the output is chosen when the device is there already
	{
		run(client, "mackieControl.remove", {{"device", unit.id}});
		run(client, "mackieControl.set", {{"device", addDevice(client)}, {"output", "dummy/out/Lights"}});
	}
	unit.input.reset(); // what the running engine sends goes to this listener instead, on the command thread
	std::mutex mutex;
	std::condition_variable arrived;
	size_t digits = 0;
	const auto listener = unit.backend->openInput("Lights",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			digits += message.bytes[0] == 0xB0 && message.bytes[1] >= 64 && message.bytes[1] < 74 ? 1 : 0;
			arrived.notify_all();
		});
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}}); // the dummy device
	run(client, "audio.start");
	run(client, "transport.play");
	{
		// Nothing but the engine's own mackieControl.refresh tells the display that the cursor moves.
		std::unique_lock lock(mutex);
		const size_t before = digits;
		CHECK(arrived.wait_for(lock, gnubase::test::g_waitTimeout, [&] { return digits > before + 10; }));
	}
	run(client, "transport.stop");
	run(client, "audio.stop");
}

TEST_CASE("a Mackie Control display refresh waits at most one behind a busy engine (#3243)", "[integration]")
{
	// The engine's command thread is held while a device's display follows the cursor; what the cue thread posted
	// queues behind the hold until it is released, and the stop waits after it.
	gnubase::test::CommandHolds holds;
	std::mutex mutex;
	std::map<std::string, size_t> ran;
	bool stopped = false;
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend* backend = dummy.get();
	backend->addLoopback("Keys");
	backend->addLoopback("Lights");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), "", std::move(midi));
	Client client(engine);
	Client holder(engine, "holder");
	engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	engine.setCommandRanHook(
		[&](const std::string& command)
		{
			const std::scoped_lock lock(mutex);
			if (stopped)
				return;
			++ran[command];
			stopped = command == "transport.stop";
		});
	const gnubase::test::ReleaseHolds releaseHolds{holds};

	std::vector<Bytes> received;
	std::mutex receivedMutex;
	auto listener = backend->openInput("Lights",
		[&](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
		{
			const std::scoped_lock lock(receivedMutex);
			received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	Screen screen;
	const auto digitsNow = [&]
	{
		std::vector<Bytes> batch;
		{
			const std::scoped_lock lock(receivedMutex);
			batch.swap(received);
		}
		screen.take(batch);
		return screen.digits;
	};
	const auto until = [](const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	};
	run(client, "project.set", {{"sampleRate", 48000}});
	addDevice(client, "dummy/in/Keys", "dummy/out/Lights");
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "audio.start");
	run(client, "transport.play");
	REQUIRE(until([&] { return run(client, "transport.get").at("position").get<int64_t>() > 0; }));

	// Held: the cursor goes on and the cue thread would post a refresh every interval. At most one may wait.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	{
		const std::scoped_lock lock(mutex);
		ran.clear();
		stopped = false;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	client.send("transport.stop");
	holds.release(1);
	const Json stoppedTransport = run(client, "transport.get");
	REQUIRE(stoppedTransport.at("playing") == false);
	{
		const std::scoped_lock lock(mutex);
		INFO(Json(ran).dump());
		CHECK(ran["mackieControl.refresh"] <= 1);
	}

	// The cursor has stopped by now; the display still shows where it stopped, without a command from the test.
	const int64_t position = stoppedTransport.at("position").get<int64_t>();
	const gnubase::time::BarsBeats at = gnubase::time::SignatureMap().toBarsBeats(
		gnubase::time::TempoMap(120.0).toTicks(static_cast<double>(position) / 48000.0));
	char text[48];
	std::snprintf(
		text, sizeof text, "%3d%2d%2d%3d", static_cast<int>(at.bar + 1), at.beat + 1, at.sixteenth + 1, at.tick);
	const std::string expected = std::string(text).substr(0, 10);
	REQUIRE(until([&] { return digitsNow() == expected; }));
	CHECK(digitsNow() == expected);
	run(client, "audio.stop");
	listener.reset();
}

TEST_CASE("the Mackie Control's faders write touch automation while they are touched", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId main = mainMixBus(client);
	addDevice(client); // without ports, a message goes to the first device
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "bus.set", {{"bus", main}, {"writeAutomation", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});

	const auto lane = [&client, track, main](const char* type, bool ofTheBus)
	{
		const Json lanes = ofTheBus ? run(client, "automationLane.list", {{"bus", main}}).at("lanes")
									: run(client, "automationLane.list", {{"track", track}}).at("lanes");
		for (const Json& each : lanes)
			if (each.at("target") == Json{{"type", type}})
				return each;
		return Json(nullptr);
	};
	const auto writing = [&client](const Json& of)
	{
		const Json ids = run(client, "automation.get").at("writingLanes");
		return of != Json(nullptr) && std::find(ids.begin(), ids.end(), of.at("id")) != ids.end();
	};

	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});

	// A fader that is held tells when it is let go: its change writes while the pass goes on after the movement, and
	// the release punches it out, as touch mode asks (reference manual pp. 885, 894).
	input(client, Json::array({message(0x90, 0, 104, 127)}));
	input(client, Json::array({message(0xE0, 0, 96, 96)}));
	run(client, "audio.render", {{"frames", 2400}});
	REQUIRE(lane("volume", false) != Json(nullptr));
	CHECK(writing(lane("volume", false)));
	const double maximum = run(client, "project.get").at("maxVolume").get<double>();
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", {{"type", "volume"}}}})
			  .at("parameter")
			  .at("value") == Approx(volumeAt(static_cast<double>(96 | (96 << 7)) / 16383.0, maximum)));
	input(client, Json::array({message(0x80, 0, 104, 0)}));
	CHECK(!writing(lane("volume", false)));

	// A fader nobody held can't tell when it is let go, so its pass goes on after the movement.
	input(client, Json::array({message(0xE0, 0, 64, 64)}));
	run(client, "audio.render", {{"frames", 2400}});
	CHECK(writing(lane("volume", false)));

	// The master fader's touch (note 112) does the same for the main mix bus's volume.
	input(client, Json::array({message(0x90, 0, 112, 127)}));
	input(client, Json::array({message(0xE0, 8, 100, 100)}));
	run(client, "audio.render", {{"frames", 2400}});
	REQUIRE(lane("volume", true) != Json(nullptr));
	CHECK(writing(lane("volume", true)));
	input(client, Json::array({message(0x80, 0, 112, 0)}));
	CHECK(!writing(lane("volume", true)));

	// With Enable Auto Select a touch still selects the strip's channel.
	run(client, "mackieControl.set", {{"device", 1}, {"autoSelect", true}});
	input(client, Json::array({message(0x90, 0, 104, 127)}));
	CHECK(list(client).at("selected") == 0);
	input(client, Json::array({message(0x80, 0, 104, 0)}));
	run(client, "transport.stop");
}

TEST_CASE("a Mackie Control fader's release keeps what its punch out wrote in the lane", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId main = mainMixBus(client);
	addDevice(client);
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "bus.set", {{"bus", main}, {"writeAutomation", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	const Json volume = {{"type", "volume"}};
	const ObjectId fader = run(client, "automationLane.add", {{"track", track}, {"target", volume}, {"write", true}})
							   .at("lane")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId mix = run(client, "automationLane.add", {{"bus", main}, {"target", volume}, {"write", true}})
							 .at("lane")
							 .at("id")
							 .get<ObjectId>();
	// The curves before: the old value from the start, and another one well behind where the faders are let go,
	// which the pass replaces while it writes. A track's lane is in its time base, a bus's in ticks.
	const auto oldCurve = [](Client& client, ObjectId lane, int64_t behind)
	{
		run(client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
						{{"position", behind}, {"value", -18.0}}}}});
	};
	const auto hasPoint = [](const std::vector<WrittenPoint>& points, int64_t position, double value)
	{
		return std::any_of(points.begin(), points.end(), [position, value](const WrittenPoint& point)
			{ return point.position == position && point.value == Approx(value); });
	};
	oldCurve(client, fader, 96000);
	oldCurve(client, mix, 10000000);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});

	// A release on its own, as touch mode nearly always has it: the fader writes while it is held and then lets
	// go, and what its punch out wrote stays, though nothing of that call set a value.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 104, 127)}));
	inputAt(client, 1000.0, Json::array({message(0xE0, 0, 0, 96)}));
	run(client, "audio.render", {{"frames", 2400}});
	const int64_t letGo = run(client, "transport.get").at("position").get<int64_t>();
	REQUIRE(writingLane(client, laneOf(client, track, false, volume)));
	const size_t step = run(client, "history.get").at("position").get<size_t>();
	inputAt(client, 2000.0, Json::array({message(0x80, 0, 104, 0)}));
	CHECK(!writingLane(client, laneOf(client, track, false, volume)));
	// The point past the punch out comes back, and the curve returns to the old value from where the fader was let
	// go, as touch mode asks (pp. 885, 894).
	const std::vector<WrittenPoint> after = pointsOf(laneOf(client, track, false, volume));
	CHECK(hasPoint(after, 96000, -18.0));
	CHECK(std::any_of(after.begin(), after.end(),
		[letGo](const WrittenPoint& point) { return point.position >= letGo && point.value == Approx(-6.0); }));
	CHECK(std::none_of(after.begin(), after.end(),
		[letGo](const WrittenPoint& point) { return point.position > letGo && point.value > -1.0; }));
	// The fader stood still for longer than a movement's pause before it was let go: its release still joins the
	// step of the drag, so that one Undo takes back both.
	CHECK(run(client, "history.get").at("position").get<size_t>() == step);

	// The same for the master fader, whose release is a bus's lane.
	inputAt(client, 4000.0, Json::array({message(0x90, 0, 112, 127)}));
	inputAt(client, 4000.0, Json::array({message(0xE0, 8, 0, 96)}));
	run(client, "audio.render", {{"frames", 2400}});
	REQUIRE(writingLane(client, laneOf(client, main, true, volume)));
	inputAt(client, 5000.0, Json::array({message(0x80, 0, 112, 0)}));
	CHECK(!writingLane(client, laneOf(client, main, true, volume)));
	const std::vector<WrittenPoint> mixAfter = pointsOf(laneOf(client, main, true, volume));
	CHECK(hasPoint(mixAfter, 10000000, -18.0));
	CHECK(std::any_of(mixAfter.begin(), mixAfter.end(),
		[](const WrittenPoint& point) { return point.position > 0 && point.value == Approx(-6.0); }));

	// A release that ends no pass makes no undo step: neither a fader's, which wrote nothing, nor a change of a
	// control that has no running pass.
	run(client, "transport.stop");
	const size_t idle = run(client, "history.get").at("position").get<size_t>();
	inputAt(client, 6000.0, Json::array({message(0x90, 0, 104, 127)}));
	inputAt(client, 6000.0, Json::array({message(0x80, 0, 104, 0)}));
	CHECK(run(client, "history.get").at("position").get<size_t>() == idle);
	const Json release = {{"changes",
		Json::array({{{"channel", added.at("channel").at("id")}, {"target", volume}, {"released", true}}})}};
	CHECK(run(client, "mackieControl.setChannels", release).at("applied") == 0);
	CHECK(run(client, "history.get").at("position").get<size_t>() == idle);
}

TEST_CASE("a Mackie Control release names the control that it lets go of", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	addDevice(client);
	const std::string needed = "release with a channel and a target or a bus";
	// A release needs its channel with the target, or its bus: the description says so, and the lane that it lets
	// go of can't be found without them.
	CHECK_THAT(reject(client, "mackieControl.setChannels",
				   {{"changes", Json::array({{{"channel", track.channel}, {"released", true}}})}}),
		ContainsSubstring(needed));
	// released false is no release, and a change with nothing else is refused too.
	CHECK_THAT(reject(client, "mackieControl.setChannels",
				   {{"changes", Json::array({{{"channel", track.channel}, {"released", false}}})}}),
		ContainsSubstring(needed));
	// A release of a control that no pass runs for applies nothing and changes nothing.
	const Json release = {
		{"changes", Json::array({{{"channel", track.channel}, {"target", {{"type", "volume"}}}, {"released", true}}})}};
	CHECK(run(client, "mackieControl.setChannels", release).at("applied") == 0);
}

TEST_CASE("the Mackie Control's FLIP fader lets go of the send that it wrote", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	addDevice(client);
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	// The send has a curve before, which the pass replaces while the fader writes it.
	const Json level = sendOf("sendLevel", 1);
	const ObjectId send = run(client, "automationLane.add", {{"track", track}, {"target", level}, {"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", send},
			{"points",
				{{{"position", 0}, {"value", -20.0}, {"shape", "step"}}, {{"position", 96000}, {"value", -40.0}}}}});
	run(client, "mackieControl.select", {{"track", track}});
	// LAST: the selected channel's sends; FLIP: they are on the faders.
	inputAt(client, 0.0,
		Json::array(
			{message(0x90, 0, 41, 127), message(0x80, 0, 41, 0), message(0x90, 0, 50, 127), message(0x80, 0, 50, 0)}));
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});

	// The fader writes the send's level while it is held, and its release lets go of that level: no pass of the
	// strip's volume runs, and the send's pass is the one that punches out.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 104, 127)}));
	inputAt(client, 1000.0, Json::array({message(0xE0, 0, 0, 96)}));
	run(client, "audio.render", {{"frames", 2400}});
	REQUIRE(writingLane(client, laneOf(client, track, false, level)));
	inputAt(client, 2000.0, Json::array({message(0x80, 0, 104, 0)}));
	CHECK(!writingLane(client, laneOf(client, track, false, level)));
	const std::vector<WrittenPoint> sendPoints = pointsOf(laneOf(client, track, false, level));
	CHECK(std::any_of(sendPoints.begin(), sendPoints.end(),
		[](const WrittenPoint& point) { return point.position == 96000 && point.value == Approx(-40.0); }));
	CHECK(std::any_of(sendPoints.begin(), sendPoints.end(),
		[](const WrittenPoint& point) { return point.position > 0 && point.value == Approx(-20.0); }));
}

TEST_CASE("a Mackie Control fader keeps the other strip's pass when the bank shifts while it is held", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	std::vector<TestTrack> tracks;
	tracks.reserve(16);
	for (int index = 0; index < 16; ++index)
		tracks.push_back(addTrack(client));
	addDevice(client);
	const TestTrack first = tracks[0];
	const TestTrack other = tracks[8]; // what strip 0 shows after BANK RIGHT
	const Json volume = {{"type", "volume"}};
	for (const TestTrack& track : {first, other})
	{
		run(client, "track.set", {{"track", track.track}, {"writeAutomation", true}});
		run(client, "automationLane.add", {{"track", track.track}, {"target", volume}, {"write", true}});
	}
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1024}});
	// The other channel's pass comes from the mouse, whose control is held.
	run(client, "channel.set", {{"channel", other.channel}, {"volume", -6.0}});
	REQUIRE(writingLane(client, laneOf(client, other.track, false, volume)));
	// The fader of strip 0 writes its channel's volume while it is held.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 104, 127)}));
	inputAt(client, 1000.0, Json::array({message(0xE0, 0, 0, 32)}));
	run(client, "audio.render", {{"frames", 1024}});
	REQUIRE(writingLane(client, laneOf(client, first.track, false, volume)));
	// BANK RIGHT: strip 0 shows the other channel now, and the release lets go of the channel that the fader
	// wrote, not of the one that the strip shows.
	inputAt(client, 1500.0, Json::array({message(0x90, 0, 47, 127), message(0x80, 0, 47, 0)}));
	CHECK(list(client).at("bank") == 8);
	inputAt(client, 2000.0, Json::array({message(0x80, 0, 104, 0)}));
	CHECK(!writingLane(client, laneOf(client, first.track, false, volume)));
	CHECK(writingLane(client, laneOf(client, other.track, false, volume)));
}

TEST_CASE("a Mackie Control fader whose device went away writes unheld", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	addDevice(client, "dummy/in/Keys");
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	const Json volume = {{"type", "volume"}};
	run(client, "transport.set", {{"left", 0}, {"right", 1920}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1024}});

	// The fader is held, and its device gets no input any more: it counts as let go, so that its lane is not
	// blocked when playback jumps.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 104, 127)}));
	run(client, "mackieControl.set", {{"device", 1}, {"input", ""}});
	inputAt(client, 1000.0, Json::array({message(0xE0, 0, 0, 32)}));
	run(client, "audio.render", {{"frames", 1024}}); // the cycle jumped back
	REQUIRE(run(client, "transport.get").at("position").get<int64_t>() < 1920);
	inputAt(client, 1500.0, Json::array({message(0xE0, 0, 0, 64)}));
	CHECK(writingLane(client, laneOf(client, track, false, volume)));
	CHECK(!pointsOf(laneOf(client, track, false, volume)).empty());
}

TEST_CASE("only the first Mackie Control device's master fader has a touch", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const ObjectId main = mainMixBus(client);
	addTrack(client);
	addDevice(client, "dummy/in/Keys");
	addDevice(client, "dummy/in/Second");
	run(client, "bus.set", {{"bus", main}, {"writeAutomation", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	const Json volume = {{"type", "volume"}};
	run(client, "automationLane.add", {{"bus", main}, {"target", volume}, {"write", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 1024}});
	// The main mix's pass comes from the mouse.
	run(client, "bus.set", {{"bus", main}, {"volume", -6.0}});
	REQUIRE(writingLane(client, laneOf(client, main, true, volume)));

	// Note 112 of the second device is nothing: only the first device's fader 9 moves the main mix, so its touch
	// and its release let go of nothing.
	inputAt(client, 1000.0, Json::array({message(0x90, 0, 112, 127, "dummy/in/Second")}));
	inputAt(client, 1000.0, Json::array({message(0xE0, 8, 0, 96, "dummy/in/Second")}));
	inputAt(client, 2000.0, Json::array({message(0x80, 0, 112, 0, "dummy/in/Second")}));
	CHECK(writingLane(client, laneOf(client, main, true, volume)));

	// The first device's master fader writes while it is held, and its release punches that pass out.
	inputAt(client, 3000.0, Json::array({message(0x90, 0, 112, 127)}));
	inputAt(client, 3000.0, Json::array({message(0xE0, 8, 0, 96)}));
	run(client, "audio.render", {{"frames", 1024}});
	inputAt(client, 4000.0, Json::array({message(0x80, 0, 112, 0)}));
	CHECK(!writingLane(client, laneOf(client, main, true, volume)));
}
