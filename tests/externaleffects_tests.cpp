// SPDX-License-Identifier: GPL-3.0-or-later
// External effects (#1867, docs/features/external-hardware.md) over the dummy device's loopback, a cable from each
// output to the input of the same number: what a slot sends comes back a round trip later, in line with the other
// tracks; measuring the hardware's own delay, the setup in the user settings, and projects whose effect isn't there;
// and exports, freezes and renders in place through the hardware, for which audio.render drives the device.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/processors/gainpan.h"
#include "platform/audio/dummydevice.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

namespace
{
	constexpr int64_t g_roundTrip = 256; // the loopback's
	constexpr int64_t g_ramp = 1000;     // frames of the event that the tracks play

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
		INFO(command << " returned " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	float ramp(int64_t frame)
	{
		return frame >= 0 && frame < g_ramp ? static_cast<float>(frame + 1) / 65536.0f : 0.0f;
	}

	// A device with a clock of its own, as hardware has: the engine doesn't know it as the dummy device. Its outputs
	// come back at its inputs, as in Rig.
	class ClockedBackend final : public gnubase::audio::DummyBackend
	{
	public:
		std::string name() const override { return "clocked"; }
		std::unique_ptr<gnubase::audio::Device> open(const gnubase::audio::DeviceConfig& /*config*/) override
		{
			auto device =
				std::make_unique<gnubase::audio::DummyDevice>(gnubase::audio::DeviceFormat{48000.0, 64, 4, 4}, 0);
			device->setLatency({100, 156}, true);
			return device;
		}
	};

	std::vector<std::unique_ptr<gnubase::audio::Backend>> clockedBackends()
	{
		std::vector<std::unique_ptr<gnubase::audio::Backend>> backends;
		backends.push_back(std::make_unique<ClockedBackend>());
		return backends;
	}

	// Four outputs, each looped back into the input of its number, of which the main mix takes the first two.
	struct Rig
	{
		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};
		std::vector<std::string> inputs;
		std::vector<std::string> outputs;
		ObjectId lastTrack = 0; // the one addTrack added last

		// With clocked the device runs by its own clock once it starts, and audio.render can't drive it.
		explicit Rig(bool clocked = false)
			: engine(clocked ? clockedBackends() : gnubase::audio::makeBackends(), dir.path())
		{
			if (clocked)
				run(client, "audio.setDevice", {{"backend", "clocked"}});
			else
				openDevice();
			const Json ports = run(client, "audio.ports");
			for (const Json& port : ports.at("inputs"))
				inputs.push_back(port.at("name").get<std::string>());
			for (const Json& port : ports.at("outputs"))
				outputs.push_back(port.at("name").get<std::string>());
		}

		// Again, with nothing played or captured yet.
		void openDevice()
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100},
					{"outputLatency", 156}, {"loopback", true}, {"captureSeconds", 1}});
			m_position = 0;
		}

		// The job at its end, while audio.render drives the device: a render through external hardware goes along with
		// it block by block, however fast the threads are.
		Json drive(const Json& job)
		{
			for (;;)
			{
				Json now = run(client, "job.get", {{"job", job.at("id")}}).at("job");
				if (now.at("state") != "running")
					return now;
				run(client, "audio.render", {{"frames", 4096}});
			}
		}

		// Drives the job until its render plays, which it does for as long as its range is.
		void driveUntilRendering(const Json& job)
		{
			for (;;)
			{
				const Json now = run(client, "job.get", {{"job", job.at("id")}}).at("job");
				INFO(now.dump());
				REQUIRE(now.at("state") == "running");
				if (now.value("detail", std::string()) == "Rendering audio")
					return;
				run(client, "audio.render", {{"frames", 64}});
			}
		}

		// Exports a range as 32-bit float files in a folder of their own.
		Json exportJob(int64_t start, int64_t end, Json parameters = Json::object())
		{
			const Json range = {{"folder", (dir.path() / ("out" + std::to_string(++m_exports))).u8string()},
				{"name", "mix"}, {"start", start}, {"end", end}, {"sampleFormat", "float32"}};
			parameters.update(range);
			return run(client, "mixdown.export", std::move(parameters)).at("job");
		}

		// The first channel of the first file of an export that is done.
		static std::vector<float> exported(const Json& job)
		{
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			const gnubase::test::Audio audio = gnubase::test::readWav(
				std::filesystem::u8path(job.at("result").at("files").at(0).at("path").get<std::string>()));
			std::vector<float> samples;
			for (size_t i = 0; i < audio.samples.size(); i += static_cast<size_t>(audio.channels))
				samples.push_back(audio.samples[i]);
			return samples;
		}

		// A stereo effect on the ports 3 and 4: with the loopback, hardware that changes nothing and has no delay.
		void addEffect(const std::string& name)
		{
			run(client, "externalEffect.add",
				{{"name", name}, {"sendPorts", {outputs.at(2), outputs.at(3)}},
					{"returnPorts", {inputs.at(2), inputs.at(3)}}});
		}

		// A track that plays the ramp from the project's start, a stereo one inverted on the right; returns its
		// channel.
		ObjectId addTrack(int channels = 2)
		{
			ObjectId& clip = m_clips[channels];
			if (clip == 0)
			{
				gnubase::test::Audio audio;
				audio.channels = channels;
				audio.sampleRate = 48000;
				for (int64_t f = 0; f < g_ramp; ++f)
					for (int c = 0; c < channels; ++c)
						audio.samples.push_back(c == 0 ? ramp(f) : -ramp(f));
				const std::filesystem::path file = dir.path() / ("ramp" + std::to_string(channels) + ".wav");
				gnubase::test::writeWav(file, audio);
				const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
				clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
			}
			const Json added =
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", channels}});
			lastTrack = added.at("track").at("id").get<ObjectId>();
			run(client, "audioEvent.add",
				{{"track", lastTrack}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", g_ramp}});
			return added.at("channel").at("id").get<ObjectId>();
		}

		ObjectId insert(ObjectId channel, const std::string& name, const std::string& status = "active")
		{
			const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "external:" + name}});
			const auto id = slot.at("slot").at("id").get<ObjectId>();
			waitForPlugin(client, id, status);
			return id;
		}

		// The output that the project plays from its start, once whatever played before has come back.
		std::vector<float> play(int channel = 0)
		{
			constexpr int64_t frames = 2048;
			run(client, "transport.stop");
			run(client, "transport.locate", {{"position", 0}});
			run(client, "audio.render", {{"frames", frames}});
			m_position += frames;
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames}});
			const Json captured =
				run(client, "audio.capture", {{"channel", channel}, {"start", m_position}, {"frames", frames}});
			m_position += frames;
			return captured.at("samples").get<std::vector<float>>();
		}

	private:
		std::map<int, ObjectId> m_clips; // the ramp by its channels
		int64_t m_position = 0;
		int m_exports = 0;
	};
}

