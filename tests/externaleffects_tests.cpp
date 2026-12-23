// SPDX-License-Identifier: GPL-3.0-or-later
// External effects (#1867, docs/features/external-hardware.md) over the dummy device's loopback, a cable from each
// output to the input of the same number: what a slot sends comes back a round trip later, in line with the other
// tracks; measuring the hardware's own delay, the setup in the user settings, and projects whose effect isn't there.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/processors/gainpan.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstdint>
#include <string>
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

	// Four outputs, each looped back into the input of its number, of which the main mix takes the first two.
	struct Rig
	{
		gnubase::test::TempDir dir;
		Engine engine{gnubase::audio::makeBackends(), dir.path()};
		Client client{engine};
		std::vector<std::string> inputs;
		std::vector<std::string> outputs;

		Rig()
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100},
					{"outputLatency", 156}, {"loopback", true}, {"captureSeconds", 1}});
			const Json ports = run(client, "audio.ports");
			for (const Json& port : ports.at("inputs"))
				inputs.push_back(port.at("name").get<std::string>());
			for (const Json& port : ports.at("outputs"))
				outputs.push_back(port.at("name").get<std::string>());
		}

		// A stereo effect on the ports 3 and 4: with the loopback, hardware that changes nothing and has no delay.
		void addEffect(const std::string& name)
		{
			run(client, "externalEffect.add",
				{{"name", name}, {"sendPorts", {outputs.at(2), outputs.at(3)}},
					{"returnPorts", {inputs.at(2), inputs.at(3)}}});
		}

		// A stereo track that plays the ramp from the project's start; returns its channel.
		ObjectId addTrack()
		{
			if (m_clip == 0)
			{
				gnubase::test::Audio audio;
				audio.channels = 2;
				audio.sampleRate = 48000;
				for (int64_t f = 0; f < g_ramp; ++f)
					audio.samples.insert(audio.samples.end(), {ramp(f), -ramp(f)});
				const std::filesystem::path file = dir.path() / "ramp.wav";
				gnubase::test::writeWav(file, audio);
				const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
				m_clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
			}
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
			run(client, "audioEvent.add",
				{{"track", added.at("track").at("id")}, {"clip", m_clip}, {"position", 0}, {"offset", 0},
					{"length", g_ramp}});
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
		ObjectId m_clip = 0;
		int64_t m_position = 0;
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
	run(rig.client, "externalEffect.add",
		{{"name", "Box"}, {"sendPorts", {rig.outputs.at(2)}}, {"returnPorts", {rig.inputs.at(3)}}});
	CHECK_THAT(reject(rig.client, missing, {{"name", "Box"}}), ContainsSubstring("isn't running"));

	run(rig.client, "audio.start");
	Json job = run(rig.client, "externalEffect.measureDelay", {{"name", "Box"}}).at("job");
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

TEST_CASE("an export through an external effect is refused instead of leaving it out", "[integration]")
{
	Rig rig;
	rig.addEffect("Reverb");
	const ObjectId slot = rig.insert(rig.addTrack(), "Reverb");
	const Json request = {{"folder", (rig.dir.path() / "out").u8string()}, {"name", "mix"}, {"start", 0}, {"end", 480}};
	CHECK_THAT(reject(rig.client, "mixdown.export", request), ContainsSubstring("external effect"));
	run(rig.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	const Json job = run(rig.client, "mixdown.export", request).at("job");
	CHECK(gnubase::test::waitForJob(rig.client, job.at("id").get<uint64_t>()).at("state") == "done");
}