TEST_CASE("an external effect's return is its send, a round trip later, in line with the other tracks", "[integration]")
{
	for (const int threads : {1, 4})
	{
		CAPTURE(threads);
		Rig rig;
		run(rig.client, "audio.setProcessing", {{"threads", threads}});
		rig.addEffect("Reverb");
		rig.addTrack();
		const ObjectId slot = rig.insert(rig.addTrack(), "Reverb");
		CHECK(run(rig.client, "plugin.get", {{"slot", slot}}).at("slot").at("name") == "Reverb");

		// What it sends leaves at once, and both tracks are late by the round trip.
		const std::vector<float> sent = rig.play(2);
		for (int64_t f = 0; f < g_ramp; ++f)
			REQUIRE(sent.at(static_cast<size_t>(f)) == ramp(f));
		std::vector<float> played = rig.play();
		for (int64_t f = 0; f < g_ramp + g_roundTrip; ++f)
		{
			CAPTURE(f);
			REQUIRE(played.at(static_cast<size_t>(f)) == 2.0f * ramp(f - g_roundTrip));
		}

		// Bypassed it keeps its place in time.
		run(rig.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
		run(rig.client, "externalEffect.set", {{"name", "Reverb"}, {"returnGain", -144.0}});
		CHECK(rig.play() == played);
		run(rig.client, "plugin.set", {{"slot", slot}, {"bypass", false}});
		played = rig.play();
		CHECK_THAT(played.at(g_roundTrip + 500), WithinAbs(ramp(500), 1e-6));
	}
}

TEST_CASE("an external effect's delay and gains apply while it is in use", "[integration]")
{
	Rig rig;
	rig.addEffect("Delay");
	rig.addTrack();
	const ObjectId slot = rig.insert(rig.addTrack(), "Delay");

	// Hardware that takes 48 frames more: here it doesn't, so its return comes that much ahead of the other track.
	run(rig.client, "externalEffect.set", {{"name", "Delay"}, {"delay", 1.0}});
	waitForPlugin(rig.client, slot);
	std::vector<float> played = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
		REQUIRE(played.at(static_cast<size_t>(f + g_roundTrip)) == ramp(f) + ramp(f - 48));

	run(rig.client, "externalEffect.set",
		{{"name", "Delay"}, {"delay", 0.0}, {"sendGain", -6.0}, {"returnGain", 12.0}});
	waitForPlugin(rig.client, slot);
	played = rig.play();
	CHECK_THAT(played.at(g_roundTrip + 500), WithinAbs(ramp(500) * (1.0 + std::pow(10.0, 6.0 / 20.0)), 1e-6));

	// A new latency of the device moves the compensation along.
	run(rig.client, "externalEffect.set", {{"name", "Delay"}, {"sendGain", 0.0}, {"returnGain", 0.0}});
	run(rig.client, "audio.updateLatency", {{"inputLatency", 200}});
	waitForPlugin(rig.client, slot);
	CHECK(rig.play().at(356 + 500) == 2.0f * ramp(500));
}

TEST_CASE("a mono external effect takes both channels of a stereo slot and returns to both", "[integration]")
{
	Rig rig;
	run(rig.client, "externalEffect.add",
		{{"name", "Mono"}, {"sendPorts", {rig.outputs.at(2)}}, {"returnPorts", {rig.inputs.at(2)}}});
	const ObjectId channel = rig.addTrack();
	const Json gain = run(rig.client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}});
	const ObjectId slot = gain.at("slot").at("id").get<ObjectId>();
	waitForPlugin(rig.client, slot);
	rig.insert(channel, "Mono");
	// The ramp's right channel is its left one inverted, so their average is silence.
	CHECK(rig.play(0).at(g_roundTrip + 500) == 0.0f);
	// With the left channel alone, half of it is sent and comes back on both channels.
	run(rig.client, "parameter.set",
		{{"channel", channel},
			{"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", processors::GainPan::Pan}}},
			{"value", -1.0}});
	for (const int output : {0, 1})
	{
		CAPTURE(output);
		CHECK_THAT(rig.play(output).at(g_roundTrip + 500), WithinAbs(ramp(500) / 2.0, 1e-6));
	}
}

TEST_CASE("a stereo external effect takes a mono slot on both sends and returns the average", "[integration]")
{
	Rig rig;
	rig.addEffect("Stereo");
	const ObjectId channel = rig.addTrack(1);
	const float dry = rig.play().at(500);
	REQUIRE(dry > 0.0f);
	const ObjectId slot = rig.insert(channel, "Stereo");
	for (const int port : {2, 3})
	{
		CAPTURE(port);
		CHECK(rig.play(port).at(500) == ramp(500));
	}
	CHECK_THAT(rig.play().at(g_roundTrip + 500), WithinAbs(dry, 1e-6));
	// With silence on one return, half of the other is left.
	run(rig.client, "externalEffect.set", {{"name", "Stereo"}, {"returnPorts", {rig.inputs.at(2), ""}}});
	waitForPlugin(rig.client, slot);
	CHECK_THAT(rig.play().at(g_roundTrip + 500), WithinAbs(dry / 2.0, 1e-6));
}

TEST_CASE("an external effect on an effect channel is a send effect", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId effect =
		run(rig.client, "track.add", {{"type", "effect"}, {"channels", 2}}).at("channel").at("id").get<ObjectId>();
	rig.insert(effect, "Reverb");
	const ObjectId channel = rig.addTrack();
	const std::vector<float> before = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
		REQUIRE(before.at(static_cast<size_t>(f + g_roundTrip)) == ramp(f));
	run(rig.client, "channel.set",
		{{"channel", channel}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}}}});
	const std::vector<float> sent = rig.play(2);
	const std::vector<float> played = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(sent.at(static_cast<size_t>(f)) == ramp(f));
		REQUIRE(played.at(static_cast<size_t>(f + g_roundTrip)) == 2.0f * ramp(f)); // the track and the return
	}
}

TEST_CASE("slots with the same external effect add up their sends and each get the whole return", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId first = rig.addTrack();
	const ObjectId second = rig.addTrack();
	rig.insert(first, "Reverb");
	rig.insert(second, "Reverb");
	const std::vector<float> sent = rig.play(2);
	std::vector<float> played = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(sent.at(static_cast<size_t>(f)) == 2.0f * ramp(f));
		REQUIRE(played.at(static_cast<size_t>(f + g_roundTrip)) == 4.0f * ramp(f));
	}
	// Without the second track's output the first one's return still has both.
	run(rig.client, "channel.set", {{"channel", second}, {"mute", true}});
	played = rig.play();
	CHECK(played.at(g_roundTrip + 500) == 2.0f * ramp(500));
}

TEST_CASE("measuring an external effect's delay finds what the hardware adds to the round trip", "[integration]")
{
	Rig rig;
	const std::string missing = "externalEffect.measureDelay";
	CHECK_THAT(reject(rig.client, missing, {{"name", "Box"}}), ContainsSubstring("no external effect"));
	// The hardware: a track that takes input 3 and plays it on output 4, so that it comes back another round trip
	// later.
	const Json in =
		run(rig.client, "bus.add", {{"direction", "input"}, {"format", "mono"}, {"ports", {rig.inputs.at(2)}}});
	const Json out =
		run(rig.client, "bus.add", {{"direction", "output"}, {"format", "mono"}, {"ports", {rig.outputs.at(3)}}});
	const Json box = run(rig.client, "track.add", {{"type", "audio"}, {"channels", 1}});
	run(rig.client, "channel.set",
		{{"channel", box.at("channel").at("id")}, {"input", in.at("bus").at("id")}, {"output", out.at("bus").at("id")},
			{"monitor", true}});
	run(rig.client, "midiDevice.install", {{"name", "Rack"}});
	run(rig.client, "externalEffect.add",
		{{"name", "Box"}, {"sendPorts", {rig.outputs.at(2)}}, {"returnPorts", {rig.inputs.at(3)}},
			{"midiDevice", "Rack"}});
	CHECK_THAT(reject(rig.client, missing, {{"name", "Box"}}), ContainsSubstring("isn't running"));

	run(rig.client, "audio.start");
	Json job = run(rig.client, "externalEffect.measureDelay", {{"name", "Box"}}).at("job");
	CHECK(gnubase::test::waitForEvent(rig.client, "externalEffect.measuring") ==
		Json{{"name", "Box"}, {"midiDevice", "Rack"}});
	job = gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const double expected = static_cast<double>(g_roundTrip) / 48.0;
	CHECK_THAT(job.at("result").at("effect").at("delay").get<double>(), WithinAbs(expected, 1e-9));
	CHECK_THAT(run(rig.client, "externalEffect.list").at("effects").at(0).at("delay").get<double>(),
		WithinAbs(expected, 1e-9));

	// Nothing comes back, and a device that stops ends the measurement.
	run(rig.client, "channel.set", {{"channel", box.at("channel").at("id")}, {"monitor", false}});
	job = run(rig.client, "externalEffect.measureDelay", {{"name", "Box"}}).at("job");
	job = gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>());
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("no signal came back"));
	run(rig.client, "audio.stop");
	run(rig.client, "audio.updateLatency", {{"inputLatency", 65536}, {"outputLatency", 65536}});
	run(rig.client,
		"audio.start"); // now a measurement takes over six seconds, so it still runs when the next calls come
	job = run(rig.client, "externalEffect.measureDelay", {{"name", "Box"}}).at("job");
	CHECK_THAT(reject(rig.client, missing, {{"name", "Box"}}), ContainsSubstring("already"));
	run(rig.client, "audio.stop");
	job = gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>());
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("device stopped"));
}

TEST_CASE("external effects are kept in the user settings, and a project keeps one that isn't set up", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	CHECK_THAT(reject(client, "externalEffect.set", {{"name", "Plate"}}), ContainsSubstring("no external effect"));
	const Json added = run(client, "externalEffect.add", {{"name", "Plate"}}).at("effect");
	CHECK(added.at("sendPorts") == Json{"", ""});
	CHECK(added.at("delay") == 0.0);
	// Channels without a port aren't missing one.
	CHECK(run(client, "externalEffect.list").at("effects").at(0).at("missingPorts") ==
		Json{{"send", Json::array()}, {"return", Json::array()}});
	CHECK_THAT(reject(client, "externalEffect.add", {{"name", "Plate"}}), ContainsSubstring("already"));
	reject(client, "externalEffect.set", {{"name", "Plate"}, {"sendPorts", Json::array()}});
	reject(client, "externalEffect.set", {{"name", "Plate"}, {"returnGain", 30.0}});
	run(client, "externalEffect.set",
		{{"name", "Plate"}, {"sendPorts", {rig.outputs.at(2), "Gone 1"}},
			{"returnPorts", {rig.inputs.at(2), rig.inputs.at(3)}}, {"delay", 2.5}});
	const ObjectId channel = rig.addTrack();
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", channel}, {"plugin", "external:Spring"}}),
		ContainsSubstring("no external effect Spring"));
	const ObjectId slot = rig.insert(channel, "Plate");
	const Json listed = run(client, "externalEffect.list");
	REQUIRE(listed.at("effects").size() == 1);
	CHECK(listed.at("effects").at(0).at("used") == true);
	CHECK(listed.at("effects").at(0).at("missingPorts") == Json{{"send", {"Gone 1"}}, {"return", Json::array()}});
	CHECK(listed.at("missing").empty());

	// Another engine on the same settings has it.
	{
		Engine second(gnubase::audio::makeBackends(), rig.dir.path());
		Client other(second);
		const Json again = run(other, "externalEffect.list").at("effects").at(0);
		CHECK(again.at("name") == "Plate");
		CHECK(again.at("delay") == 2.5);
		CHECK(again.at("used") == false);
	}

	// Without it the project loads, keeps the slot and passes the audio on in time; setting it up connects it again.
	const std::string file = (rig.dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "externalEffect.remove", {{"name", "Plate"}});
	reject(client, "externalEffect.remove", {{"name", "Plate"}});
	run(client, "project.load", {{"path", file}});
	waitForPlugin(client, slot, "unavailable");
	CHECK(run(client, "plugin.get", {{"slot", slot}}).at("slot").at("plugin") == "external:Plate");
	CHECK(run(client, "externalEffect.list").at("missing") == Json{"Plate"});
	CHECK(rig.play().at(500) == ramp(500));
	rig.addEffect("Plate");
	waitForPlugin(client, slot);
	CHECK(rig.play().at(g_roundTrip + 500) == ramp(500));
}

TEST_CASE(
	"an external effect keeps the MIDI device it is associated with in its settings and favorites", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	run(client, "midiDevice.install", {{"name", "Rack"}});
	const Json added = run(client, "externalEffect.add", {{"name", "Box"}, {"midiDevice", "Rack"}}).at("effect");
	CHECK(added.at("midiDevice") == "Rack");
	CHECK(run(client, "externalEffect.list").at("effects").at(0).at("midiDevice") == "Rack");

	// Favorites keep the MIDI device, and recalling one sets it up again.
	const Json kept = run(client, "externalEffect.saveFavorite", {{"name", "Box"}}).at("effect");
	CHECK(kept.at("midiDevice") == "Rack");
	run(client, "externalEffect.set", {{"name", "Box"}, {"midiDevice", ""}});
	CHECK(run(client, "externalEffect.list").at("effects").at(0).at("midiDevice").get<std::string>().empty());
	CHECK(run(client, "externalEffect.applyFavorite", {{"name", "Box"}}).at("effect").at("midiDevice") == "Rack");

	// An association stays when its MIDI device is removed.
	run(client, "midiDevice.remove", {{"name", "Rack"}});
	CHECK(run(client, "externalEffect.list").at("effects").at(0).at("midiDevice") == "Rack");

	// Settings entries from before the association still load, with no MIDI device.
	const Json old = {
		{"sendPorts", {""}}, {"returnPorts", {""}}, {"delay", 0.0}, {"sendGain", 0.0}, {"returnGain", 0.0}};
	run(client, "settings.set", {{"key", "audio.externalEffects"}, {"value", {{"Box", old}}}});
	CHECK(run(client, "externalEffect.list").at("effects").at(0).at("midiDevice").get<std::string>().empty());
}

TEST_CASE("an external effect's settings are kept as a favorite and set up again from it", "[integration]")
{
	Rig rig;
	Client& client = rig.client;
	const Json unit = {{"name", "Multi"}};
	CHECK_THAT(reject(client, "externalEffect.saveFavorite", unit), ContainsSubstring("no external effect Multi"));
	CHECK_THAT(reject(client, "externalEffect.applyFavorite", unit), ContainsSubstring("no external effect favorite"));
	CHECK_THAT(reject(client, "externalEffect.removeFavorite", unit), ContainsSubstring("no external effect favorite"));
	rig.addEffect("Multi");
	run(client, "externalEffect.set", {{"name", "Multi"}, {"delay", 3.0}, {"returnGain", -6.0}});
	const Json kept = run(client, "externalEffect.saveFavorite", unit).at("effect");
	CHECK(kept.at("delay") == 3.0);
	CHECK(run(client, "externalEffect.list").at("favorites") == Json::array({kept}));

	// Neither a change of the effect nor its removal touches the favorite, which replaces the settings or sets the
	// effect up again.
	run(client, "externalEffect.set", {{"name", "Multi"}, {"sendPorts", {""}}, {"delay", 0.0}});
	CHECK(run(client, "externalEffect.applyFavorite", unit).at("effect") == kept);
	const auto effect = [&client] { return client.call("settings.get", {{"key", "audio.externalEffects"}}).value; };
	CHECK(effect().at("value").at("Multi").at("sendPorts") == kept.at("sendPorts"));
	CHECK(effect().at("value").at("Multi").at("delay") == 3.0);
	run(client, "externalEffect.remove", unit);
	CHECK(effect().at("value").empty());
	run(client, "externalEffect.applyFavorite", unit);
	CHECK(effect().at("value").at("Multi").at("returnGain") == -6.0);

	// Another engine on the same settings has it, until it is removed.
	Engine second(gnubase::audio::makeBackends(), rig.dir.path());
	Client other(second);
	CHECK(run(other, "externalEffect.list").at("favorites") == Json::array({kept}));
	run(client, "externalEffect.removeFavorite", unit);
	CHECK(run(client, "externalEffect.list").at("favorites").empty());
	CHECK(run(client, "externalEffect.list").at("effects").size() == 1);
}

TEST_CASE("an export has what an external effect returns, in line with the other tracks", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	rig.addTrack();
	const ObjectId slot = rig.insert(rig.addTrack(), "Reverb");
	// The project plays through the same hardware when the export begins, which has it to itself from then on.
	run(rig.client, "transport.set", {{"cycle", true}, {"left", 0}, {"right", g_ramp}});
	run(rig.client, "transport.play");
	run(rig.client, "audio.render", {{"frames", 4096}});
	std::vector<float> file = Rig::exported(rig.drive(rig.exportJob(0, g_ramp + 200)));
	REQUIRE(file.size() == g_ramp + 200);
	for (int64_t f = 0; f < g_ramp + 200; ++f)
	{
		CAPTURE(f);
		REQUIRE(file.at(static_cast<size_t>(f)) == 2.0f * ramp(f));
	}
	run(rig.client, "transport.stop");
	run(rig.client, "transport.set", {{"cycle", false}});

	// A later range has the same audio, also as a real-time export. Hardware that takes 48 frames more: here it
	// doesn't, so its return comes that much ahead of the other track.
	run(rig.client, "externalEffect.set", {{"name", "Reverb"}, {"delay", 1.0}});
	waitForPlugin(rig.client, slot);
	file = Rig::exported(rig.drive(rig.exportJob(200, 800, {{"realTime", true}})));
	REQUIRE(file.size() == 600);
	for (int64_t f = 0; f < 600; ++f)
	{
		CAPTURE(f);
		REQUIRE(file.at(static_cast<size_t>(f)) == ramp(200 + f) + ramp(200 + f + 48));
	}

	// Afterwards the project has the hardware back.
	run(rig.client, "externalEffect.set", {{"name", "Reverb"}, {"delay", 0.0}});
	rig.openDevice();
	waitForPlugin(rig.client, slot);
	CHECK(rig.play().at(g_roundTrip + 500) == 2.0f * ramp(500));

	// Bypassed, nothing drives the device: the export doesn't wait for it.
	run(rig.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	const Json job = rig.exportJob(0, 480);
	file = Rig::exported(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>()));
	CHECK(file.at(400) == 2.0f * ramp(400));
}

TEST_CASE("an export plays through external effects after one another", "[integration]")
{
	Rig rig;
	for (const size_t port : {size_t{2}, size_t{3}})
		run(rig.client, "externalEffect.add",
			{{"name", "Box " + std::to_string(port)}, {"sendPorts", {rig.outputs.at(port)}},
				{"returnPorts", {rig.inputs.at(port)}}});
	const ObjectId channel = rig.addTrack(1);
	const ObjectId group =
		run(rig.client, "track.add", {{"type", "group"}, {"channels", 1}}).at("channel").at("id").get<ObjectId>();
	run(rig.client, "channel.set", {{"channel", channel}, {"output", group}});
	rig.insert(channel, "Box 2");
	rig.insert(group, "Box 3");
	// The group's is within the limit of Constrain Delay Compensation, but for what the render buffers.
	run(rig.client, "settings.set", {{"key", "audio.constrainLatencyThreshold"}, {"value", 100.0}});
	run(rig.client, "settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	const std::vector<float> file =
		Rig::exported(rig.drive(rig.exportJob(0, g_ramp, {{"channels", {group}}, {"point", "inserts"}})));
	REQUIRE(file.size() == g_ramp);
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(file.at(static_cast<size_t>(f)) == ramp(f));
	}
}

TEST_CASE("an export through external hardware ends when it is cancelled or the device goes", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId slot = rig.insert(rig.addTrack(), "Reverb");
	Json job = rig.exportJob(0, 480000);
	rig.driveUntilRendering(job);
	run(rig.client, "job.cancel", {{"job", job.at("id")}});
	CHECK(rig.drive(job).at("state") == "cancelled");

	job = rig.exportJob(0, 480000);
	rig.driveUntilRendering(job);
	run(rig.client, "audio.simulateOverload");
	job = rig.drive(job);
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("dropout"));

	job = rig.exportJob(0, 480000);
	rig.driveUntilRendering(job);
	run(rig.client, "audio.updateLatency", {{"inputLatency", 200}});
	job = rig.drive(job);
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("latency changed"));

	job = rig.exportJob(0, 480000);
	rig.driveUntilRendering(job);
	rig.openDevice();
	job = rig.drive(job);
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("the audio device stopped"));

	// None of them keeps the hardware.
	waitForPlugin(rig.client, slot);
	CHECK(Rig::exported(rig.drive(rig.exportJob(0, g_ramp))).at(500) == ramp(500));
}

TEST_CASE("exports through external hardware take turns", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	rig.insert(rig.addTrack(), "Reverb");
	const Json first = rig.exportJob(0, 600);
	const Json second = rig.exportJob(100, g_ramp);
	CHECK(Rig::exported(rig.drive(first)).at(500) == ramp(500));
	CHECK(Rig::exported(rig.drive(second)).at(500) == ramp(600));
}

TEST_CASE("an export through an external effect needs a device that runs", "[integration][realtime]")
{
	Rig rig(true);
	rig.addEffect("Reverb");
	const ObjectId dry = rig.addTrack();
	const ObjectId wet = rig.addTrack();
	const ObjectId group =
		run(rig.client, "track.add", {{"type", "group"}, {"channels", 2}}).at("channel").at("id").get<ObjectId>();
	run(rig.client, "channel.set", {{"channel", wet}, {"output", group}});
	rig.insert(group, "Reverb");
	Json request = {{"folder", (rig.dir.path() / "out").u8string()}, {"name", "mix"}, {"start", 0}, {"end", 480}};
	CHECK_THAT(reject(rig.client, "mixdown.export", request),
		ContainsSubstring("external effect") && ContainsSubstring("start the device"));
	// So does a complete signal path through one, at once, but not one without.
	request["processing"] = "completeSignalPath";
	request["channels"] = {dry, wet};
	CHECK_THAT(reject(rig.client, "mixdown.export", request), ContainsSubstring("external effect"));
	Json job = rig.exportJob(0, 480, {{"processing", "completeSignalPath"}, {"channels", Json::array({dry})}});
	CHECK(Rig::exported(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>())).at(400) == ramp(400));

	run(rig.client, "audio.start");
	job = rig.exportJob(0, g_ramp);
	CHECK(
		Rig::exported(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>())).at(500) == 2.0f * ramp(500));
	job = rig.exportJob(0, g_ramp, {{"processing", "completeSignalPath"}, {"channels", {dry, wet}}});
	job = gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>());
	CHECK(Rig::exported(job).at(500) == ramp(500));
	CHECK(job.at("result").at("files").size() == 2);
}

TEST_CASE("measuring a delay and an export through external hardware don't overlap", "[integration][realtime]")
{
	Rig rig(true);
	rig.addEffect("Reverb");
	rig.insert(rig.addTrack(), "Reverb");
	run(rig.client, "audio.start");

	// An export that starts during a measurement waits for it.
	const Json measurement = run(rig.client, "externalEffect.measureDelay", {{"name", "Reverb"}}).at("job");
	Json job = rig.exportJob(0, g_ramp);
	CHECK_THAT(reject(rig.client, "externalEffect.measureDelay", {{"name", "Reverb"}}), ContainsSubstring("already"));
	const Json measured = gnubase::test::waitForJob(rig.client, measurement.at("id").get<uint64_t>());
	INFO(measured.dump());
	REQUIRE(measured.at("state") == "done");
	CHECK(measured.at("result").at("effect").at("delay") == 0.0);
	CHECK(Rig::exported(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>())).at(500) == ramp(500));

	// While one plays, there is no measurement.
	job = rig.exportJob(0, 4800000);
	for (Json now = job; now.value("detail", std::string()) != "Rendering audio";
		now = run(rig.client, "job.get", {{"job", job.at("id")}}).at("job"))
	{
		INFO(now.dump());
		REQUIRE(now.at("state") == "running");
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CHECK_THAT(reject(rig.client, "externalEffect.measureDelay", {{"name", "Reverb"}}),
		ContainsSubstring("a render plays through the external hardware"));
	run(rig.client, "job.cancel", {{"job", job.at("id")}});
	CHECK(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>()).at("state") == "cancelled");
}

TEST_CASE("a project preview through an external effect needs its hardware only where it holds it", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId channel = rig.addTrack();
	const ObjectId slot = rig.insert(channel, "Reverb");
	const Json job = run(rig.client, "project.createPreview").at("job");
	CHECK(job.at("kind") == "project.createPreview");
	run(rig.client, "job.cancel", {{"job", job.at("id")}});
	CHECK(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>()).at("state") == "cancelled");
	CHECK(run(rig.client, "project.preview").at("available") == false);

	// On a track that another one's solo silences, it isn't missing from the preview.
	const ObjectId other = rig.addTrack();
	run(rig.client, "channel.set", {{"channel", other}, {"solo", true}});
	CHECK(run(rig.client, "project.createPreview").at("seconds") == 5.0);
	run(rig.client, "channel.set", {{"channel", other}, {"solo", false}});
	run(rig.client, "project.removePreview");

	run(rig.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	CHECK(run(rig.client, "project.createPreview").at("seconds") == 5.0);
	CHECK(run(rig.client, "project.preview").at("available") == true);
}

TEST_CASE("a render from inside a channel plays only through the external effects before the point", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId channel = rig.addTrack();
	rig.insert(channel, "Reverb");
	const ObjectId group =
		run(rig.client, "track.add", {{"type", "group"}, {"channels", 2}}).at("channel").at("id").get<ObjectId>();
	run(rig.client, "channel.set", {{"channel", channel}, {"output", group}});
	// Without the hardware the export doesn't wait for the device, which nothing drives then.
	const auto without = [&rig](const Json& channels, const char* point)
	{
		CAPTURE(channels.dump(), point);
		const Json job = rig.exportJob(0, 480, {{"channels", channels}, {"point", point}});
		CHECK(Rig::exported(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>())).at(400) == ramp(400));
	};
	const auto through = [&rig](const Json& channels, const char* point)
	{
		CAPTURE(channels.dump(), point);
		const Json job = rig.exportJob(0, 480, {{"channels", channels}, {"point", point}});
		rig.driveUntilRendering(job);
		CHECK(Rig::exported(rig.drive(job)).at(400) == ramp(400));
	};
	// Before the fader: only the track's source comes before it. The group plays the track with it, whether or not
	// the track is exported too.
	without({channel}, "source");
	for (const char* point : {"inserts", "strip", "fader", "panner", "output"})
		through({channel}, point);
	through({group}, "source");
	through({channel, group}, "source");
	through({group, channel}, "source");

	// After the fader it comes after every point but the output.
	run(rig.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 0}});
	for (const char* point : {"source", "inserts", "strip", "fader", "panner"})
	{
		without({channel}, point);
		through({channel, group}, point);
	}
	through({channel}, "output");
}

TEST_CASE("freezing and rendering in place play through the external effects that the file holds", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId channel = rig.addTrack();
	const ObjectId track = rig.lastTrack;
	const ObjectId slot = rig.insert(channel, "Reverb");
	const auto finish = [&rig](const std::string& command, const Json& parameters)
	{
		const Json job = run(rig.client, command, parameters).at("job");
		const Json ended = gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>());
		INFO(ended.dump());
		REQUIRE(ended.at("state") == "done");
	};
	// The same through the hardware, and what the project plays then.
	const auto finishThrough = [&rig](const std::string& command, const Json& parameters)
	{
		const Json job = run(rig.client, command, parameters).at("job");
		rig.driveUntilRendering(job);
		const Json ended = rig.drive(job);
		INFO(ended.dump());
		REQUIRE(ended.at("state") == "done");
		rig.openDevice();
	};
	const auto inPlace = [track](const char* processing)
	{ return Json{{"tracks", {track}}, {"tail", 0}, {"processing", processing}}; };
	const Json freeze = {{"tracks", {track}}, {"tail", 0}};
	// Frozen, the track plays what the effect returned, without the hardware and its round trip.
	finishThrough("track.freeze", freeze);
	std::vector<float> played = rig.play();
	for (int64_t f = 0; f < g_ramp; ++f)
	{
		CAPTURE(f);
		REQUIRE(played.at(static_cast<size_t>(f)) == ramp(f));
	}
	CHECK(rig.play(2).at(500) == 0.0f);
	run(rig.client, "history.undo");
	waitForPlugin(rig.client, slot);
	for (const char* processing : {"channelSettings", "completeSignalPath"})
	{
		CAPTURE(processing);
		finishThrough("track.renderInPlace", inPlace(processing));
		const Json tracks = run(rig.client, "project.get").at("tracks");
		run(rig.client, "channel.set", {{"channel", channel}, {"mute", true}});
		played = rig.play();
		// The rendered track is in line with where the effect on the muted one would be.
		CHECK(played.at(g_roundTrip + 500) == ramp(500));
		run(rig.client, "history.undo");
		run(rig.client, "history.undo");
		waitForPlugin(rig.client, slot);
	}

	// After the fader the files don't hold it, but the complete signal path does.
	run(rig.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 0}});
	waitForPlugin(rig.client, slot);
	const std::vector<float> before = rig.play();
	REQUIRE(before.at(g_roundTrip + 500) == ramp(500));
	for (const char* processing : {"dry", "channelSettings"})
	{
		CAPTURE(processing);
		finish("track.renderInPlace", inPlace(processing));
		run(rig.client, "history.undo");
	}

	// The frozen track still plays through the hardware.
	finish("track.freeze", freeze);
	waitForPlugin(rig.client, slot);
	CHECK(rig.play(2).at(500) == ramp(500));
	CHECK(rig.play() == before);
}
