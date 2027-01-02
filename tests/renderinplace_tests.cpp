// SPDX-License-Identifier: GPL-3.0-or-later
// Render in place and freeze (#116, docs/features/render-in-place.md): track.renderInPlace, track.freeze,
// track.unfreeze and mixdown.export's render points.
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/processors/builtinplugin.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;
using gnubase::test::waitForJob;

namespace
{
	namespace fs = std::filesystem;

	constexpr int64_t g_scrubFrames = 480; // how far each scrub of a test goes

	// What a render's plugin was told: the modes set before each activation, and how many blocks of each mode it got.
	struct Modes
	{
		std::vector<gnubase::plugin::ProcessMode> activated; // [plugin job thread]
		std::atomic<int> realtimeBlocks{0};
		std::atomic<int> offlineBlocks{0};
	};

	// A plugin that passes everything on to another one and notes the modes in Modes.
	class ModeRecorder final : public gnubase::plugin::Plugin
	{
	public:
		ModeRecorder(std::unique_ptr<gnubase::plugin::Plugin> plugin, std::shared_ptr<Modes> modes)
			: m_plugin(std::move(plugin)), m_modes(std::move(modes))
		{
		}
		const gnubase::plugin::Descriptor& descriptor() const override { return m_plugin->descriptor(); }
		bool init() override { return m_plugin->init(); }
		bool setProcessMode(gnubase::plugin::ProcessMode mode) override
		{
			m_mode = mode;
			return m_plugin->setProcessMode(mode);
		}
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
		{
			m_modes->activated.push_back(m_mode);
			return m_plugin->activate(sampleRate, minFrames, maxFrames);
		}
		void deactivate() override { m_plugin->deactivate(); }
		bool startProcessing() noexcept override { return m_plugin->startProcessing(); }
		void stopProcessing() noexcept override { m_plugin->stopProcessing(); }
		void reset() noexcept override { (*m_plugin).reset(); }
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			++(process.mode == gnubase::plugin::ProcessMode::Offline ? m_modes->offlineBlocks
																	 : m_modes->realtimeBlocks);
			return m_plugin->process(process);
		}
		void* extension(std::string_view id) override { return m_plugin->extension(id); }
		void onMainThread() override { m_plugin->onMainThread(); }

	private:
		std::unique_ptr<gnubase::plugin::Plugin> m_plugin;
		std::shared_ptr<Modes> m_modes;
		gnubase::plugin::ProcessMode m_mode = gnubase::plugin::ProcessMode::Realtime;
	};

	// A plugin that passes everything on to another one until it has processed blocks blocks, then fails every block
	// as a plugin whose host process crashed or hung does.
	class FailsAfter final : public gnubase::plugin::Plugin
	{
	public:
		FailsAfter(std::unique_ptr<gnubase::plugin::Plugin> plugin, int blocks)
			: m_plugin(std::move(plugin)), m_blocks(blocks)
		{
		}
		const gnubase::plugin::Descriptor& descriptor() const override { return m_plugin->descriptor(); }
		bool init() override { return m_plugin->init(); }
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
		{
			return m_plugin->activate(sampleRate, minFrames, maxFrames);
		}
		void deactivate() override { m_plugin->deactivate(); }
		bool startProcessing() noexcept override { return m_plugin->startProcessing(); }
		void stopProcessing() noexcept override { m_plugin->stopProcessing(); }
		void reset() noexcept override { (*m_plugin).reset(); }
		gnubase::plugin::ProcessStatus process(const gnubase::plugin::Process& process) noexcept override
		{
			return m_blocks-- > 0 ? m_plugin->process(process) : gnubase::plugin::ProcessStatus::Error;
		}
		void* extension(std::string_view id) override { return m_plugin->extension(id); }
		void onMainThread() override { m_plugin->onMainThread(); }

	private:
		std::unique_ptr<gnubase::plugin::Plugin> m_plugin;
		int m_blocks;
	};

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.contains("job") &&
			(command == "track.freeze" || command == "track.renderInPlace" || command == "mixdown.export"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		if (result.ok() && result.value.contains("job"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "failed");
			return job.at("error").get<std::string>();
		}
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	std::vector<float> samplesOf(const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		const AudioFileInfo info = reader->info();
		std::vector<float> samples(static_cast<size_t>(info.frames * info.channels));
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
		return samples;
	}

	// Where two sample sequences first differ, or -1 if they are the same.
	int64_t firstDifference(const std::vector<float>& actual, const std::vector<float>& expected)
	{
		const size_t common = std::min(actual.size(), expected.size());
		for (size_t i = 0; i < common; ++i)
			if (actual[i] != expected[i])
			{
				UNSCOPED_INFO("sample " << i << " is " << actual[i] << " instead of " << expected[i]);
				return static_cast<int64_t>(i);
			}
		if (actual.size() != expected.size())
		{
			UNSCOPED_INFO(actual.size() << " samples instead of " << expected.size());
			return static_cast<int64_t>(common);
		}
		return -1;
	}

	// The peak of the difference of two renders of the same length: 0 when they null.
	float nullTest(const std::vector<float>& actual, const std::vector<float>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		float peak = 0.0f;
		for (size_t i = 0; i < actual.size(); ++i)
			peak = std::max(peak, std::abs(actual[i] - expected[i]));
		return peak;
	}

	// How far a render is from the original reduced by reductionDb dB: 0 when actual has that reduction, to float
	// precision. A freeze rendered before its plugin plays is unchanged, corresponding to 0 dB reduction.
	float turnedDownBy(const std::vector<float>& actual, const std::vector<float>& original, float reductionDb)
	{
		std::vector<float> expected = original;
		const float factor = std::pow(10.0f, -reductionDb / 20.0f);
		for (float& sample : expected)
			sample *= factor;
		return nullTest(actual, expected);
	}

	float peakOf(const std::vector<float>& samples)
	{
		float peak = 0.0f;
		for (const float sample : samples)
			peak = std::max(peak, std::abs(sample));
		return peak;
	}

	// A project with a ramp, every sample different, to play on linear audio tracks through the main mix.
	class Session
	{
	public:
		Session()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.channels = 2;
			for (int frame = 0; frame < 6000; ++frame)
				for (int c = 0; c < 2; ++c)
					audio.samples.push_back((c == 0 ? 1.0f : -0.5f) * static_cast<float>(frame + 1) / 8192.0f);
			const fs::path file = media.path() / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			const Json added = run(client, "media.add", {{"path", file.u8string()}});
			clip = run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
			// Freeze files go next to the project file, rendered tracks into its media folder.
			run(client, "project.save", {{"path", (media.path() / "project.dawproject").u8string()}});
		}

		struct Track
		{
			ObjectId track = 0;
			ObjectId channel = 0;
		};

		Track addTrack(const std::string& name, int channels = 2)
		{
			const Json added = run(client, "track.add",
				{{"type", "audio"}, {"timeBase", "linear"}, {"channels", channels}, {"name", name}});
			const Track track{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
			run(client, "audioEvent.add", {{"track", track.track}, {"clip", clip}, {"position", 1000}});
			return track;
		}

		// A test synth playing three notes, on a linear instrument track or a return fed by a linear MIDI track.
		Track addSynth(const std::string& type = "instrument")
		{
			const Json added = run(client, "track.add",
				{{"type", type}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Synth"}});
			const Track track{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
			const ObjectId source = type == "rackInstrument"
				? run(client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}, {"output", track.channel}})
					  .at("track")
					  .at("id")
					  .get<ObjectId>()
				: track.track;
			const Json part = run(client, "midiPart.add", {{"track", source}, {"position", 0}, {"length", 48000}});
			// A quarter note is 24000 samples at 120 BPM.
			constexpr int64_t sixteenth = 1720320 / 4;
			run(client, "note.add",
				{{"part", part.at("part").at("id")},
					{"notes",
						{{{"position", 0}, {"length", sixteenth}, {"pitch", 60}, {"velocity", 0.8}},
							{{"position", 2 * sixteenth}, {"length", sixteenth}, {"pitch", 67}, {"velocity", 0.6}},
							{{"position", 4 * sixteenth}, {"length", sixteenth}, {"pitch", 72}, {"velocity", 0.7}}}}});
			return track;
		}

		// Inserts the built-in gain plugin at gain dB and waits until it plays.
		ObjectId insertGain(ObjectId channel, double gain)
		{
			const Json slot =
				run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
			activate({channel});
			setGain(channel, slot.get<ObjectId>(), gain);
			return slot.get<ObjectId>();
		}

		void setGain(ObjectId channel, ObjectId slot, double gain)
		{
			run(client, "parameter.set",
				{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
					{"value", gain}});
		}

		// Waits until the plugin slots of these channels have their plugins active, and the graph has them. An
		// unfreeze makes the plugins of the track's slots again, on the plugin job thread: until they are active, the
		// slots pass their audio on unchanged (#951).
		void activate(const std::vector<ObjectId>& channels)
		{
			for (const ObjectId channel : channels)
			{
				const Json slots = run(client, "plugin.list", {{"channel", channel}}).at("slots");
				for (const Json& slot : slots)
					gnubase::test::waitForPlugin(client, slot.at("id"));
			}
		}

		// The main mix from 0 to 40000 as a 32-bit float file's samples.
		std::vector<float> mainMix()
		{
			const Json result = run(client, "mixdown.export",
				{{"folder", folder.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 40000},
					{"sampleFormat", "float32"}, {"conflicts", "overwrite"}});
			return samplesOf(result.at("files").at(0).at("path").get<std::string>());
		}

		// Whether the folder that the command writes its files into holds none: a mixdown's folder, freeze's Freeze
		// folder next to the project, or the media folder's Audio for render in place.
		bool leavesNoFile(const std::string& command) const
		{
			const fs::path written = command == "mixdown.export"
				? folder.path()
				: media.path() / (command == "track.freeze" ? "Freeze" : "Audio");
			return !fs::exists(written) || fs::directory_iterator(written) == fs::directory_iterator();
		}

		size_t slotNodes()
		{
			const Json graph = run(client, "graph.get");
			return static_cast<size_t>(std::count_if(graph.at("nodes").begin(), graph.at("nodes").end(),
				[](const Json& node) { return node.at("kind") == "pluginSlot"; }));
		}

		Json track(ObjectId id)
		{
			Json found;
			const Json project = run(client, "project.get");
			for (const Json& item : project.at("tracks"))
				if (item.at("id") == id)
					found = item;
			REQUIRE(found.is_object());
			return found;
		}

		// A channel's monitor and record enable buttons.
		std::pair<bool, bool> buttons(ObjectId channel)
		{
			Json state;
			const Json current = run(client, "project.get");
			for (const Json& found : current.at("channels"))
				if (found.at("id") == channel)
					state = found;
			REQUIRE(state.is_object());
			return std::pair{state.at("monitor").get<bool>(), state.at("recordEnable").get<bool>()};
		}

		Engine engine;
		Client client{engine};
		gnubase::test::TempDir media;
		gnubase::test::TempDir folder;
		ObjectId clip = 0;
	};
}

TEST_CASE("mixdown.export renders a channel from a point inside its strip", "[integration]")
{
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	project.insertGain(mono.channel, -6.0);
	run(project.client, "channel.set", {{"channel", mono.channel}, {"pre", {{"gain", 6.0}}}, {"volume", -10.0}});
	run(project.client, "audio.render", {{"frames", 4096}}); // the pre gain glides there
	const auto at = [&project, &mono](const char* point)
	{
		const Json result = run(project.client, "mixdown.export",
			{{"folder", project.folder.path().u8string()}, {"name", point}, {"channels", {mono.channel}},
				{"start", 1000}, {"end", 7000}, {"sampleFormat", "float32"}, {"point", point}});
		return samplesOf(result.at("files").at(0).at("path").get<std::string>());
	};
	const std::vector<float> source = at("source");
	const std::vector<float> inserts = at("inserts");
	const std::vector<float> strip = at("strip");
	const std::vector<float> output = at("output");
	const std::vector<float> panner = at("panner");
	// A mono channel's points before the panner are mono; the ramp's left channel plays on it.
	REQUIRE(source.size() == 6000);
	CHECK(inserts.size() == 6000);
	CHECK(strip.size() == 6000);
	CHECK(output.size() == 12000); // after the panner
	CHECK(source[99] == 100.0f / 8192.0f);
	CHECK(std::abs(inserts[99] - source[99]) < 1e-6f); // +6 dB, then -6 dB
	CHECK(firstDifference(strip, inserts) == -1);      // the strip's sections are off
	CHECK(std::abs(peakOf(output) - (peakOf(strip) * std::pow(10.0f, -10.0f / 20.0f) * 0.70794578f)) < 1e-4f);
	// After the panner without the fader (Mix down to One Audio File with Channel Settings): the output, before -10 dB.
	REQUIRE(panner.size() == output.size());
	float error = 0.0f;
	for (size_t i = 0; i < output.size(); ++i)
		error = std::max(error, std::abs((panner[i] * std::pow(10.0f, -10.0f / 20.0f)) - output[i]));
	CHECK(error < 1e-6f);

	CHECK_THAT(reject(project.client, "mixdown.export",
				   {{"folder", project.folder.path().u8string()}, {"name", "bus"}, {"start", 0}, {"end", 100},
					   {"point", "strip"}}),
		ContainsSubstring("bus"));
}

TEST_CASE("a frozen track null-tests against the live render", "[integration]")
{
	const std::string type = GENERATE("instrument", "rackInstrument");
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	project.insertGain(audio.channel, -6.0);
	const Session::Track synth = project.addSynth(type);
	project.insertGain(synth.channel, 3.0);
	run(project.client, "channel.set", {{"channel", audio.channel}, {"volume", -3.0}, {"pan", 0.25}});
	run(project.client, "channel.set",
		{{"channel", synth.channel}, {"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> live = project.mainMix();
	CHECK(peakOf(live) > 0.1f);
	CHECK(project.slotNodes() == 2);

	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track, synth.track}}, {"tail", 1}});
	REQUIRE(frozen.at("tracks").size() == 2);
	const Json freeze = frozen.at("tracks").at(0).at("frozen");
	CHECK(fs::u8path(freeze.at("path").get<std::string>()) == project.media.path() / "Freeze" / "Ramp.wav");
	CHECK(freeze.at("length") == 7000); // to the end of the event, and silence after it
	CHECK(frozen.at("tracks").at(1).at("frozen").at("length").get<int64_t>() >= 30000 + 2400); // with the release

	// The freeze files play instead of the plugins, and sound the same. They are what the live chain played, but the
	// EQ after them doesn't start each render in the same state: what is left of earlier renders decays far below
	// what a 24-bit file holds.
	CHECK(project.slotNodes() == 0);
	CHECK(nullTest(project.mainMix(), live) < 1e-20f);

	// The fader still plays: a frozen track is turned down like any other.
	run(project.client, "channel.set", {{"channel", audio.channel}, {"volume", -60.0}});
	run(project.client, "audio.render", {{"frames", 4096}});
	CHECK(firstDifference(project.mainMix(), live) >= 0);
	run(project.client, "channel.set", {{"channel", audio.channel}, {"volume", -3.0}});
	run(project.client, "audio.render", {{"frames", 4096}});

	// Unfreezing plays the plugins again, and undoing it plays the freeze files.
	run(project.client, "track.unfreeze", {{"tracks", {audio.track, synth.track}}});
	CHECK(project.track(audio.track).at("frozen").is_null());
	CHECK(project.slotNodes() == 2);
	project.activate({audio.channel, synth.channel});
	CHECK(nullTest(project.mainMix(), live) < 1e-20f);
	run(project.client, "history.undo");
	CHECK(project.track(synth.track).at("frozen") == frozen.at("tracks").at(1).at("frozen"));
	CHECK(project.slotNodes() == 0);
	CHECK(nullTest(project.mainMix(), live) < 1e-20f);
}

TEST_CASE("an instrument track frozen without its inserts plays them on its freeze file", "[integration]")
{
	const std::string type = GENERATE("instrument", "rackInstrument");
	// Include Inserts for Instrument Tracks off (reference manual p. 992): the freeze file holds the instrument, and
	// the track's slots still play, on the file. An audio track's file holds its slots in any case.
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	project.insertGain(audio.channel, -6.0);
	const Session::Track synth = project.addSynth(type);
	const ObjectId slot = project.insertGain(synth.channel, 3.0);
	run(project.client, "channel.set", {{"channel", synth.channel}, {"pre", {{"gain", -2.0}}}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> unautomated = project.mainMix();
	// The slot's automation plays on the file too.
	const ObjectId lane = run(project.client, "automationLane.add",
		{{"track", synth.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(project.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -12.0}, {"shape", "step"}},
					{{"position", 20000}, {"value", 0.0}, {"shape", "step"}}}}});
	const std::vector<float> live = project.mainMix();
	REQUIRE(nullTest(live, unautomated) > 0.01f);

	const Json frozen = run(project.client, "track.freeze",
		{{"tracks", {audio.track, synth.track}}, {"tail", 1}, {"includeInserts", false}});
	CHECK(frozen.at("tracks").at(0).at("frozen").at("inserts") == true);
	CHECK(frozen.at("tracks").at(1).at("frozen").at("inserts") == false);
	CHECK(project.slotNodes() == 1);
	project.activate({synth.channel});
	CHECK(nullTest(project.mainMix(), live) < 1e-20f);

	// The slot plays on the file: without its automation, turning it down turns the track down.
	run(project.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	project.setGain(synth.channel, slot, -18.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	CHECK(nullTest(project.mainMix(), live) > 0.01f);

	// The project file keeps it.
	const fs::path file = project.folder.path() / "instrument.dawproject";
	run(project.client, "project.save", {{"path", file.u8string()}});
	run(project.client, "project.load", {{"path", file.u8string()}});
	CHECK(project.track(synth.track).at("frozen").at("inserts") == false);
	CHECK(project.slotNodes() == 1);

	// Only an instrument can freeze without its inserts: a file that says so of an audio track doesn't load.
	Json saved = run(project.client, "project.get");
	CHECK_NOTHROW(projectFromJson(saved));
	for (Json& track : saved.at("tracks"))
		if (track.at("id") == audio.track)
			track.at("frozen")["inserts"] = false;
	CHECK_THROWS_AS(projectFromJson(saved), std::invalid_argument);
}

TEST_CASE("a frozen track keeps its post-fader insert slots playing", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	project.insertGain(audio.channel, -6.0);
	run(project.client, "channel.set", {{"channel", audio.channel}, {"preFaderSlots", 1}});
	const ObjectId post = project.insertGain(audio.channel, -3.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> staticMix = project.mainMix();
	// The post-fader slot's automation plays after the freeze too.
	const ObjectId lane = run(project.client, "automationLane.add",
		{{"track", audio.track}, {"target", {{"type", "plugin"}, {"slot", post}, {"parameter", 0}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(project.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -3.0}, {"shape", "step"}},
					{{"position", 3000}, {"value", -12.0}, {"shape", "step"}}}}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> live = project.mainMix();
	REQUIRE(nullTest(live, staticMix) > 0.01f);

	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	CHECK(frozen.at("tracks").at(0).at("frozen").at("inserts") == true);
	// The freeze file holds the pre-fader slot; the post-fader slot keeps playing after the fader.
	CHECK(project.slotNodes() == 1);
	gnubase::test::waitForPlugin(project.client, post);
	CHECK(nullTest(project.mainMix(), live) < 1e-20f);

	// The post-fader slot still responds on the frozen track.
	run(project.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	project.setGain(audio.channel, post, -12.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	CHECK(turnedDownBy(project.mainMix(), staticMix, 9.0) < 1e-5f);
}

TEST_CASE("a standalone rack return freezes its routed MIDI and restores its saved freeze", "[integration]")
{
	Session session;
	const auto instrument = session.addSynth("rackInstrument");
	const Json initial = run(session.client, "project.get");
	const Json sourceTrack = initial.at("midiParts").at(0).at("track");
	const auto source = std::find_if(initial.at("channels").begin(), initial.at("channels").end(),
		[&](const Json& channel) { return channel.at("track") == sourceTrack; });
	REQUIRE(source != initial.at("channels").end());
	const Json sourceChannel = source->at("id");
	run(session.client, "channel.set", {{"channel", sourceChannel}, {"monitor", true}, {"recordEnable", true}});
	const Json send = run(session.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
	const Json part = run(
		session.client, "midiPart.add", {{"track", send.at("track").at("id")}, {"position", 36000}, {"length", 12000}})
						  .at("part")
						  .at("id");
	const Json note = run(session.client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 430080}, {"pitch", 48}, {"velocity", 0.7}}}}})
						  .at("notes")
						  .at(0)
						  .at("id");
	run(session.client, "channel.set",
		{{"channel", send.at("channel").at("id")},
			{"midiSends",
				{{"slots", {{{"effect", "chordGenerator"}, {"on", true}, {"output", instrument.channel}}}}}}});
	const auto live = session.mainMix();
	REQUIRE(peakOf(live) > 0.1f);
	const Json before = run(session.client, "project.get");
	const Json history = run(session.client, "history.get").at("position");
	const bool cancel = GENERATE(false, true);
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.freeze",
		{{"tracks", {instrument.track}}, {"tail", 1}},
		[&](uint64_t job)
		{
			const Json locks = run(session.client, "track.renderLocks").at("locks");
			REQUIRE(locks.size() == 1);
			const auto& tracks = locks.at(0).at("tracks");
			CHECK(std::find(tracks.begin(), tracks.end(), sourceTrack) != tracks.end());
			CHECK(std::find(tracks.begin(), tracks.end(), send.at("track").at("id")) != tracks.end());
			CHECK_THAT(reject(session.client, "note.set", {{"part", part}, {"notes", {{{"id", note}, {"pitch", 50}}}}}),
				ContainsSubstring("being rendered"));
			CHECK_THAT(reject(session.client, "track.remove", {{"track", instrument.track}}),
				ContainsSubstring("being rendered"));
			if (cancel)
				run(session.client, "job.cancel", {{"job", job}});
		});
	CHECK(run(session.client, "track.renderLocks").at("locks").empty());
	if (cancel)
	{
		CHECK(finished.at("state") == "cancelled");
		CHECK(run(session.client, "project.get") == before);
		CHECK(run(session.client, "history.get").at("position") == history);
		CHECK(fs::directory_iterator(session.media.path() / "Freeze") == fs::directory_iterator{});
		return;
	}
	REQUIRE(finished.at("state") == "done");
	CHECK(run(session.client, "history.get").at("position").get<int>() == history.get<int>() + 1);
	const Json freeze = session.track(instrument.track).at("frozen");
	CHECK(freeze.at("length").get<int64_t>() >= 42000 + 2400); // the later note arrives through a send
	CHECK(session.buttons(sourceChannel.get<ObjectId>()) == std::pair{false, false});
	CHECK_THAT(reject(session.client, "channel.set", {{"channel", sourceChannel}, {"monitor", true}}),
		ContainsSubstring("frozen"));
	const auto frozen = session.mainMix();
	CHECK(firstDifference(frozen, live) == -1);
	const fs::path file = session.folder.path() / "frozen-return.dawproject";
	run(session.client, "project.save", {{"path", file.u8string()}});
	run(session.client, "project.load", {{"path", file.u8string()}});
	CHECK(session.track(instrument.track).at("type") == "rackInstrument");
	CHECK(session.track(instrument.track).at("frozen").at("length") == freeze.at("length"));
	CHECK(firstDifference(session.mainMix(), live) == -1);
	run(session.client, "track.unfreeze", {{"tracks", {instrument.track}}, {"deleteFiles", false}});
	CHECK(session.track(instrument.track).at("frozen").is_null());
	CHECK(firstDifference(session.mainMix(), live) == -1);
	run(session.client, "history.undo");
	CHECK(!session.track(instrument.track).at("frozen").is_null());
	CHECK(firstDifference(session.mainMix(), frozen) == -1);
	run(session.client, "history.redo");
	CHECK(session.track(instrument.track).at("frozen").is_null());
	// This slice enables return freeze, without adding return event selection to render in place.
	CHECK_THAT(reject(session.client, "track.renderInPlace", {{"tracks", {instrument.track}}}),
		ContainsSubstring("only audio and instrument tracks"));
}

TEST_CASE("undo brings back the freeze file that was frozen then", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const ObjectId slot = project.insertGain(audio.channel, -6.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json first = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::vector<float> frozen = project.mainMix();

	// The unfreeze makes the plugin again. Frozen again once the plugin plays and with a gain other than 0 dB (which
	// the slot passes on before it plays), the new freeze file can only come from the plugin.
	run(project.client, "track.unfreeze", {{"tracks", {audio.track}}});
	project.activate({audio.channel});
	project.setGain(audio.channel, slot, -18.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json second = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	REQUIRE(second.at("tracks").at(0).at("frozen").at("path") != first.at("tracks").at(0).at("frozen").at("path"));
	const std::vector<float> firstFile = samplesOf(first.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	const std::vector<float> secondFile =
		samplesOf(second.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	REQUIRE(peakOf(firstFile) > 0.1f);
	REQUIRE(turnedDownBy(secondFile, firstFile, 12.0f) < 1e-5f); // -18 dB instead of -6 dB
	CHECK(nullTest(project.mainMix(), frozen) > 0.1f);

	for (int step = 0; step < 3; ++step) // the freeze, the gain and the unfreeze
		run(project.client, "history.undo");
	REQUIRE(project.track(audio.track).at("frozen") == first.at("tracks").at(0).at("frozen"));
	CHECK(nullTest(project.mainMix(), frozen) < 1e-20f);
}

TEST_CASE("scrubbing a frozen track reads the freeze file of that time", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const ObjectId slot = project.insertGain(audio.channel, -6.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json first = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::vector<float> firstFile = samplesOf(first.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	const double rate = run(project.client, "project.get").at("sampleRate").get<double>();
	// The freeze file plays as a media file of the channel's id, but it is none of the project's.
	CHECK(project.client.call("audition.start", {{"media", audio.channel}, {"position", 0}}).error ==
		"no media file " + std::to_string(audio.channel));

	// Scrubs 480 frames from where the last scrub got to, to position, in as long: at normal speed, so it plays
	// the freeze file's frames there, forwards or backwards. The audition goes straight to the outputs. The scrub
	// goes on throughout, so it keeps its file readers open.
	constexpr int64_t frames = g_scrubFrames;
	run(project.client, "audition.scrub", {{"track", audio.track}, {"position", 1000}});
	const auto scrubs = [&project, &audio, rate](int64_t position, const std::vector<float>& file)
	{
		constexpr int64_t frames = g_scrubFrames;
		const size_t start = run(project.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 1048576}})
								 .at("samples")
								 .size();
		run(project.client, "audition.scrub",
			{{"track", audio.track}, {"position", position}, {"seconds", static_cast<double>(frames) / rate}});
		run(project.client, "audio.render", {{"frames", 600}});
		size_t wrong = 0;
		for (int channel = 0; channel < 2; ++channel)
		{
			const auto output =
				run(project.client, "audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			REQUIRE(output.size() == static_cast<size_t>(frames));
			for (int64_t k = 0; k < frames; ++k)
			{
				// Forwards from position - frames, or backwards from position + frames.
				const int64_t frame = position > 1000 ? position - frames + k : position + frames - k;
				const float expected = file[static_cast<size_t>((frame * 2) + channel)];
				if (output[static_cast<size_t>(k)] != expected && wrong++ == 0)
					UNSCOPED_INFO("channel " << channel << ", frame " << k << ": " << output[static_cast<size_t>(k)]
											 << " instead of " << expected);
			}
		}
		return wrong == 0;
	};
	CHECK(scrubs(1000 + frames, firstFile));

	// Frozen again with another gain, the scrub reads the new file. The unfreeze makes the plugin again, so the freeze
	// waits until it plays and uses a gain other than 0 dB (which the slot passes on before it plays).
	run(project.client, "track.unfreeze", {{"tracks", {audio.track}}});
	project.activate({audio.channel});
	project.setGain(audio.channel, slot, -18.0);
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json second = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::string secondPath = second.at("tracks").at(0).at("frozen").at("path").get<std::string>();
	REQUIRE(secondPath != first.at("tracks").at(0).at("frozen").at("path"));
	const std::vector<float> secondFile = samplesOf(secondPath);
	REQUIRE(peakOf(firstFile) > 0.1f);
	REQUIRE(turnedDownBy(secondFile, firstFile, 12.0f) < 1e-5f); // -18 dB instead of -6 dB
	CHECK(scrubs(1000, secondFile));

	// Undone back to the first freeze, it reads the first file again.
	for (int step = 0; step < 3; ++step) // the freeze, the gain and the unfreeze
		run(project.client, "history.undo");
	REQUIRE(project.track(audio.track).at("frozen") == first.at("tracks").at(0).at("frozen"));
	CHECK(scrubs(1000 + frames, firstFile));
	run(project.client, "audition.stop");
}

TEST_CASE("a frozen track stays frozen in the project file", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const Json freeze = frozen.at("tracks").at(0).at("frozen");
	const std::vector<float> rendered = samplesOf(freeze.at("path").get<std::string>());

	SECTION("with the freeze file in it")
	{
		// Like the media, the freeze file goes into the file and comes out into its media folder.
		const fs::path file = project.folder.path() / "frozen.dawproject";
		run(project.client, "project.save", {{"path", file.u8string()}});
		run(project.client, "project.load", {{"path", file.u8string()}});
		const Json loaded = project.track(audio.track).at("frozen");
		CHECK(fs::u8path(loaded.at("path").get<std::string>()).parent_path().parent_path() ==
			project.folder.path() / "frozen media");
		CHECK(loaded.at("length") == freeze.at("length"));
		CHECK(firstDifference(samplesOf(loaded.at("path").get<std::string>()), rendered) == -1);
	}

	SECTION("in it once for the tracks that play it")
	{
		// A duplicated frozen track plays the same freeze file.
		run(project.client, "track.duplicate", {{"track", audio.track}});
		const fs::path file = project.folder.path() / "twice.dawproject";
		run(project.client, "project.save", {{"path", file.u8string()}});
		run(project.client, "project.load", {{"path", file.u8string()}});
		const Json tracks = run(project.client, "project.get").at("tracks");
		REQUIRE(tracks.size() == 2);
		CHECK(tracks.at(0).at("frozen") == tracks.at(1).at("frozen"));
		CHECK(firstDifference(samplesOf(tracks.at(1).at("frozen").at("path").get<std::string>()), rendered) == -1);
	}

	SECTION("referring to it where it was, if it isn't there")
	{
		// The result lists it once for the tracks that play it, as it does missing media files (#1736).
		run(project.client, "track.duplicate", {{"track", audio.track}});
		fs::remove(fs::u8path(freeze.at("path").get<std::string>()));
		const fs::path file = project.folder.path() / "missing.dawproject";
		CHECK(run(project.client, "project.save", {{"path", file.u8string()}}).at("missing") ==
			Json::array({freeze.at("path")}));
		run(project.client, "project.load", {{"path", file.u8string()}});
		CHECK(project.track(audio.track).at("frozen") == freeze);
	}

	SECTION("not from another track's entry of the same name in another case (#871)")
	{
		// A build before #1736 referred to a missing freeze file relatively, which entries looked up in any case
		// would take for another track's embedded file.
		run(project.client, "track.duplicate", {{"track", audio.track}});
		const fs::path file = project.folder.path() / "cases.dawproject";
		run(project.client, "project.save", {{"path", file.u8string()}});
		std::map<std::string, std::string> entries = gnubase::test::readZip(file.u8string());
		Json extension = Json::parse(entries.at("gnubase.json"));
		const std::string other = extension.at("frozen").begin().key() == std::to_string(audio.track)
			? std::next(extension.at("frozen").begin()).key()
			: extension.at("frozen").begin().key();
		extension.at("frozen")[other] = "FREEZE/ramp.wav";
		entries["gnubase.json"] = extension.dump();
		gnubase::test::writeZip(file.u8string(), entries);
		run(project.client, "project.load", {{"path", file.u8string()}});
		CHECK(project.track(std::stoull(other)).at("frozen").at("path") ==
			(project.folder.path() / "FREEZE" / "ramp.wav").lexically_normal().u8string());
		CHECK(firstDifference(
				  samplesOf(project.track(audio.track).at("frozen").at("path").get<std::string>()), rendered) == -1);
	}

	SECTION("from a file without the freeze paths of its own (#871)")
	{
		// A file from before "frozen" in gnubase.json loads the paths the project itself holds.
		run(project.client, "project.save", {{"embedMedia", false}});
		const std::string file = (project.media.path() / "project.dawproject").u8string();
		std::map<std::string, std::string> entries = gnubase::test::readZip(file);
		Json extension = Json::parse(entries.at("gnubase.json"));
		REQUIRE(extension.erase("frozen") == 1);
		entries["gnubase.json"] = extension.dump();
		gnubase::test::writeZip(file, entries);
		run(project.client, "project.load", {{"path", file}});
		CHECK(project.track(audio.track).at("frozen") == freeze);
	}

	SECTION("referring to it in the project's folder, which moves")
	{
		run(project.client, "project.save", {{"embedMedia", false}});
		const fs::path moved = project.folder.path() / "moved";
		fs::copy(project.media.path(), moved, fs::copy_options::recursive);
		run(project.client, "project.load", {{"path", (moved / "project.dawproject").u8string()}});
		CHECK(fs::u8path(project.track(audio.track).at("frozen").at("path").get<std::string>()) ==
			moved / "Freeze" / "Ramp.wav");
	}
}

#ifndef _WIN32
TEST_CASE("a save fails on a freeze file that the file system can't say is there", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const fs::path freeze = fs::u8path(project.track(audio.track).at("frozen").at("path").get<std::string>());
	run(project.client, "project.save", {{"embedMedia", false}});
	const fs::path file = project.media.path() / "project.dawproject";
	const std::string before = gnubase::test::readText(file);
	fs::permissions(freeze.parent_path(), fs::perms::none);
	std::error_code error;
	if (fs::exists(freeze, error) || !error)
	{
		fs::permissions(freeze.parent_path(), fs::perms::owner_all);
		SKIP("the folder can be searched here anyway, e.g. by root");
	}
	const Result failed = project.client.call("project.save", Json::object());
	fs::permissions(freeze.parent_path(), fs::perms::owner_all);
	CHECK(!failed.ok());
	CHECK_THAT(failed.error, ContainsSubstring("Ramp.wav"));
	CHECK(gnubase::test::readText(file) == before);
	CHECK(!fs::exists(fs::u8path(file.u8string() + ".saving")));
}
#endif

TEST_CASE("freeze files of the same name, also in another case, keep apart in the project file", "[integration]")
{
	Session project;
	const Session::Track one = project.addTrack("One");
	project.insertGain(one.channel, -6.0);
	const Session::Track two = project.addTrack("Two");
	const Session::Track three = project.addTrack("Three");
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json frozen =
		run(project.client, "track.freeze", {{"tracks", {one.track, two.track, three.track}}, {"tail", 0}});
	const auto pathOf = [&frozen](size_t i)
	{ return fs::u8path(frozen.at("tracks").at(i).at("frozen").at("path").get<std::string>()); };

	// Two different files named Ramp.wav and ramp.wav, frozen in folders of their own, say before the project's first
	// save and after it; and the third track's, which isn't there any more, in the project's Freeze folder.
	run(project.client, "project.save", {{"embedMedia", false}});
	const fs::path saved = project.media.path() / "project.dawproject";
	const gnubase::test::TempDir first;
	const gnubase::test::TempDir second;
	fs::copy_file(pathOf(0), first.path() / "Ramp.wav");
	fs::copy_file(pathOf(1), second.path() / "ramp.wav");
	const std::vector<float> oneSamples = samplesOf((first.path() / "Ramp.wav").u8string());
	const std::vector<float> twoSamples = samplesOf((second.path() / "ramp.wav").u8string());
	REQUIRE(firstDifference(oneSamples, twoSamples) >= 0);
	const fs::path gone = project.media.path() / "Freeze" / "RAMP.wav";
	Project file = loadDawProject(saved.u8string(), (project.folder.path() / "media").u8string());
	const auto refer = [&file](ObjectId track, const fs::path& path)
	{
		std::optional<Freeze>& freeze = file.trackById.at(track).frozen;
		REQUIRE(freeze.has_value());
		if (freeze)
			freeze->path = path.u8string();
	};
	refer(one.track, first.path() / "Ramp.wav");
	refer(two.track, second.path() / "ramp.wav");
	refer(three.track, gone);
	DawProjectSaveOptions options;
	options.embedMedia = true;
	saveDawProject(file, saved.u8string(), options);

	run(project.client, "project.load", {{"path", saved.u8string()}});
	const auto loaded = [&project](ObjectId track)
	{ return project.track(track).at("frozen").at("path").get<std::string>(); };
	CHECK(firstDifference(samplesOf(loaded(one.track)), oneSamples) == -1);
	CHECK(firstDifference(samplesOf(loaded(two.track)), twoSamples) == -1);
	// The missing one is still referred to where it was, not to another track's file.
	CHECK(fs::u8path(loaded(three.track)) == gone);
}

TEST_CASE("embedded media files whose names differ only in case load from entries of their own (#871)", "[integration]")
{
	// Kick.wav and kick.wav from two folders: the file's entries are looked up in any case, so the save names them
	// apart in any case, as it does freeze files.
	Session project;
	const Session::Track track = project.addTrack("Drums");
	const gnubase::test::TempDir first;
	const gnubase::test::TempDir second;
	const std::vector<std::pair<fs::path, float>> files{
		{first.path() / "Kick.wav", 0.25f}, {second.path() / "kick.wav", -0.75f}};
	std::vector<ObjectId> media;
	for (const auto& [file, level] : files)
	{
		gnubase::test::writeWav(file, {std::vector<float>(1000, level), 1, 48000});
		media.push_back(
			run(project.client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>());
		const Json clip = run(project.client, "clip.add", {{"media", media.back()}}).at("clip");
		run(project.client, "audioEvent.add", {{"track", track.track}, {"clip", clip.at("id")}, {"position", 0}});
	}
	const fs::path saved = project.folder.path() / "kicks.dawproject";
	run(project.client, "project.save", {{"path", saved.u8string()}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(saved.u8string());
	const std::string renamed = "audio/" + std::to_string(media[1]) + "-kick.wav";
	CHECK(entries.count("audio/Kick.wav") == 1);
	CHECK(entries.count(renamed) == 1);
	CHECK(entries.count("audio/kick.wav") == 0);

	SECTION("as this build saves them")
	{
	}

	SECTION("as earlier builds saved them, apart only in case")
	{
		// Those named the second one audio/kick.wav: each media file still loads from the entry of its exact name.
		REQUIRE(entries.count(renamed) == 1);
		entries["audio/kick.wav"] = entries.at(renamed);
		entries.erase(renamed);
		for (auto& [name, text] : entries)
		{
			if (name.rfind("audio/", 0) == 0)
				continue; // the files themselves; project.xml and gnubase.json refer to them
			for (size_t at = text.find(renamed); at != std::string::npos; at = text.find(renamed, at))
				text.replace(at, renamed.size(), "audio/kick.wav");
		}
		gnubase::test::writeZip(saved.u8string(), entries);
	}

	run(project.client, "project.load", {{"path", saved.u8string()}});
	const Json loaded = run(project.client, "project.get").at("media");
	for (size_t i = 0; i < media.size(); ++i)
	{
		const auto found =
			std::find_if(loaded.begin(), loaded.end(), [&](const Json& entry) { return entry.at("id") == media[i]; });
		REQUIRE(found != loaded.end());
		CHECK(samplesOf(found->at("path").get<std::string>()) == std::vector<float>(1000, files[i].second));
	}
}

TEST_CASE("embedded files that differ only in the case of a non-ASCII letter keep apart on load", "[integration]")
{
	Session project;
	const Session::Track one = project.addTrack("One");
	project.insertGain(one.channel, -6.0);
	const Session::Track two = project.addTrack("Two");
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {one.track, two.track}}, {"tail", 0}});
	const auto pathOf = [&frozen](size_t i)
	{ return fs::u8path(frozen.at("tracks").at(i).at("frozen").at("path").get<std::string>()); };

	// Übung.wav and übung.wav in two folders go into the file as two entries, which the zip tells apart, but the
	// file systems of Windows and macOS see as one name: loading must not extract the second over the first. On a
	// file system that keeps the names apart, as Linux's do, this passes also without that care. It holds for every
	// embedded file: two media files of those names, each played by an event, go in as audio/Übung.wav and
	// audio/übung.wav, as the save folds the case of ASCII letters only.
	const fs::path oneName = fs::u8path("Übung.wav");
	const fs::path twoName = fs::u8path("übung.wav");
	const gnubase::test::TempDir third;
	const gnubase::test::TempDir fourth;
	const auto addMedia = [&project](const fs::path& file, float level, ObjectId track)
	{
		gnubase::test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(2000, level);
		gnubase::test::writeWav(file, audio);
		const Json added = run(project.client, "media.add", {{"path", file.u8string()}});
		const Json clip = run(project.client, "clip.add", {{"media", added.at("media").at("id")}});
		run(project.client, "audioEvent.add",
			{{"track", track}, {"clip", clip.at("clip").at("id")}, {"position", 20000}});
		return added.at("media").at("id").get<ObjectId>();
	};
	const ObjectId oneMedia = addMedia(third.path() / oneName, 0.25f, one.track);
	const ObjectId twoMedia = addMedia(fourth.path() / twoName, -0.75f, two.track);
	const std::vector<float> oneMediaSamples = samplesOf((third.path() / oneName).u8string());
	const std::vector<float> twoMediaSamples = samplesOf((fourth.path() / twoName).u8string());

	run(project.client, "project.save", {{"embedMedia", false}});
	const fs::path saved = project.media.path() / "project.dawproject";
	const gnubase::test::TempDir first;
	const gnubase::test::TempDir second;
	fs::copy_file(pathOf(0), first.path() / oneName);
	fs::copy_file(pathOf(1), second.path() / twoName);
	const std::vector<float> oneSamples = samplesOf((first.path() / oneName).u8string());
	const std::vector<float> twoSamples = samplesOf((second.path() / twoName).u8string());
	REQUIRE(firstDifference(oneSamples, twoSamples) >= 0);
	Project file = loadDawProject(saved.u8string(), (project.folder.path() / "media").u8string());
	const auto refer = [&file](ObjectId track, const fs::path& path)
	{
		std::optional<Freeze>& freeze = file.trackById.at(track).frozen;
		REQUIRE(freeze.has_value());
		if (freeze)
			freeze->path = path.u8string();
	};
	refer(one.track, first.path() / oneName);
	refer(two.track, second.path() / twoName);
	DawProjectSaveOptions options;
	options.embedMedia = true;
	saveDawProject(file, saved.u8string(), options);

	run(project.client, "project.load", {{"path", saved.u8string()}});
	const auto loaded = [&project](ObjectId track)
	{ return project.track(track).at("frozen").at("path").get<std::string>(); };
	CHECK(firstDifference(samplesOf(loaded(one.track)), oneSamples) == -1);
	CHECK(firstDifference(samplesOf(loaded(two.track)), twoSamples) == -1);
	const auto loadedMedia = [&project](ObjectId id)
	{
		std::string path;
		const Json current = run(project.client, "project.get");
		for (const Json& media : current.at("media"))
			if (media.at("id") == id)
				path = media.at("path").get<std::string>();
		REQUIRE(!path.empty());
		return path;
	};
	// Extracted next to the file, each from its own entry, which kept its name in the file: the second track's, which
	// loads later, is numbered only where the file system reads the two names as one.
	const fs::path extracted = project.media.path() / "project media" / "audio";
	const bool folds = fs::equivalent(extracted / oneName, extracted / twoName);
	CHECK(fs::u8path(loadedMedia(oneMedia)) == extracted / oneName);
	CHECK(fs::u8path(loadedMedia(twoMedia)) == extracted / (folds ? fs::u8path("2-übung.wav") : twoName));
	CHECK(firstDifference(samplesOf(loadedMedia(oneMedia)), oneMediaSamples) == -1);
	CHECK(firstDifference(samplesOf(loadedMedia(twoMedia)), twoMediaSamples) == -1);
}

TEST_CASE("a backup carries the freeze files along", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::vector<float> rendered = samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	// A duplicated frozen track plays the same freeze file, which the backup copies once.
	run(project.client, "track.duplicate", {{"track", audio.track}});
	const auto paths = [&project]
	{
		std::vector<std::string> result;
		const Json current = run(project.client, "project.get");
		for (const Json& track : current.at("tracks"))
			result.push_back(track.at("frozen").at("path").get<std::string>());
		return result;
	};
	const fs::path folder = project.folder.path() / "backup";
	const Json job = run(project.client, "project.backup", {{"folder", folder.u8string()}, {"name", "copy"}});
	Json state = waitForJob(project.client, job.at("job").at("id").get<uint64_t>());
	INFO(state.dump());
	REQUIRE(state.at("state") == "done");
	CHECK(state.at("result").at("missing").empty());
	CHECK(state.at("result").at("files") == 2); // the ramp and the freeze file

	run(project.client, "project.load", {{"path", (folder / "copy.dawproject").u8string()}});
	const std::string path = project.track(audio.track).at("frozen").at("path").get<std::string>();
	CHECK(fs::u8path(path) == folder / "Freeze" / "Ramp.wav");
	CHECK(paths() == std::vector<std::string>{path, path});
	CHECK(firstDifference(samplesOf(path), rendered) == -1);

	// A freeze file that can't be read is reported, and keeps its path.
	fs::remove(fs::u8path(path));
	const Json again =
		run(project.client, "project.backup", {{"folder", (project.folder.path() / "again").u8string()}});
	state = waitForJob(project.client, again.at("job").at("id").get<uint64_t>());
	REQUIRE(state.at("state") == "done");
	// Reported for each track that plays it.
	const Json missing = state.at("result").at("missing");
	REQUIRE(missing.size() == 2);
	CHECK(missing.at(0) == Json{{"track", audio.track}, {"path", path}});
	CHECK(missing.at(1).at("path") == path);
	CHECK(!fs::exists(project.folder.path() / "again" / "Freeze"));
}

TEST_CASE("media.prepareArchive copies freeze files from outside the project folder into its Freeze folder (#871)",
	"[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::string freeze = frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>();
	const auto copy =
		run(project.client, "track.duplicate", {{"track", audio.track}}).at("track").at("id").get<ObjectId>();
	// Saved into another folder without its files, the project still plays the freeze file from the old one.
	const fs::path folder = project.folder.path() / "moved";
	fs::create_directories(folder);
	run(project.client, "project.save", {{"path", (folder / "moved.dawproject").u8string()}, {"embedMedia", false}});

	SECTION("for the tracks that play it")
	{
		const Json job = run(project.client, "media.prepareArchive").at("job");
		const Json done = waitForJob(project.client, job.at("id").get<uint64_t>());
		REQUIRE(done.at("state") == "done");
		// Copied once for the two tracks that play it, which play the copy now, as one undo step with the media's.
		const std::string copied = (folder / "Freeze" / fs::u8path(freeze).filename()).u8string();
		CHECK(done.at("result").at("copied").at(1) ==
			Json{{"tracks", {audio.track, copy}}, {"from", freeze}, {"to", copied}});
		CHECK(project.track(audio.track).at("frozen").at("path") == copied);
		CHECK(project.track(copy).at("frozen").at("path") == copied);
		CHECK(firstDifference(samplesOf(copied), samplesOf(freeze)) == -1);
		run(project.client, "history.undo");
		CHECK(project.track(audio.track).at("frozen").at("path") == freeze);
		CHECK(project.track(copy).at("frozen").at("path") == freeze);
	}

	SECTION("but not for a track unfrozen meanwhile")
	{
		const Json done =
			gnubase::test::whileHeld(project.engine, project.client, "media.prepareArchive", Json::object(),
				[&project, copy](uint64_t) { run(project.client, "track.unfreeze", {{"tracks", {copy}}}); });
		REQUIRE(done.at("state") == "done");
		const Json copied = done.at("result").at("copied").at(1);
		CHECK(copied.at("tracks") == Json::array({audio.track}));
		CHECK(done.at("result").at("changedTracks") == Json::array({copy}));
		CHECK(project.track(audio.track).at("frozen").at("path") == copied.at("to"));
	}

	SECTION("but removes the copy that no track plays any more")
	{
		const Json done = gnubase::test::whileHeld(project.engine, project.client, "media.prepareArchive",
			Json::object(), [&project, &audio, copy](uint64_t)
			{ run(project.client, "track.unfreeze", {{"tracks", {audio.track, copy}}}); });
		REQUIRE(done.at("state") == "done");
		CHECK(done.at("result").at("copied").size() == 1); // the media file
		CHECK(done.at("result").at("changedTracks") == Json::array({audio.track, copy}));
		CHECK(!fs::exists(folder / "Freeze" / fs::u8path(freeze).filename()));
	}

	SECTION("and lists one it can't read as missing, whose tracks keep its path")
	{
		fs::remove(fs::u8path(freeze));
		const Json job = run(project.client, "media.prepareArchive").at("job");
		const Json done = waitForJob(project.client, job.at("id").get<uint64_t>());
		REQUIRE(done.at("state") == "done");
		CHECK(done.at("result").at("missing") == Json::array({{{"tracks", {audio.track, copy}}, {"path", freeze}}}));
		CHECK(done.at("result").at("copied").size() == 1);
		CHECK(project.track(audio.track).at("frozen").at("path") == freeze);
		CHECK(project.track(copy).at("frozen").at("path") == freeze);
	}

	SECTION("but not with media, which limits it to those media files")
	{
		const Json media = run(project.client, "project.get").at("media");
		REQUIRE(media.size() == 1);
		const Json job = run(project.client, "media.prepareArchive", {{"media", {media.at(0).at("id")}}}).at("job");
		const Json done = waitForJob(project.client, job.at("id").get<uint64_t>());
		REQUIRE(done.at("state") == "done");
		CHECK(done.at("result").at("copied").size() == 1);
		CHECK(done.at("result").at("copied").at(0).contains("media"));
		CHECK(project.track(audio.track).at("frozen").at("path") == freeze);
		CHECK(!fs::exists(folder / "Freeze"));
	}
}

TEST_CASE("track.relinkFreeze skips what it can't relink (#871)", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const Session::Track loose = project.addTrack("Loose");
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const std::string freeze = frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>();
	const fs::path copy = project.folder.path() / "copy.wav";
	fs::copy_file(fs::u8path(freeze), copy);
	const fs::path mono = project.folder.path() / "mono.wav";
	gnubase::test::writeWav(mono, {std::vector<float>(100, 0.5f), 1, 48000});
	const Json skipped = run(project.client, "track.relinkFreeze",
		{{"files",
			{{{"track", audio.track}, {"from", "elsewhere.wav"}, {"path", copy.u8string()}},
				{{"track", audio.track}, {"from", freeze}, {"path", mono.u8string()}},
				{{"track", audio.track}, {"from", freeze}, {"path", (project.folder.path() / "gone.wav").u8string()}},
				{{"track", loose.track}, {"from", freeze}, {"path", copy.u8string()}},
				{{"track", 9999}, {"from", freeze}, {"path", copy.u8string()}}}}});
	CHECK(skipped.at("relinked").empty());
	CHECK(skipped.at("skipped") == Json::array({audio.track, audio.track, audio.track, loose.track, 9999}));
	const Json entry = {{"track", audio.track}, {"from", freeze}, {"path", copy.u8string()}};
	CHECK(run(project.client, "track.relinkFreeze", {{"files", {entry}}, {"project", 9999}}).at("relinked").empty());
	CHECK(run(project.client, "track.relinkFreeze", {{"files", {entry}}}).at("relinked") == Json::array({audio.track}));
	CHECK(project.track(audio.track).at("frozen").at("path") == copy.u8string());
}

TEST_CASE(
	"the first save of a project copies its freeze files into the project's Freeze folder (#871)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::writeWav(dir.path() / "tone.wav", {std::vector<float>(4800, 0.5f), 1, 48000});
	const auto track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const Json media = run(client, "media.add", {{"path", (dir.path() / "tone.wav").u8string()}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", 0}});
	const Json frozen = run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}});
	const fs::path freeze = fs::u8path(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	CHECK(freeze.parent_path() == dir.path() / "settings" / "Recordings" / "Freeze");

	const Json saved = run(client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	REQUIRE(saved.at("job").is_object());
	REQUIRE(waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Json project = run(client, "project.get");
	CHECK(project.at("tracks").at(0).at("frozen").at("path") == (dir.path() / "Freeze" / freeze.filename()).u8string());
	CHECK(project.at("media").at(0).at("path") == (dir.path() / "tone.wav").u8string()); // not in Recordings: it stays
}

TEST_CASE(
	"freezing and render in place refuse an unsaved project without a folder to write into (#2001)", "[integration]")
{
	const gnubase::test::TempDir dir;
	const fs::path file = dir.path() / "not a folder";
	REQUIRE(std::ofstream(file) << "a file");
	gnubase::test::writeWav(dir.path() / "tone.wav", {std::vector<float>(4800, 0.5f), 1, 48000});
	const gnubase::test::TempFolderAt temporary(file); // and there is no settings folder
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const auto track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const Json media = run(client, "media.add", {{"path", (dir.path() / "tone.wav").u8string()}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", 0}});
	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}), ContainsSubstring("no folder"));
	CHECK_THAT(reject(client, "track.renderInPlace", {{"tracks", {track}}}), ContainsSubstring("no folder"));
	CHECK(run(client, "project.get") == before);
	CHECK(!fs::exists(fs::current_path() / "Freeze"));
}

TEST_CASE("a cancelled backup leaves no Freeze folder behind (#871)", "[integration]")
{
	Session project;
	const Session::Track synth = project.addSynth();
	run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
	// With no media to copy (no event plays the ramp), the backup's first progress is the freeze file's, before it
	// makes the Freeze folder: held there and cancelled, it stops once it has made it.
	const fs::path folder = project.folder.path() / "backup";
	const Json cancelled = gnubase::test::whileHeld(project.engine, project.client, "project.backup",
		{{"folder", folder.u8string()}, {"removeUnused", true}},
		[&project](uint64_t job) { run(project.client, "job.cancel", {{"job", job}}); });
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(!fs::exists(folder));
}

TEST_CASE("a failed backup leaves no Freeze folder behind (#871)", "[integration]")
{
	Session project;
	const Session::Track synth = project.addSynth();
	run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
	// The backup fails after it copied the freeze file: its project file can't be written because a directory takes
	// the name of the temporary file it starts. What it wrote goes, including the Freeze folder.
	const fs::path folder = project.folder.path() / "backup";
	const auto hook = std::make_shared<std::atomic<bool>>(false);
	project.engine.setJobProgressHook(
		[hook, folder](uint64_t, const std::string& kind)
		{
			if (kind != "project.backup" || hook->exchange(true))
				return;
			std::error_code error;
			fs::create_directories(folder / "copy.dawproject.saving", error);
		});
	const Json started = run(
		project.client, "project.backup", {{"folder", folder.u8string()}, {"name", "copy"}, {"removeUnused", true}});
	const Json failed = waitForJob(project.client, started.at("job").at("id").get<uint64_t>());
	project.engine.setJobProgressHook({});
	CHECK(*hook);
	CHECK(failed.at("state") == "failed");
	CHECK(!fs::exists(folder));
}

TEST_CASE("a frozen track neither monitors nor records", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const Session::Track other = project.addTrack("Other");
	const auto buttons = [&project](ObjectId channel) { return project.buttons(channel); };
	run(project.client, "channel.set", {{"channel", audio.channel}, {"monitor", true}, {"recordEnable", true}});

	// Freezing turns both buttons off in the same step, and they can't be turned on again while it is frozen.
	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	CHECK(buttons(audio.channel) == std::pair{false, false});
	CHECK_THAT(reject(project.client, "channel.set", {{"channel", audio.channel}, {"monitor", true}}),
		ContainsSubstring("frozen"));
	CHECK_THAT(reject(project.client, "channel.set", {{"channel", audio.channel}, {"recordEnable", true}}),
		ContainsSubstring("frozen"));

	// A channel linked to it doesn't pass them on to it.
	run(project.client, "linkGroup.add", {{"channels", {audio.channel, other.channel}}, {"record", true}});
	run(project.client, "channel.set", {{"channel", other.channel}, {"monitor", true}, {"recordEnable", true}});
	CHECK(buttons(other.channel) == std::pair{true, true});
	CHECK(buttons(audio.channel) == std::pair{false, false});

	// Undoing the freeze brings them back.
	for (int step = 0; step < 3; ++step) // the buttons of the other channel, the link group and the freeze
		run(project.client, "history.undo");
	CHECK(project.track(audio.track).at("frozen").is_null());
	CHECK(buttons(audio.channel) == std::pair{true, true});

	SECTION("nor through a VCA fader")
	{
		run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
		const auto vca = run(project.client, "track.add", {{"type", "vca"}}).at("channel").at("id").get<ObjectId>();
		run(project.client, "linkGroup.add", {{"channels", {audio.channel, other.channel}}, {"vca", vca}});
		run(project.client, "channel.set", {{"channel", vca}, {"monitor", true}, {"recordEnable", true}});
		CHECK(buttons(other.channel) == std::pair{true, true});
		CHECK(buttons(audio.channel) == std::pair{false, false});
	}

	SECTION("nor when a file says it does")
	{
		// A file from a build that let a frozen track keep its buttons: they are off when it loads.
		run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
		run(project.client, "project.save", {{"embedMedia", false}});
		const fs::path saved = project.media.path() / "project.dawproject";
		Project file = loadDawProject(saved.u8string(), (project.folder.path() / "media").u8string());
		file.channels.at(audio.channel).monitor = true;
		file.channels.at(audio.channel).recordEnable = true;
		DawProjectSaveOptions options;
		options.embedMedia = false;
		saveDawProject(file, saved.u8string(), options);
		run(project.client, "project.load", {{"path", saved.u8string()}});
		CHECK(!project.track(audio.track).at("frozen").is_null());
		CHECK(buttons(audio.channel) == std::pair{false, false});
	}
}

TEST_CASE("a MIDI track that plays a frozen instrument track neither monitors nor records", "[integration]")
{
	Session project;
	const Session::Track synth = project.addSynth();
	const Json added = run(project.client, "track.add", {{"type", "midi"}, {"name", "Keys"}});
	const auto keys = added.at("channel").at("id").get<ObjectId>();
	const auto loose = run(project.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	run(project.client, "channel.set", {{"channel", keys}, {"output", synth.channel}, {"recordEnable", true}});
	run(project.client, "channel.set", {{"channel", loose}, {"monitor", true}});

	// The freeze file plays its notes instead of the instrument.
	run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
	CHECK(project.buttons(keys) == std::pair{false, false});
	CHECK(project.buttons(loose) == std::pair{true, false}); // it plays no frozen track
	CHECK_THAT(reject(project.client, "channel.set", {{"channel", keys}, {"recordEnable", true}}),
		ContainsSubstring("frozen"));
	// Nor does a MIDI track go to it with its buttons on.
	CHECK_THAT(reject(project.client, "channel.set", {{"channel", loose}, {"output", synth.channel}}),
		ContainsSubstring("frozen"));
	run(project.client, "channel.set", {{"channel", loose}, {"monitor", false}, {"output", synth.channel}});

	run(project.client, "track.unfreeze", {{"tracks", {synth.track}}});
	run(project.client, "channel.set", {{"channel", keys}, {"recordEnable", true}});
	CHECK(project.buttons(keys) == std::pair{false, true});
}

TEST_CASE("freezing refuses what it can't freeze", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const auto midi = run(project.client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	const auto empty = run(project.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(
		reject(project.client, "track.freeze", {{"tracks", {midi}}}), ContainsSubstring("standalone rack returns"));
	CHECK_THAT(reject(project.client, "track.freeze", {{"tracks", {empty}}}), ContainsSubstring("nothing"));
	CHECK_THAT(
		reject(project.client, "track.freeze", {{"tracks", {audio.track, audio.track}}}), ContainsSubstring("twice"));
	CHECK_THAT(
		reject(project.client, "track.unfreeze", {{"tracks", {audio.track}}}), ContainsSubstring("isn't frozen"));
	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	CHECK_THAT(
		reject(project.client, "track.freeze", {{"tracks", {audio.track}}}), ContainsSubstring("frozen already"));
}

TEST_CASE("render in place puts what a track plays on a new audio track", "[integration]")
{
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	const ObjectId gain = project.insertGain(mono.channel, -6.0);
	run(project.client, "channel.set", {{"channel", mono.channel}, {"volume", -3.0}, {"pan", -0.5}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> live = project.mainMix();

	SECTION("with its channel settings")
	{
		const Json result =
			run(project.client, "track.renderInPlace", {{"tracks", {mono.track}}, {"sourceTracks", "mute"}});
		REQUIRE(result.at("tracks").size() == 1);
		const ObjectId rendered = result.at("tracks").at(0).get<ObjectId>();
		const Json state = run(project.client, "project.get");
		// Below the track, as a mono track with the fader and pan, playing one event from where the track's starts.
		std::vector<ObjectId> order;
		for (const Json& track : state.at("tracks"))
			order.push_back(track.at("id").get<ObjectId>());
		REQUIRE(order.size() == 2);
		CHECK(order[1] == rendered);
		const Json track = project.track(rendered);
		CHECK(track.at("name") == "Mono (Rendered)");
		CHECK(track.at("type") == "audio");
		for (const Json& channel : state.at("channels"))
			if (channel.at("track") == rendered)
			{
				CHECK(channel.at("format") == "mono");
				CHECK(channel.at("volume") == -3.0);
				CHECK(channel.at("pan") == -0.5);
				CHECK(channel.at("slots").empty());
			}
		for (const Json& event : state.at("audioEvents"))
			if (event.at("id") == result.at("events").at(0))
				CHECK(event.at("position") == 1000);
		CHECK(project.track(mono.track).at("enabled") == true);
		run(project.client, "audio.render", {{"frames", 4096}}); // the mute glides there
		CHECK(firstDifference(project.mainMix(), live) == -1);
		run(project.client, "history.undo");
		CHECK(run(project.client, "project.get").at("tracks").size() == 1);
	}

	SECTION("through its complete signal path")
	{
		const Json result = run(project.client, "track.renderInPlace",
			{{"tracks", {mono.track}}, {"processing", "completeSignalPath"}, {"sourceTracks", "remove"},
				{"name", "printed"}});
		const Json state = run(project.client, "project.get");
		REQUIRE(state.at("tracks").size() == 1);
		for (const Json& channel : state.at("channels"))
		{
			CHECK(channel.at("format") == "stereo"); // the panner's output
			CHECK(channel.at("volume") == 0.0);
		}
		for (const Json& media : state.at("media"))
			if (media.at("id") == result.at("media").at(0))
				CHECK(
					fs::u8path(media.at("path").get<std::string>()) == project.media.path() / "Audio" / "printed.wav");
		CHECK(firstDifference(project.mainMix(), live) == -1);
	}

	SECTION("dry, with a range")
	{
		run(project.client, "channel.set", {{"channel", mono.channel}, {"preFaderSlots", 0}});
		const Json result = run(project.client, "track.renderInPlace",
			{{"tracks", {mono.track}}, {"processing", "dry"}, {"start", 2000}, {"end", 3000},
				{"sourceTracks", "disable"}});
		CHECK(project.track(mono.track).at("enabled") == false);
		std::string path;
		const Json state = run(project.client, "project.get");
		for (const Json& media : state.at("media"))
			if (media.at("id") == result.at("media").at(0))
				path = media.at("path").get<std::string>();
		const std::vector<float> dry = samplesOf(path);
		REQUIRE(dry.size() == 1000);
		CHECK(dry[0] == 1001.0f / 8192.0f); // the ramp's left channel, from frame 1000 of the event
		// A copy of the plugin plays on the new track.
		CHECK(project.slotNodes() == 2);
		const Json copy = run(project.client, "plugin.get", {{"slot", state.at("slots").back().at("id")}});
		CHECK(copy.at("slot").at("id") != gain);
		CHECK(copy.at("slot").at("plugin") == "builtin:gainPan");
		CHECK(copy.at("slot").at("preFader") == false);
		for (const Json& channel : state.at("channels"))
			if (channel.at("track") == result.at("tracks").at(0))
				CHECK(channel.at("preFaderSlots") == 0);
	}
}

TEST_CASE("render in place keeps the surround panner where the file lacks it (#188)", "[integration]")
{
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	const Json bus = run(project.client, "bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id");
	run(project.client, "channel.set",
		{{"channel", mono.channel}, {"output", bus}, {"pan", -0.5}, {"surround", {{"front", -1.0}, {"lfe", 25.0}}},
			{"speakerStates", {{"C", {{"solo", true}}}}}});
	const Session::Track other = project.addTrack("Other", 1); // a mixdown needs several
	run(project.client, "channel.set", {{"channel", other.channel}, {"output", bus}});
	const Json lane = run(project.client, "automationLane.add",
		{{"track", mono.track}, {"target", {{"type", "strip"}, {"parameter", StripParameter::SurroundFront}}}})
						  .at("lane")
						  .at("id");
	const auto [processing, mixdown] = GENERATE(table<std::string, bool>(
		{{"channelSettings", false}, {"dry", false}, {"channelSettings", true}, {"completeSignalPath", false}}));
	CAPTURE(processing, mixdown);
	const bool rendered = mixdown || processing == "completeSignalPath"; // the pan
	const Json tracks = mixdown ? Json::array({mono.track, other.track}) : Json::array({mono.track});
	// While it renders, what the file doesn't hold can change.
	const Json finished = gnubase::test::whileHeld(project.engine, project.client, "track.renderInPlace",
		{{"tracks", tracks}, {"processing", processing}, {"mixdown", mixdown}, {"tail", 0}},
		[&](uint64_t)
		{
			const Json set = {{"channel", mono.channel}, {"surround", {{"front", -0.5}}},
				{"speakerStates", {{"C", {{"solo", false}}}, {"L", {{"mute", true}}}}}};
			const Json point = {{"lane", lane}, {"points", {{{"position", 0}, {"value", -0.5}}}}};
			if (rendered)
			{
				CHECK_THAT(reject(project.client, "channel.set", set), ContainsSubstring("being rendered"));
				CHECK_THAT(reject(project.client, "automationPoint.add", point), ContainsSubstring("being rendered"));
			}
			else
			{
				run(project.client, "channel.set", set);
				run(project.client, "automationPoint.add", point);
			}
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	const Json track = finished.at("result").at("tracks").at(0);
	const Json state = run(project.client, "project.get");
	for (const Json& channel : state.at("channels"))
		if (channel.at("track") == track)
		{
			CHECK(channel.at("format") == (rendered ? "5.1" : "mono"));
			CHECK(channel.at("pan") == (rendered ? 0.0 : -0.5));
			CHECK(channel.at("surround").at("front") == (rendered ? 1.0 : -0.5));
			CHECK(channel.at("surround").at("lfe") == (rendered ? 0.0 : 25.0));
			CHECK(channel.at("speakerStates") ==
				(rendered ? Json::object() : Json{{"L", {{"disabled", false}, {"mute", true}, {"solo", false}}}}));
		}
}

TEST_CASE("a complete signal path and a mixdown give the new track the 3D or Ambisonics format of the bus (#188, #190)",
	"[integration]")
{
	Session project;
	const std::string format = GENERATE("7.1.4", "5.1.2", "1OA");
	const auto [processing, mixdown] = GENERATE(table<std::string, bool>(
		{{"completeSignalPath", false}, {"completeSignalPath", true}, {"channelSettings", true}}));
	CAPTURE(format, processing, mixdown);
	const Json bus = run(project.client, "bus.add", {{"direction", "output"}, {"format", format}}).at("bus").at("id");
	const Session::Track one = project.addTrack("One", 1);
	const Session::Track two = project.addTrack("Two");
	for (const ObjectId channel : {one.channel, two.channel})
		run(project.client, "channel.set", {{"channel", channel}, {"output", bus}});
	run(project.client, "channel.set", {{"channel", one.channel}, {"pan", -0.5}, {"surround", {{"front", -0.5}}}});
	gnubase::test::TempDir folder;
	const auto played = [&]
	{
		const Json result = run(project.client, "mixdown.export",
			{{"folder", folder.path().u8string()}, {"name", "bus"}, {"channels", {bus}}, {"start", 0}, {"end", 4000},
				{"sampleFormat", "float32"}});
		return samplesOf(result.at("files").at(0).at("path").get<std::string>());
	};
	const Json tracks = mixdown ? Json::array({one.track, two.track}) : Json::array({one.track});
	if (!mixdown)
		run(project.client, "track.set", {{"track", two.track}, {"enabled", false}});
	const std::vector<float> before = played();

	const Json result = run(project.client, "track.renderInPlace",
		{{"tracks", tracks}, {"processing", processing}, {"mixdown", mixdown}, {"sourceTracks", "mute"}});
	REQUIRE(result.at("tracks").size() == 1);
	Json channel;
	const Json state = run(project.client, "project.get");
	for (const Json& each : state.at("channels"))
		if (each.at("track") == result.at("tracks").at(0))
			channel = each;
	REQUIRE(channel.is_object());
	CHECK(channel.at("format") == format);
	CHECK(channel.at("output") == bus);
	// Each channel of the file plays on its own speaker: the bus plays what it played.
	const std::vector<float> after = played();
	CHECK(std::any_of(after.begin(), after.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
	CHECK(nullTest(after, before) < 1e-6F);
}

TEST_CASE("render in place with channel settings keeps the post-fader slots on the new track (#3023)", "[integration]")
{
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	project.insertGain(mono.channel, -6.0);
	run(project.client, "channel.set",
		{{"channel", mono.channel}, {"preFaderSlots", 1}, {"volume", 6.0}, {"pan", -0.5}});
	// A limiter behind the fader: before it, or without the fader's gain, it would play something else.
	const ObjectId post =
		run(project.client, "plugin.insert", {{"channel", mono.channel}, {"plugin", "builtin:limiter"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	project.activate({mono.channel});
	run(project.client, "parameter.set",
		{{"channel", mono.channel}, {"target", {{"type", "plugin"}, {"slot", post}, {"parameter", 1}}},
			{"value", -12.0}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> live = project.mainMix();
	const auto channelOf = [&project](const Json& track)
	{
		const Json state = run(project.client, "project.get");
		for (const Json& channel : state.at("channels"))
			if (channel.at("track") == track)
				return channel;
		return Json();
	};
	const bool frozen = GENERATE(false, true);
	CAPTURE(frozen);
	if (frozen)
		run(project.client, "track.freeze", {{"tracks", {mono.track}}, {"tail", 0}});

	const Json rendered =
		run(project.client, "track.renderInPlace", {{"tracks", {mono.track}}, {"sourceTracks", "mute"}})
			.at("tracks")
			.at(0);
	const Json channel = channelOf(rendered);
	REQUIRE(channel.is_object());
	CHECK(channel.at("volume") == 6.0);
	CHECK(channel.at("preFaderSlots") == 0);
	REQUIRE(channel.at("slots").size() == 1);
	CHECK(channel.at("slots").at(0) != post);
	const Json copy = run(project.client, "plugin.get", {{"slot", channel.at("slots").at(0)}}).at("slot");
	CHECK(copy.at("plugin") == "builtin:limiter");
	CHECK(copy.at("preFader") == false);
	project.activate({channel.at("id").get<ObjectId>()});
	run(project.client, "audio.render", {{"frames", 4096}}); // the mute glides there
	CHECK(nullTest(project.mainMix(), live) < 1e-6f);

	// The copy is a plugin of its own, and undo takes it away.
	run(project.client, "plugin.remove", {{"slot", channel.at("slots").at(0)}});
	run(project.client, "audio.render", {{"frames", 4096}});
	CHECK(nullTest(project.mainMix(), live) > 0.01f);
	run(project.client, "history.undo");
	run(project.client, "history.undo");
	CHECK(run(project.client, "project.get").at("slots").size() == 2);
}

TEST_CASE("a mixdown with channel settings refuses post-fader slots that play (#3023)", "[integration]")
{
	Session project;
	const Session::Track one = project.addTrack("One");
	const Session::Track two = project.addTrack("Two");
	run(project.client, "channel.set", {{"channel", two.channel}, {"preFaderSlots", 0}});
	const ObjectId post = project.insertGain(two.channel, -6.0);
	Json request = {{"tracks", {one.track, two.track}}, {"mixdown", true}};
	CHECK_THAT(reject(project.client, "track.renderInPlace", request),
		ContainsSubstring("Two has ") && ContainsSubstring("post-fader slot"));
	CHECK(project.leavesNoFile("track.renderInPlace"));

	SECTION("a bypassed one plays nothing")
	{
		run(project.client, "plugin.set", {{"slot", post}, {"bypass", true}});
	}
	SECTION("nor does a deactivated one")
	{
		run(project.client, "plugin.set", {{"slot", post}, {"active", false}});
	}
	SECTION("before the fader it is in the file")
	{
		run(project.client, "channel.set", {{"channel", two.channel}, {"preFaderSlots", 1}});
	}
	SECTION("the complete signal path has it")
	{
		request["processing"] = "completeSignalPath";
	}
	CHECK(run(project.client, "track.renderInPlace", request).at("tracks").size() == 1);
}

TEST_CASE("render in place separates events or combines adjacent blocks on one destination track", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	const Json initial = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	run(project.client, "audioEvent.set", {{"event", initial}, {"length", 1000}});
	for (const int64_t position : {2000, 5000})
		run(project.client, "audioEvent.add",
			{{"track", source.track}, {"clip", project.clip}, {"position", position}, {"length", 1000}});
	const std::string mode = GENERATE("separateEvents", "blockEvents", "oneEvent");
	const Json rendered = run(project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"mode", mode}, {"sourceTracks", "disable"}});
	REQUIRE(rendered.at("tracks").size() == 1);
	std::vector<int64_t> expectedPositions{1000};
	if (mode == "separateEvents")
		expectedPositions = {1000, 2000, 5000};
	else if (mode == "blockEvents")
		expectedPositions = {1000, 5000};
	const size_t count = expectedPositions.size();
	REQUIRE(rendered.at("events").size() == count);
	REQUIRE(rendered.at("media").size() == count);
	const Json state = run(project.client, "project.get");
	std::vector<int64_t> positions;
	for (const auto& event : state.at("audioEvents"))
		if (event.at("track") == rendered.at("tracks").at(0))
			positions.push_back(event.at("position").get<int64_t>());
	CHECK(positions == expectedPositions);
	std::set<std::string> paths;
	for (const auto& media : state.at("media"))
		if (std::find(rendered.at("media").begin(), rendered.at("media").end(), media.at("id")) !=
			rendered.at("media").end())
		{
			paths.insert(media.at("path").get<std::string>());
			const auto samples = samplesOf(media.at("path").get<std::string>());
			CHECK(samples.front() == 1.0f / 8192.0f);
			size_t expectedLength = 1000;
			if (mode == "oneEvent")
				expectedLength = 5000;
			else if (mode == "blockEvents" && media.at("id") == rendered.at("media").at(0))
				expectedLength = 2000;
			CHECK(samples.size() == expectedLength);
		}
	CHECK(paths.size() == count);
	CHECK(project.track(source.track).at("enabled") == false);
	run(project.client, "history.undo");
	CHECK(run(project.client, "project.get").at("tracks").size() == 1);
	CHECK(project.track(source.track).at("enabled") == true);
	run(project.client, "history.redo");
	CHECK(run(project.client, "project.get").at("tracks").size() == 2);
}

TEST_CASE("render in place renders only selected audio events even under an overlapping event", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	const Json selected = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	run(project.client, "audioEvent.add",
		{{"track", source.track}, {"clip", project.clip}, {"position", 1000}, {"offset", 2000}, {"length", 1000}});
	const Json rendered = run(project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"events", {selected}}, {"start", 1000}, {"end", 2000}});
	const Json state = run(project.client, "project.get");
	for (const auto& media : state.at("media"))
		if (media.at("id") == rendered.at("media").at(0))
		{
			const auto samples = samplesOf(media.at("path").get<std::string>());
			REQUIRE(samples.size() == 1000);
			CHECK(samples.front() == 1.0f / 8192.0f);
			CHECK(samples.back() == 1000.0f / 8192.0f);
		}
	CHECK(state.at("audioEvents").size() == 3);
}

TEST_CASE("render in place mutes the source events and hides the source tracks it is told to", "[integration]")
{
	// Mute Source Events and Hide Source Tracks (reference manual pp. 1473, 1476). The mute is in the render's undo
	// step; what the project window hides is a setting, not an undo step (trackVisibility.set), so undo leaves it.
	Session project;
	const Session::Track source = project.addTrack("Ramp");
	const Json event = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	// A locked track's events can't be muted (#2929), which it says before it renders.
	run(project.client, "track.set", {{"track", source.track}, {"lock", true}});
	for (const Json& options : {Json{{"events", {event}}, {"sourceEvents", "mute"}}, Json{{"sourceTracks", "remove"}}})
	{
		Json parameters = options;
		parameters["tracks"] = {source.track};
		CHECK_THAT(reject(project.client, "track.renderInPlace", parameters), ContainsSubstring("locked"));
	}
	run(project.client, "track.set", {{"track", source.track}, {"lock", false}});
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {source.track}}, {"sourceEvents", "mute"}}),
		ContainsSubstring("events or a range"));
	const Json rendered = run(project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"events", {event}}, {"sourceEvents", "mute"}, {"hideSourceTracks", true}});
	const auto muted = [&project, &event]
	{
		bool found = false;
		const Json state = run(project.client, "project.get");
		for (const Json& each : state.at("audioEvents"))
			if (each.at("id") == event)
				found = each.at("mute").get<bool>();
		return found;
	};
	CHECK(muted());
	CHECK(run(project.client, "trackVisibility.get").at("hidden") == Json::array({source.track}));
	CHECK(rendered.at("tracks").size() == 1);
	run(project.client, "history.undo");
	CHECK_FALSE(muted());
	CHECK(run(project.client, "trackVisibility.get").at("hidden") == Json::array({source.track}));
}

TEST_CASE("render in place mutes a range's source events as the range tool's preference says (#760)", "[integration]")
{
	// Mute Source Events for a range selection (reference manual p. 1476) follows Range Tool Splits Partly Selected
	// Events (pp. 293, 1595), as Mute on a range does: on, the events are cut at the range's edges and what lies in
	// it is muted; off, every event the range touches is muted whole. Either way in the render's undo step.
	Session project;
	const Session::Track source = project.addTrack("Ramp"); // from 1000 to 7000
	const Json range = {{"tracks", {source.track}}, {"start", 2000}, {"end", 4000}, {"sourceEvents", "mute"}};
	const auto events = [&project, &source]
	{
		std::vector<std::pair<int64_t, bool>> found;
		const Json state = run(project.client, "project.get");
		for (const Json& each : state.at("audioEvents"))
			if (each.at("track") == source.track)
				found.emplace_back(each.at("position").get<int64_t>(), each.at("mute").get<bool>());
		std::sort(found.begin(), found.end());
		return found;
	};
	using Events = std::vector<std::pair<int64_t, bool>>;
	run(project.client, "track.renderInPlace", range);
	CHECK(events() == Events{{1000, true}});
	run(project.client, "history.undo");
	CHECK(events() == Events{{1000, false}});
	run(project.client, "settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	run(project.client, "track.renderInPlace", range);
	CHECK(events() == Events{{1000, false}, {2000, true}, {4000, false}});
	run(project.client, "history.undo");
	CHECK(events() == Events{{1000, false}});
}

TEST_CASE("an unfreeze with deleteFiles deletes the freeze files once it can't be undone (#760)", "[integration]")
{
	// Delete Freeze Files (reference manual p. 993). Nothing may be lost while the unfreeze can still be undone, so
	// the files go once its undo step is gone: dropped from the history, or the project closed.
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const auto freeze = [&project, &audio]
	{
		const Json frozen = run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
		return fs::u8path(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	};
	const auto unfreeze = [&project, &audio](bool deleteFiles)
	{ run(project.client, "track.unfreeze", {{"tracks", {audio.track}}, {"deleteFiles", deleteFiles}}); };
	const auto rename = [&project, &audio](const char* name)
	{ run(project.client, "track.set", {{"track", audio.track}, {"name", name}}); };

	// Undone, and the redo dropped by another edit: the track is frozen with it again.
	const fs::path first = freeze();
	unfreeze(true);
	CHECK(fs::exists(first));
	run(project.client, "history.undo");
	rename("Undone");
	CHECK(fs::exists(first));
	REQUIRE(project.track(audio.track).at("frozen").at("path") == first.u8string());
	// Dropped from the history once it is the oldest step beyond the limit.
	unfreeze(true);
	run(project.client, "history.set", {{"maxSteps", 1}});
	CHECK(fs::exists(first));
	rename("Dropped");
	CHECK_FALSE(fs::exists(first));
	run(project.client, "history.set", {{"maxSteps", 0}});
	// Undone, and its redo dropped by an unfreeze with Keep Freeze Files: that one stands, also once it is dropped.
	const fs::path second = freeze();
	unfreeze(true);
	run(project.client, "history.undo");
	unfreeze(false);
	run(project.client, "history.set", {{"maxSteps", 1}});
	rename("Kept");
	CHECK(fs::exists(second));
	run(project.client, "history.set", {{"maxSteps", 0}});

	// Closing the project deletes the files of the unfreezes that are done, and keeps those kept or undone.
	const fs::path kept = freeze();
	unfreeze(false);
	const fs::path deleted = freeze();
	unfreeze(true);
	const fs::path replaced = freeze();
	unfreeze(true);
	run(project.client, "history.undo");
	unfreeze(false);
	const fs::path undone = freeze();
	unfreeze(true);
	run(project.client, "history.undo");
	CHECK(fs::exists(deleted));
	run(project.client, "project.new");
	CHECK(fs::exists(kept));
	CHECK_FALSE(fs::exists(deleted));
	CHECK(fs::exists(replaced));
	CHECK(fs::exists(undone));
}

TEST_CASE(
	"an unfreeze with deleteFiles keeps the freeze file that the project opened next plays (#760)", "[integration]")
{
	// A revert, or loading the same file again, reuses the freeze file extracted from the project file.
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const fs::path file = project.folder.path() / "revert.dawproject";
	run(project.client, "project.save", {{"path", file.u8string()}});
	run(project.client, "project.load", {{"path", file.u8string()}});
	const std::string extracted = project.track(audio.track).at("frozen").at("path").get<std::string>();
	run(project.client, "track.unfreeze", {{"tracks", {audio.track}}, {"deleteFiles", true}});
	run(project.client, "project.revert");
	CHECK(project.track(audio.track).at("frozen").at("path") == extracted);
	CHECK(fs::exists(fs::u8path(extracted)));
}

TEST_CASE(
	"an unfreeze with deleteFiles keeps the freeze file that a duplicate of the track plays (#760)", "[integration]")
{
	// A duplicated frozen track plays the same freeze file, which the saved project still refers to.
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	const ObjectId duplicate =
		run(project.client, "track.duplicate", {{"track", audio.track}}).at("track").at("id").get<ObjectId>();
	const std::string frozen = project.track(duplicate).at("frozen").at("path").get<std::string>();
	REQUIRE(project.track(audio.track).at("frozen").at("path") == frozen);
	run(project.client, "project.save",
		{{"path", (project.folder.path() / "duplicate.dawproject").u8string()}, {"embedMedia", false}});
	run(project.client, "track.unfreeze", {{"tracks", {audio.track}}, {"deleteFiles", true}});
	run(project.client, "project.new");
	CHECK(fs::exists(fs::u8path(frozen)));
}

TEST_CASE("an unfreeze with deleteFiles deletes the freeze file when the engine shuts down (#760)", "[integration]")
{
	// Shutting down closes the project. The file goes into a folder that outlives the session's own.
	const gnubase::test::TempDir folder;
	fs::path frozen;
	{
		Session project;
		const Session::Track audio = project.addTrack("Ramp");
		run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
		const fs::path file = folder.path() / "shutdown.dawproject";
		run(project.client, "project.save", {{"path", file.u8string()}});
		run(project.client, "project.load", {{"path", file.u8string()}});
		frozen = fs::u8path(project.track(audio.track).at("frozen").at("path").get<std::string>());
		run(project.client, "track.unfreeze", {{"tracks", {audio.track}}, {"deleteFiles", true}});
		CHECK(fs::exists(frozen));
	}
	CHECK_FALSE(fs::exists(frozen));
}

TEST_CASE("hiding the source tracks still works once a hidden track has been removed", "[integration]")
{
	// The stored list keeps the removed track for undo, which trackVisibility.set refuses: the render leaves it out.
	Session project;
	const Session::Track gone = project.addTrack("Ramp");
	const Session::Track source = project.addTrack("Ramp");
	run(project.client, "trackVisibility.set", {{"hidden", {gone.track}}});
	run(project.client, "track.remove", {{"track", gone.track}});
	const Json rendered =
		run(project.client, "track.renderInPlace", {{"tracks", {source.track}}, {"hideSourceTracks", true}});
	CHECK(rendered.at("tracks").size() == 1);
	CHECK(run(project.client, "trackVisibility.get").at("hidden") == Json::array({source.track}));
}

TEST_CASE("render in place rejects invalid event selections without starting a job", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	const auto other = project.addTrack("Other", 1);
	const Json selected = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	for (const Json& events : {Json::array(), Json::array({999999}), Json::array({selected, selected})})
		CHECK(!project.client.call("track.renderInPlace", {{"tracks", {source.track}}, {"events", events}}).ok());
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {other.track}}, {"events", {selected}}}),
		ContainsSubstring("selected tracks"));
	CHECK(run(project.client, "track.renderLocks").at("locks").empty());
}

TEST_CASE("render in place isolates selected MIDI parts and uses their whole boundaries", "[integration]")
{
	Session project;
	const auto synth = project.addSynth();
	const Json part = run(project.client, "project.get").at("midiParts").at(0).at("id");
	const Json expected = run(project.client, "track.renderInPlace",
		{{"tracks", {synth.track}}, {"events", {part}}, {"mode", "separateEvents"}});
	std::vector<float> original;
	const Json before = run(project.client, "project.get");
	for (const auto& media : before.at("media"))
		if (media.at("id") == expected.at("media").at(0))
			original = samplesOf(media.at("path").get<std::string>());
	REQUIRE(original.size() == size_t{48000} * 2);
	run(project.client, "history.undo");
	const Json other = run(project.client, "midiPart.add", {{"track", synth.track}, {"position", 0}, {"length", 48000}})
						   .at("part")
						   .at("id");
	run(project.client, "note.add",
		{{"part", other}, {"notes", {{{"position", 0}, {"length", 1720320}, {"pitch", 36}, {"velocity", 1.0}}}}});
	const Json rendered = run(project.client, "track.renderInPlace", {{"tracks", {synth.track}}, {"events", {part}}});
	const Json after = run(project.client, "project.get");
	for (const auto& media : after.at("media"))
		if (media.at("id") == rendered.at("media").at(0))
			CHECK(firstDifference(samplesOf(media.at("path").get<std::string>()), original) == -1);
}

TEST_CASE("separate and block renders keep the parts feeding an instrument through a MIDI send", "[integration]")
{
	Session project;
	const auto synth = project.addSynth();
	const Json midi =
		run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}, {"output", synth.channel}});
	for (const int64_t position : {0, 24000})
	{
		const Json part = run(project.client, "midiPart.add",
			{{"track", midi.at("track").at("id")}, {"position", position}, {"length", 12000}})
							  .at("part")
							  .at("id");
		run(project.client, "note.add",
			{{"part", part}, {"notes", {{{"position", 0}, {"length", 430080}, {"pitch", 36}, {"velocity", 0.9}}}}});
	}
	const std::string mode = GENERATE("separateEvents", "blockEvents");
	const auto audioOf = [&](const Json& result)
	{
		const Json state = run(project.client, "project.get");
		std::vector<std::vector<float>> audio;
		for (const auto& id : result.at("media"))
		{
			const auto found = std::find_if(state.at("media").begin(), state.at("media").end(),
				[&](const Json& media) { return media.at("id") == id; });
			REQUIRE(found != state.at("media").end());
			audio.push_back(samplesOf(found->at("path").get<std::string>()));
			CHECK(peakOf(audio.back()) > 0.01f);
		}
		return audio;
	};
	// Direct routing provides the expected files: one per part, or one block including the overlapping send parts.
	const Json baseline = run(project.client, "track.renderInPlace", {{"tracks", {synth.track}}, {"mode", mode}});
	REQUIRE(baseline.at("media").size() == (mode == "separateEvents" ? size_t{3} : size_t{1}));
	const auto expected = audioOf(baseline);
	run(project.client, "history.undo");
	run(project.client, "channel.set",
		{{"channel", midi.at("channel").at("id")}, {"output", 0},
			{"midiSends",
				{{"slots",
					{{{"effect", "transformer"}, {"parameters", {{"value", 0}}}, {"output", synth.channel}}}}}}});
	const Json rendered = run(project.client, "track.renderInPlace", {{"tracks", {synth.track}}, {"mode", mode}});
	REQUIRE(rendered.at("tracks").size() == 1);
	const auto actual = audioOf(rendered);
	REQUIRE(actual.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
		CHECK(firstDifference(actual[i], expected[i]) == -1);
}

TEST_CASE("a render of an Ambisonics track's events keeps the head-locked source (#190)", "[integration]")
{
	Session project;
	// The channel that decodes takes Music's post-fader audio as its head-locked signal (pp. 861, 865): a render of
	// some of its events carries it, as head-tracking.md says, and not only the sources of its plugins' side-chains.
	// The complete signal path plays the track alone, so Music plays there only if the render keeps it.
	const Json room = run(project.client, "bus.add", {{"direction", "output"}, {"format", "5.1"}, {"name", "Room"}})
						  .at("bus")
						  .at("id");
	const Session::Track music = project.addTrack("Music", 1);
	run(project.client, "channel.set", {{"channel", music.channel}, {"output", 0}});
	const Json added = run(
		project.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", "1OA"}, {"name", "Ambi"}});
	const Session::Track ambi{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	run(project.client, "channel.set", {{"channel", ambi.channel}, {"output", room}});
	run(project.client, "audioEvent.add", {{"track", ambi.track}, {"clip", project.clip}, {"position", 1000}});
	ObjectId event = 0;
	const Json state = run(project.client, "project.get");
	for (const Json& each : state.at("audioEvents"))
		if (each.at("track") == ambi.track)
			event = each.at("id").get<ObjectId>();
	REQUIRE(event != 0);
	run(project.client, "channel.set", {{"channel", ambi.channel}, {"decoderSideChain", music.channel}});
	// The event's file as rendered, with the head-locked source and without it.
	const auto rendered = [&]
	{
		const Json result = run(project.client, "track.renderInPlace",
			{{"tracks", {ambi.track}}, {"events", {event}}, {"processing", "completeSignalPath"}, {"tail", 0}});
		REQUIRE(result.at("media").size() == 1);
		const Json rendered = run(project.client, "project.get");
		std::string path;
		for (const Json& media : rendered.at("media"))
			if (media.at("id") == result.at("media").at(0))
				path = media.at("path").get<std::string>();
		REQUIRE(!path.empty());
		return samplesOf(path);
	};
	const std::vector<float> locked = rendered();
	run(project.client, "history.undo");
	run(project.client, "channel.set", {{"channel", ambi.channel}, {"decoderSideChain", 0}});
	const std::vector<float> alone = rendered();
	// The head-locked ramp plays in the first where the decode of the event's own file is all the second holds.
	REQUIRE(locked.size() == alone.size());
	CHECK(peakOf(locked) > 0.1f);
	CHECK(nullTest(locked, alone) > 0.1f);
}

TEST_CASE("separate renders exclude later events from their tail and remove each source once", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	const Json first = run(project.client, "project.get").at("audioEvents").at(0).at("id");
	run(project.client, "audioEvent.set", {{"event", first}, {"length", 1000}});
	run(project.client, "audioEvent.add",
		{{"track", source.track}, {"clip", project.clip}, {"position", 3000}, {"length", 1000}});
	const Json rendered = run(project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"mode", "separateEvents"}, {"tail", 0.1}, {"sourceTracks", "remove"}});
	REQUIRE(rendered.at("tracks").size() == 1);
	REQUIRE(rendered.at("media").size() == 2);
	const Json state = run(project.client, "project.get");
	CHECK(state.at("tracks").size() == 1);
	for (const auto& media : state.at("media"))
		if (media.at("id") == rendered.at("media").at(0))
			CHECK(samplesOf(media.at("path").get<std::string>()).size() == 1000);
	run(project.client, "history.undo");
	CHECK(project.track(source.track).at("name") == "Mono");
}

TEST_CASE("separate dry renders copy the source effects once and preserve the track's audio", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	run(project.client, "audioEvent.add",
		{{"track", source.track}, {"clip", project.clip}, {"position", 10000}, {"length", 1000}});
	project.insertGain(source.channel, -6.0);
	const auto expected = project.mainMix();
	const Json rendered = run(project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"mode", "separateEvents"}, {"processing", "dry"}, {"sourceTracks", "remove"}});
	REQUIRE(rendered.at("tracks").size() == 1);
	REQUIRE(rendered.at("events").size() == 2);
	const Json state = run(project.client, "project.get");
	REQUIRE(state.at("channels").size() == 1);
	CHECK(state.at("slots").size() == 1);
	project.activate({state.at("channels").at(0).at("id").get<ObjectId>()});
	CHECK(firstDifference(project.mainMix(), expected) == -1);
}

TEST_CASE("a failed second event render removes the first file and releases every lock", "[integration]")
{
	Session project;
	const auto source = project.addTrack("Mono", 1);
	run(project.client, "audioEvent.add",
		{{"track", source.track}, {"clip", project.clip}, {"position", 10000}, {"length", 1000}});
	project.insertGain(source.channel, -6.0);
	const auto made = std::make_shared<std::atomic<int>>(0);
	project.engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t channels,
			gnubase::plugin::Host& host) -> std::unique_ptr<gnubase::plugin::Plugin>
		{
			if (++*made == 2)
				return nullptr;
			return processors::BuiltinFactory(channels).create(plugin, host);
		});
	const Json before = run(project.client, "project.get");
	const Json history = run(project.client, "history.get");
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {source.track}}, {"mode", "separateEvents"}}),
		ContainsSubstring("plugin"));
	CHECK(made->load() == 2);
	CHECK(run(project.client, "project.get") == before);
	CHECK(run(project.client, "history.get") == history);
	CHECK(run(project.client, "track.renderLocks").at("locks").empty());
	CHECK(fs::directory_iterator(project.media.path() / "Audio") == fs::directory_iterator());
}

TEST_CASE("a rendered event under a transpose event is independent of it", "[integration]")
{
	// The render holds the transposition: following the transpose track, it would be transposed again (#1368).
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	run(project.client, "transpose.add", {{"position", 0}, {"value", 5}});
	const Json result =
		run(project.client, "track.renderInPlace", {{"tracks", {mono.track}}, {"sourceTracks", "mute"}});
	const Json rendered = result.at("events").at(0);
	const Json state = run(project.client, "project.get");
	for (const Json& event : state.at("audioEvents"))
		if (event.at("id") == rendered)
			CHECK(event.at("globalTranspose") == "independent");
	const RenderSnapshot& snapshot = project.engine.renderSnapshots().acquire();
	bool found = false;
	for (const RenderChannel& channel : snapshot.channels)
		for (const RenderAudioEvent& event : channel.audioEvents)
			if (event.id == rendered.get<ObjectId>())
			{
				found = true;
				CHECK(snapshot.media.at(static_cast<size_t>(event.media)).pitch.empty());
			}
	CHECK(found);
}

TEST_CASE("a rendered event without transpose events gets the project root key and follows it", "[integration]")
{
	// As a recorded event (#1368, reference manual p. 420): changing the root key afterwards shifts the render.
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	run(project.client, "project.set", {{"rootKey", "D"}});
	const Json result =
		run(project.client, "track.renderInPlace", {{"tracks", {mono.track}}, {"sourceTracks", "mute"}});
	const auto rendered = result.at("events").at(0).get<ObjectId>();
	bool found = false;
	const Json state = run(project.client, "project.get");
	for (const Json& event : state.at("audioEvents"))
		if (event.at("id") == rendered)
		{
			found = true;
			CHECK(event.at("rootKey") == "D");
			CHECK(event.at("globalTranspose") == "follow");
		}
	CHECK(found);
	using Pitch = std::vector<dsp::PitchPoint>;
	const auto pitch = [&project, rendered]() -> std::optional<Pitch>
	{
		const RenderSnapshot& snapshot = project.engine.renderSnapshots().acquire();
		for (const RenderChannel& channel : snapshot.channels)
			for (const RenderAudioEvent& event : channel.audioEvents)
				if (event.id == rendered)
					return snapshot.media.at(static_cast<size_t>(event.media)).pitch;
		return std::nullopt;
	};
	CHECK(pitch() == Pitch{});
	run(project.client, "project.set", {{"rootKey", "E"}});
	CHECK(pitch() == Pitch{{0.0, 2.0}});
}

namespace
{
	// The path of a media file of the project.
	std::string mediaPath(Session& project, const Json& id)
	{
		std::string path;
		const Json state = run(project.client, "project.get");
		for (const Json& media : state.at("media"))
			if (media.at("id") == id)
				path = media.at("path").get<std::string>();
		REQUIRE(!path.empty());
		return path;
	}

	// The main mix's output bus.
	ObjectId mainBus(Session& project)
	{
		const Json busses = run(project.client, "project.get").at("busses");
		for (const Json& bus : busses)
			if (bus.at("mainMix") == true)
				return bus.at("id").get<ObjectId>();
		FAIL("no main mix bus");
		return 0;
	}
}

TEST_CASE("a render from a point starts with fresh effects and skips its path's latency", "[integration]")
{
	// A track plays into the main mix directly and into an effect channel that delays, so the main mix's direct path
	// is delayed by the effect's latency. A render after playback must begin from an empty line, not the tail that
	// playback left in the live one, and skip the path's latency to start at the range's first frame.
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	const ObjectId effect =
		run(project.client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
	run(project.client, "channel.set",
		{{"channel", audio.channel},
			{"sends", Json::array({{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}})}});
	const ObjectId slot = run(project.client, "plugin.insert", {{"channel", effect}, {"plugin", "builtin:limiter"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(project.client, slot);
	// Play into the middle of the ramp, so the live line holds its samples.
	run(project.client, "audio.render", {{"frames", 4096}});

	const Json result = run(project.client, "mixdown.export",
		{{"folder", project.folder.path().u8string()}, {"name", "afterPlayback"}, {"start", 1000}, {"end", 3000},
			{"sampleFormat", "float32"}});
	const std::vector<float> rendered = samplesOf(result.at("files").at(0).at("path").get<std::string>());
	REQUIRE(rendered.size() == 4000);
	for (size_t frame = 0; frame < 2000; ++frame)
		for (size_t channel = 0; channel < 2; ++channel)
		{
			const float expected = 2.0f * (channel == 0 ? 1.0f : -0.5f) * static_cast<float>(frame + 1) / 8192.0f;
			CAPTURE(frame, channel, rendered[(frame * 2) + channel], expected);
			CHECK(std::abs(rendered[(frame * 2) + channel] - expected) < 1e-6f);
		}
}

TEST_CASE("render in place refuses what it can't render", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"name", ""}}),
		ContainsSubstring("parameters.name must be at least 1 character"));
	const auto empty = run(project.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"start", 0}}),
		ContainsSubstring("both"));
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"start", 10}, {"end", 10}}),
		ContainsSubstring("empty"));
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {empty}}}), ContainsSubstring("nothing"));

	// The complete signal paths go through the mute: a muted track would render silence. The render solos the track
	// alone, so another track's solo doesn't matter. Before the fader, mute and solo don't matter.
	const auto tracks = [&project] { return run(project.client, "project.get").at("tracks").size(); };
	run(project.client, "channel.set", {{"channel", audio.channel}, {"mute", true}});
	for (const char* processing : {"completeSignalPath", "completeSignalPathMasterFx"})
		CHECK_THAT(
			reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"processing", processing}}),
			ContainsSubstring("muted"));
	run(project.client, "track.renderInPlace", {{"tracks", {audio.track}}});
	run(project.client, "history.undo");
	run(project.client, "channel.set", {{"channel", audio.channel}, {"mute", false}});
	const Session::Track soloed = project.addTrack("Soloed");
	run(project.client, "channel.set", {{"channel", soloed.channel}, {"solo", true}});
	const Json complete = {{"tracks", {audio.track}}, {"processing", "completeSignalPath"}};
	const Json rendered = run(project.client, "track.renderInPlace", complete);
	CHECK(peakOf(samplesOf(mediaPath(project, rendered.at("media").at(0)))) > 0.01f);
	run(project.client, "history.undo");
	run(project.client, "channel.set", {{"channel", soloed.channel}, {"solo", false}});
	// A track whose output ends, through its groups, in no output bus has no complete signal path.
	const Json group = run(project.client, "track.add", {{"type", "group"}});
	run(project.client, "channel.set", {{"channel", group.at("channel").at("id")}, {"output", 0}});
	run(project.client, "channel.set", {{"channel", audio.channel}, {"output", group.at("channel").at("id")}});
	CHECK_THAT(reject(project.client, "track.renderInPlace", complete), ContainsSubstring("no output bus"));
	run(project.client, "history.undo");
	run(project.client, "history.undo");
	run(project.client, "history.undo");
	// A disabled track plays nothing, also in a range.
	run(project.client, "track.set", {{"track", audio.track}, {"enabled", false}});
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"start", 0}, {"end", 100}}),
		ContainsSubstring("disabled"));
	run(project.client, "track.set", {{"track", audio.track}, {"enabled", true}});
	CHECK(tracks() == 3);

	run(project.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"processing", "dry"}}),
		ContainsSubstring("frozen"));
	CHECK(tracks() == 3);
}

TEST_CASE("the complete signal path renders the groups and effect returns, + Master FX the main bus too (#760)",
	"[integration]")
{
	// Reference manual pp. 1472-1473, 1475-1476: the complete signal path holds the track's group and effect channels,
	// as the main bus hears them from the track alone; + Master FX also the main bus's settings, its
	// fader and pre gain here.
	Session project;
	const Session::Track mono = project.addTrack("Mono", 1);
	const Session::Track other = project.addTrack("Other");
	const auto channelOf = [](const Json& added) { return added.at("channel").at("id").get<ObjectId>(); };
	const ObjectId group = channelOf(run(project.client, "track.add", {{"type", "group"}}));
	project.insertGain(group, -6.0);
	const ObjectId effect = channelOf(run(project.client, "track.add", {{"type", "effect"}}));
	run(project.client, "channel.set", {{"channel", effect}, {"volume", -3.0}});
	run(project.client, "channel.set",
		{{"channel", mono.channel}, {"pan", -0.5}, {"output", group},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -2.0}}}}});
	run(project.client, "channel.set", {{"channel", other.channel}, {"output", group}});
	project.insertGain(other.channel, -1.0);
	ObjectId bus = 0;
	const Json busses = run(project.client, "project.get").at("busses");
	for (const Json& each : busses)
		if (each.at("mainMix") == true)
			bus = each.at("id").get<ObjectId>();
	REQUIRE(bus != 0);
	run(project.client, "bus.set", {{"bus", bus}, {"volume", -4.0}, {"pre", {{"gain", 3.0}}}});

	// What the main bus plays of Mono alone, after its fader and before it.
	run(project.client, "channel.set", {{"channel", other.channel}, {"mute", true}});
	run(project.client, "audio.render", {{"frames", 4096}}); // the mute glides there
	const std::vector<float> master = project.mainMix();
	run(project.client, "bus.set", {{"bus", bus}, {"volume", 0.0}, {"pre", {{"gain", 0.0}}}});
	const std::vector<float> unity = project.mainMix();
	run(project.client, "bus.set", {{"bus", bus}, {"volume", -4.0}, {"pre", {{"gain", 3.0}}}});
	run(project.client, "channel.set", {{"channel", other.channel}, {"mute", false}});
	REQUIRE(firstDifference(master, unity) >= 0);
	// The render solos Mono: Other, which the solo silences, is left out of it, and its plugin isn't made.
	const auto made = std::make_shared<std::atomic<int>>(0);
	project.engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{
			++*made;
			return processors::BuiltinFactory(channels).create(plugin, host);
		});

	for (const auto& [processing, expected] :
		{std::pair{"completeSignalPath", &unity}, std::pair{"completeSignalPathMasterFx", &master}})
	{
		INFO(processing);
		*made = 0;
		const Json result = run(project.client, "track.renderInPlace",
			{{"tracks", {mono.track}}, {"processing", processing}, {"start", 0}, {"end", 40000}});
		CHECK(firstDifference(samplesOf(mediaPath(project, result.at("media").at(0))), *expected) == -1);
		CHECK(made->load() == 1); // the group's
		// The new track plays into the main bus, past the group and the effect channel it holds already, without
		// settings of its own.
		const Json channels = run(project.client, "project.get").at("channels");
		for (const Json& channel : channels)
			if (channel.at("track") == result.at("tracks").at(0))
			{
				CHECK(channel.at("output") == bus);
				CHECK(channel.at("format") == "stereo");
				CHECK(channel.at("volume") == 0.0);
				CHECK(channel.at("pan") == 0.0);
				CHECK(channel.at("slots").empty());
				CHECK(std::none_of(channel.at("sends").begin(), channel.at("sends").end(),
					[](const Json& send) { return send.at("on").get<bool>(); }));
			}
		run(project.client, "history.undo");
	}
}

TEST_CASE(
	"a complete signal path render locks the groups, effect channels and busses on its path (#760)", "[integration]")
{
	Session session;
	const Session::Track source = session.addTrack("Source");
	const Session::Track other = session.addTrack("Other");
	const auto channelOf = [](const Json& added) { return added.at("channel").at("id").get<ObjectId>(); };
	const ObjectId group = channelOf(run(session.client, "track.add", {{"type", "group"}}));
	const ObjectId effect = channelOf(run(session.client, "track.add", {{"type", "effect"}}));
	run(session.client, "channel.set",
		{{"channel", source.channel}, {"output", group},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}}}}});
	const ObjectId bus = mainBus(session);
	Client remote(session.engine, "remote");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"processing", "completeSignalPath"}, {"tail", 0}},
		[&](uint64_t)
		{
			for (const ObjectId channel : {group, effect})
				CHECK_THAT(reject(remote, "channel.set", {{"channel", channel}, {"volume", -6}}),
					ContainsSubstring("being rendered"));
			CHECK_THAT(reject(remote, "bus.set", {{"bus", bus}, {"volume", -6}}), ContainsSubstring("being rendered"));
			run(remote, "channel.set", {{"channel", other.channel}, {"volume", -9}});
		});
	INFO(finished.dump());
	CHECK(finished.at("state") == "done");
}

TEST_CASE("the complete signal path and a freeze of a soloed instrument keep the notes MIDI sends play into it",
	"[integration]")
{
	// A MIDI track and an instrument track send notes into Synth: the complete signal path solos Synth alone, which
	// mustn't silence those notes, only the sending instrument's own audio.
	Session project;
	const Session::Track synth = project.addSynth();
	const Session::Track sender = project.addSynth();
	const Json midi = run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
	const ObjectId midiChannel = midi.at("channel").at("id").get<ObjectId>();
	const Json part =
		run(project.client, "midiPart.add", {{"track", midi.at("track").at("id")}, {"position", 0}, {"length", 48000}});
	run(project.client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 215040}, {"length", 430080}, {"pitch", 48}, {"velocity", 0.9}}}}});
	const auto sendTo = [&](ObjectId channel, int semitones)
	{
		run(project.client, "channel.set",
			{{"channel", channel},
				{"midiSends",
					{{"slots",
						{{{"effect", "transformer"}, {"parameters", {{"value", semitones}}},
							{"output", synth.channel}}}}}}});
	};
	sendTo(midiChannel, 0);
	run(project.client, "channel.set", {{"channel", midiChannel}, {"output", 0}});
	sendTo(sender.channel, 1);
	const ObjectId bus = mainBus(project);

	// The main mix without the sender's own audio, which the solo silences.
	run(project.client, "channel.set", {{"channel", sender.channel}, {"output", 0}});
	const std::vector<float> expected = project.mainMix();
	const auto enable = [&](bool enabled)
	{
		for (const Json& track : {midi.at("track").at("id"), Json(sender.track)})
			run(project.client, "track.set", {{"track", track}, {"enabled", enabled}});
	};
	enable(false);
	REQUIRE(firstDifference(project.mainMix(), expected) >= 0); // the senders play notes
	enable(true);
	run(project.client, "channel.set", {{"channel", sender.channel}, {"output", bus}});

	const Json result = run(project.client, "track.renderInPlace",
		{{"tracks", {synth.track}}, {"processing", "completeSignalPath"}, {"start", 0}, {"end", 40000}});
	CHECK(firstDifference(samplesOf(mediaPath(project, result.at("media").at(0))), expected) == -1);
	run(project.client, "history.undo");

	// A freeze of Synth while it is soloed holds the same notes as without the solo.
	const auto freeze = [&project, &synth]
	{
		const Json frozen = run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
		const std::vector<float> samples =
			samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
		run(project.client, "track.unfreeze", {{"tracks", {synth.track}}});
		return samples;
	};
	const std::vector<float> unsoloed = freeze();
	REQUIRE(peakOf(unsoloed) > 0.01f);
	run(project.client, "channel.set", {{"channel", synth.channel}, {"solo", true}});
	CHECK(firstDifference(freeze(), unsoloed) == -1);
}

TEST_CASE("freezes and renders before the fader keep the notes of MIDI tracks while another track is soloed (#2287)",
	"[integration]")
{
	// Synth plays notes of its own and those of a MIDI track, through the MIDI track's output or its MIDI send. Solo
	// makes the MIDI track quiet, whose parts the live snapshot leaves out; before the fader solo doesn't matter.
	Session project;
	const Session::Track synth = project.addSynth();
	const Json midi = run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
	const ObjectId midiChannel = midi.at("channel").at("id").get<ObjectId>();
	const Json part =
		run(project.client, "midiPart.add", {{"track", midi.at("track").at("id")}, {"position", 0}, {"length", 48000}});
	run(project.client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 215040}, {"length", 430080}, {"pitch", 48}, {"velocity", 0.9}}}}});
	if (GENERATE(false, true))
		run(project.client, "channel.set",
			{{"channel", midiChannel}, {"output", 0},
				{"midiSends",
					{{"slots",
						{{{"effect", "transformer"}, {"parameters", {{"value", 0}}}, {"output", synth.channel}}}}}}});
	else
		run(project.client, "channel.set", {{"channel", midiChannel}, {"output", synth.channel}});
	const Session::Track other = project.addTrack("Other");
	const std::string render = GENERATE("freeze", "channelSettings", "dry", "separateEvents");
	CAPTURE(render);
	const auto rendered = [&]
	{
		std::vector<std::vector<float>> files;
		if (render == "freeze")
		{
			const Json frozen = run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
			files.push_back(samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>()));
			run(project.client, "track.unfreeze", {{"tracks", {synth.track}}});
			return files;
		}
		Json parameters = {{"tracks", {synth.track}}, {"tail", 0}};
		if (render == "separateEvents")
			parameters["mode"] = render;
		else
			parameters["processing"] = render;
		const Json result = run(project.client, "track.renderInPlace", parameters);
		for (const Json& media : result.at("media"))
			files.push_back(samplesOf(mediaPath(project, media)));
		run(project.client, "history.undo");
		return files;
	};
	const std::vector<std::vector<float>> unsoloed = rendered();
	REQUIRE(!unsoloed.empty());
	run(project.client, "channel.set", {{"channel", other.channel}, {"solo", true}});
	const std::vector<std::vector<float>> soloed = rendered();
	REQUIRE(soloed.size() == unsoloed.size());
	for (size_t i = 0; i < soloed.size(); ++i)
	{
		CHECK(peakOf(unsoloed[i]) > 0.01f);
		CHECK(firstDifference(soloed[i], unsoloed[i]) == -1);
	}
}

TEST_CASE("freezes and renders keep the events outside the parts an audio part editor soloes (#146)", "[integration]")
{
	// Solo Editor leaves the events of other parts out of the live snapshot (Project::soloParts); renders don't follow
	// it.
	Session project;
	project.addTrack("Soloed");
	const Session::Track other = project.addTrack("Other");
	const Json events = run(project.client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 2);
	const ObjectId part =
		run(project.client, "event.toPart", {{"events", {events.at(0).at("id")}}}).at("events").at(0).get<ObjectId>();
	const std::string render = GENERATE("freeze", "channelSettings", "dry", "completeSignalPath", "separateEvents");
	CAPTURE(render);
	const auto rendered = [&]
	{
		std::vector<std::vector<float>> files;
		if (render == "freeze")
		{
			const Json frozen = run(project.client, "track.freeze", {{"tracks", {other.track}}, {"tail", 0}});
			files.push_back(samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>()));
			run(project.client, "track.unfreeze", {{"tracks", {other.track}}});
			return files;
		}
		Json parameters = {{"tracks", {other.track}}, {"tail", 0}};
		if (render == "separateEvents")
			parameters["mode"] = render;
		else
			parameters["processing"] = render;
		const Json result = run(project.client, "track.renderInPlace", parameters);
		for (const Json& media : result.at("media"))
			files.push_back(samplesOf(mediaPath(project, media)));
		run(project.client, "history.undo");
		return files;
	};
	const std::vector<std::vector<float>> before = rendered();
	REQUIRE(!before.empty());
	run(project.client, "editor.open", {{"editor", "window"}, {"parts", {part}}});
	run(project.client, "editor.set", {{"editor", "window"}, {"soloEditor", true}});
	run(project.client, "audio.render", {{"frames", 4096}});
	// The live snapshot plays only the soloed part's event, but the other track's events still render.
	const std::vector<std::vector<float>> during = rendered();
	REQUIRE(during.size() == before.size());
	for (size_t i = 0; i < during.size(); ++i)
	{
		CHECK(peakOf(before[i]) > 0.01f);
		CHECK(firstDifference(during[i], before[i]) == -1);
	}
}

TEST_CASE("freezes and renders in place don't follow a lane's solo (#3371)", "[integration]")
{
	Session project;
	const Session::Track takes = project.addTrack("Takes");
	const Json take = run(project.client, "project.get").at("audioEvents").at(0);
	run(project.client, "audioEvent.add",
		{{"track", takes.track}, {"clip", project.clip}, {"position", 1000}, {"offset", 700}, {"lane", 1}});
	const std::string render = GENERATE("freeze", "channelSettings", "dry", "completeSignalPath");
	CAPTURE(render);
	const auto rendered = [&]
	{
		if (render == "freeze")
		{
			const Json frozen = run(project.client, "track.freeze", {{"tracks", {takes.track}}, {"tail", 0}});
			std::vector<float> samples =
				samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
			run(project.client, "track.unfreeze", {{"tracks", {takes.track}}});
			return samples;
		}
		const Json result = run(
			project.client, "track.renderInPlace", {{"tracks", {takes.track}}, {"tail", 0}, {"processing", render}});
		std::vector<float> samples = samplesOf(mediaPath(project, result.at("media").at(0)));
		run(project.client, "history.undo");
		return samples;
	};
	const std::vector<float> before = rendered();
	CHECK(peakOf(before) > 0.01f);
	run(project.client, "track.set", {{"track", takes.track}, {"soloLanes", {0}}});
	CHECK(firstDifference(rendered(), before) == -1);
	// Without the take in front, what the solo plays is something else.
	run(project.client, "event.toFront", {{"events", {take.at("id")}}});
	CHECK(firstDifference(rendered(), before) != -1);
}

TEST_CASE("freezes and renders in place don't follow an editor's track loop (#719)", "[integration]")
{
	Session project;
	const Session::Track synth = project.addSynth();
	const std::string render = GENERATE("freeze", "channelSettings", "dry");
	CAPTURE(render);
	const auto rendered = [&]
	{
		if (render == "freeze")
		{
			const Json frozen = run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
			const std::vector<float> samples =
				samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
			run(project.client, "track.unfreeze", {{"tracks", {synth.track}}});
			return samples;
		}
		const Json result = run(
			project.client, "track.renderInPlace", {{"tracks", {synth.track}}, {"tail", 0}, {"processing", render}});
		const std::vector<float> samples = samplesOf(mediaPath(project, result.at("media").at(0)));
		run(project.client, "history.undo");
		return samples;
	};
	const std::vector<float> before = rendered();
	CHECK(peakOf(before) > 0.01f);
	const Json parts = run(project.client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 1);
	run(project.client, "editor.open", {{"editor", "window"}, {"parts", {parts.at(0).at("id")}}});
	run(project.client, "editor.set",
		{{"editor", "window"}, {"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", 1720320 / 4}});
	size_t playing = 0;
	for (const RenderChannel& channel : project.engine.renderSnapshots().acquire().channels)
		playing += channel.notes.size();
	CHECK(playing > 3); // the live snapshot does
	CHECK(firstDifference(rendered(), before) == -1);
}

TEST_CASE("Solo Editor plays a frozen track's file only while one of its parts is soloed", "[integration]")
{
	Session project;
	project.addTrack("Soloed");
	const Session::Track other = project.addTrack("Other");
	std::vector<ObjectId> parts;
	const Json before = run(project.client, "project.get");
	for (const Json& event : before.at("audioEvents"))
		parts.push_back(
			run(project.client, "event.toPart", {{"events", {event.at("id")}}}).at("events").at(0).get<ObjectId>());
	REQUIRE(parts.size() == 2);
	run(project.client, "track.freeze", {{"tracks", {other.track}}, {"tail", 0}});
	// The tracks whose events or freeze file play: the event that plays a freeze file has its track's id.
	const auto playing = [&project]
	{
		std::vector<ObjectId> events;
		for (const RenderChannel& channel : project.engine.renderSnapshots().acquire().channels)
			for (const RenderAudioEvent& event : channel.audioEvents)
				events.push_back(event.id);
		return events;
	};
	REQUIRE(playing().size() == 2);
	run(project.client, "editor.open", {{"editor", "window"}, {"parts", {parts.at(0)}}});
	run(project.client, "editor.set", {{"editor", "window"}, {"soloEditor", true}});
	CHECK(playing().size() == 1);
	CHECK(playing().front() != other.track);
	run(project.client, "editor.set", {{"editor", "window"}, {"parts", {parts.at(1)}}});
	CHECK(playing() == std::vector<ObjectId>{other.track});
}

TEST_CASE("an instrument track without parts freezes and renders the notes a MIDI send plays into it (#2287)",
	"[integration]")
{
	Session project;
	const Json synth = run(project.client, "track.add",
		{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}, {"name", "Synth"}});
	const ObjectId synthTrack = synth.at("track").at("id").get<ObjectId>();
	const Json midi = run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
	const Json part =
		run(project.client, "midiPart.add", {{"track", midi.at("track").at("id")}, {"position", 0}, {"length", 48000}});
	// A sixteenth from 3000 to 9000 samples.
	run(project.client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 215040}, {"length", 430080}, {"pitch", 48}, {"velocity", 0.9}}}}});
	run(project.client, "channel.set",
		{{"channel", midi.at("channel").at("id")}, {"output", 0},
			{"midiSends",
				{{"slots",
					{{{"effect", "transformer"}, {"parameters", {{"value", 0}}},
						{"output", synth.at("channel").at("id")}}}}}}});

	const Json frozen = run(project.client, "track.freeze", {{"tracks", {synthTrack}}, {"tail", 0}});
	const std::vector<float> freeze = samplesOf(frozen.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	CHECK(freeze.size() == 2 * 9000);
	CHECK(peakOf(freeze) > 0.01f);
	run(project.client, "track.unfreeze", {{"tracks", {synthTrack}}});

	const Json result = run(project.client, "track.renderInPlace",
		{{"tracks", {synthTrack}}, {"processing", "channelSettings"}, {"tail", 0}});
	const std::vector<float> render = samplesOf(mediaPath(project, result.at("media").at(0)));
	CHECK(render.size() == 2 * 6000);
	CHECK(peakOf(render) > 0.01f);
}

TEST_CASE("render in place takes its tail in bars and renders into a folder of its own (#760)", "[integration]")
{
	Session project;
	const Session::Track audio = project.addTrack("Ramp");
	// The ramp plays on past the range, so the tail is as long as it is asked to be.
	const auto rendered = [&project, &audio](Json parameters)
	{
		parameters["tracks"] = {audio.track};
		parameters["start"] = 2000;
		parameters["end"] = 3000;
		const Json result = run(project.client, "track.renderInPlace", parameters);
		const std::string path = mediaPath(project, result.at("media").at(0));
		run(project.client, "history.undo");
		return path;
	};
	// At 120 BPM, a bar of 4/4 is 2 s: 0.01 bars are 20 ms, 960 samples at 48 kHz.
	const fs::path renders = project.folder.path() / "Renders";
	REQUIRE(!fs::exists(renders));
	const std::string bars = rendered({{"tailBars", 0.01}, {"folder", renders.u8string()}});
	CHECK(fs::u8path(bars).parent_path() == renders);
	CHECK(samplesOf(bars).size() == 2 * (1000 + 960));
	CHECK(firstDifference(samplesOf(bars), samplesOf(rendered({{"tail", 0.02}}))) == -1);
	// A bar of 3/4 is 1.5 s.
	run(project.client, "signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	CHECK(samplesOf(rendered({{"tailBars", 0.01}})).size() == 2 * (1000 + 720));

	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"tail", 1}, {"tailBars", 1}}),
		ContainsSubstring("not both"));
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {audio.track}}, {"folder", "relative"}}),
		ContainsSubstring("absolute"));
}

TEST_CASE("render in place mixes tracks down to one audio file (#760)", "[integration]")
{
	Session project;
	const Session::Track one = project.addTrack("One");
	const Session::Track two = project.addTrack("Two", 1);
	run(project.client, "channel.set", {{"channel", two.channel}, {"volume", -6.0}, {"pan", -0.5}});
	run(project.client, "audioEvent.add", {{"track", two.track}, {"clip", project.clip}, {"position", 3000}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> live = project.mainMix();
	// Each track's complete signal path over the range of both, from 1000 to the end of Two's second event.
	const auto alone = [&project](ObjectId track)
	{
		const Json result = run(project.client, "track.renderInPlace",
			{{"tracks", {track}}, {"processing", "completeSignalPath"}, {"start", 1000}, {"end", 9000}});
		std::vector<float> samples = samplesOf(mediaPath(project, result.at("media").at(0)));
		run(project.client, "history.undo");
		return samples;
	};
	std::vector<float> sum = alone(one.track);
	const std::vector<float> second = alone(two.track);
	REQUIRE(sum.size() == second.size());
	for (size_t i = 0; i < sum.size(); ++i)
		sum[i] += second[i];
	const fs::path audio = project.media.path() / "Audio";
	REQUIRE(fs::exists(audio / "One.wav"));

	const Json result = run(project.client, "track.renderInPlace",
		{{"tracks", {one.track, two.track}}, {"processing", "completeSignalPath"}, {"mixdown", true},
			{"sourceTracks", "mute"}, {"name", "Both"}});
	REQUIRE(result.at("tracks").size() == 1);
	REQUIRE(result.at("events").size() == 1);
	CHECK(project.track(result.at("tracks").at(0).get<ObjectId>()).at("name") == "Both (Rendered)");
	const std::string path = mediaPath(project, result.at("media").at(0));
	CHECK(fs::u8path(path).filename() == "Both.wav");
	CHECK(firstDifference(samplesOf(path), sum) == -1);
	// The tracks' own renders are gone: only the renders above and the mixdown are left.
	const auto wavs = [&audio]
	{
		std::set<std::string> names;
		for (const auto& entry : fs::directory_iterator(audio))
			if (entry.path().extension() == ".wav")
				names.insert(entry.path().filename().u8string());
		return names;
	};
	CHECK(wavs() == std::set<std::string>{"Both.wav", "One.wav", "Two.wav"});
	const Json state = run(project.client, "project.get");
	for (const Json& event : state.at("audioEvents"))
		if (event.at("id") == result.at("events").at(0))
			CHECK(event.at("position") == 1000);
	run(project.client, "audio.render", {{"frames", 4096}}); // both mutes glide there
	CHECK(nullTest(project.mainMix(), live) < 1e-6f);
	run(project.client, "history.undo");
	CHECK(run(project.client, "project.get").at("tracks").size() == 2);

	// In an integer format, the sum is rounded to it; the name becomes a file name in the folder.
	const Json int24 = run(project.client, "track.renderInPlace",
		{{"tracks", {one.track, two.track}}, {"processing", "completeSignalPath"}, {"mixdown", true},
			{"sampleFormat", "int24"}, {"name", "AC/DC: live"}});
	CHECK(project.track(int24.at("tracks").at(0).get<ObjectId>()).at("name") == "AC/DC: live (Rendered)");
	const std::string rounded = mediaPath(project, int24.at("media").at(0));
	CHECK(fs::u8path(rounded) == audio / "AC_DC_ live.wav");
	CHECK(AudioFileReader::open(rounded)->info().sampleFormat == SampleFormat::Int24);
	const std::vector<float> samples = samplesOf(rounded);
	REQUIRE(samples.size() == sum.size());
	float error = 0.0f;
	for (size_t i = 0; i < sum.size(); ++i)
		error = std::max(error, std::abs(samples[i] - sum[i]));
	CHECK(error <= 1.0f / 8388608.0f); // half a step of 24 bits, and rounding of the float sum
	run(project.client, "history.undo");

	const Json both = {one.track, two.track};
	CHECK_THAT(reject(project.client, "track.renderInPlace",
				   {{"tracks", {one.track}}, {"processing", "completeSignalPath"}, {"mixdown", true}}),
		ContainsSubstring("several tracks"));
	CHECK_THAT(
		reject(project.client, "track.renderInPlace", {{"tracks", both}, {"processing", "dry"}, {"mixdown", true}}),
		ContainsSubstring("dry"));
	CHECK_THAT(
		reject(project.client, "track.renderInPlace",
			{{"tracks", both}, {"processing", "completeSignalPath"}, {"mixdown", true}, {"mode", "separateEvents"}}),
		ContainsSubstring("oneEvent"));
	const Json group = run(project.client, "track.add", {{"type", "group"}});
	run(project.client, "channel.set", {{"channel", two.channel}, {"output", group.at("channel").at("id")}});
	CHECK_THAT(reject(project.client, "track.renderInPlace",
				   {{"tracks", both}, {"processing", "completeSignalPath"}, {"mixdown", true}}),
		ContainsSubstring("one output"));
}

TEST_CASE(
	"a mixdown with Channel Settings renders the pans and leaves the new track centred at 0 dB (#760)", "[integration]")
{
	// Reference manual pp. 279-280: Mix down to One Audio File works with Channel Settings too, but one new track can't
	// take several panners: the pans go into the file, before the faders and the mutes, and the new track is centred.
	Session project;
	const Session::Track one = project.addTrack("One");
	const Session::Track two = project.addTrack("Two", 1);
	run(project.client, "channel.set", {{"channel", one.channel}, {"volume", -3.0}, {"mute", true}});
	run(project.client, "channel.set", {{"channel", two.channel}, {"volume", -6.0}, {"pan", -0.5}});
	// Two's pan automation plays in the file too.
	const ObjectId lane =
		run(project.client, "automationLane.add", {{"track", two.track}, {"target", {{"type", "pan"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(project.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 1000}, {"value", -1.0}}, {{"position", 3000}, {"value", 1.0}}}}});
	const Json effect = run(project.client, "track.add", {{"type", "effect"}});
	run(project.client, "channel.set",
		{{"channel", two.channel},
			{"sends", {{{"send", 1}, {"destination", effect.at("channel").at("id")}, {"on", true}}}}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json mixed = run(project.client, "track.renderInPlace",
		{{"tracks", {one.track, two.track}}, {"mixdown", true}, {"name", "Panned"}});
	REQUIRE(mixed.at("tracks").size() == 1);
	const std::vector<float> panned = samplesOf(mediaPath(project, mixed.at("media").at(0)));
	Json channel;
	const Json state = run(project.client, "project.get");
	for (const Json& each : state.at("channels"))
		if (each.at("track") == mixed.at("tracks").at(0))
			channel = each;
	REQUIRE(channel.is_object());
	CHECK(channel.at("format") == "stereo");
	CHECK(channel.at("volume") == 0.0);
	CHECK(channel.at("pan") == 0.0);
	CHECK(std::none_of(channel.at("sends").begin(), channel.at("sends").end(),
		[](const Json& send) { return send.at("on").get<bool>(); }));
	run(project.client, "history.undo");

	// The same as the complete signal paths with the faders at 0 dB, nothing muted and without the send, whose effect
	// channel the complete signal path holds.
	run(project.client, "channel.set", {{"channel", one.channel}, {"volume", 0.0}, {"mute", false}});
	run(project.client, "channel.set",
		{{"channel", two.channel}, {"volume", 0.0}, {"sends", {{{"send", 1}, {"on", false}}}}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const Json complete = run(project.client, "track.renderInPlace",
		{{"tracks", {one.track, two.track}}, {"processing", "completeSignalPath"}, {"mixdown", true}});
	CHECK(nullTest(panned, samplesOf(mediaPath(project, complete.at("media").at(0)))) < 1e-6f);

	// On a mono output a stereo track's balance keeps two channels, a mono track has one: they can't be summed. Their
	// complete signal paths can, which end in the main bus.
	const Session::Track mono = project.addTrack("Mono", 1);
	const Json group = run(project.client, "track.add", {{"type", "group"}, {"format", "mono"}});
	for (const ObjectId routed : {one.channel, mono.channel})
		run(project.client, "channel.set", {{"channel", routed}, {"output", group.at("channel").at("id")}});
	CHECK_THAT(reject(project.client, "track.renderInPlace", {{"tracks", {one.track, mono.track}}, {"mixdown", true}}),
		ContainsSubstring("one format"));
	CHECK(run(project.client, "track.renderInPlace",
			  {{"tracks", {one.track, mono.track}}, {"processing", "completeSignalPath"}, {"mixdown", true}})
			  .at("tracks")
			  .size() == 1);
}

TEST_CASE("a frozen instrument track's MIDI send to another instrument track stays out of the graph", "[integration]")
{
	Session project;
	const Session::Track synth = project.addSynth();
	const Session::Track other = project.addSynth();
	REQUIRE(run(project.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}}).at("tracks").size() == 1);
	run(project.client, "channel.set",
		{{"channel", synth.channel},
			{"midiSends",
				{{"slots",
					{{{"effect", "transformer"}, {"parameters", {{"value", 1}}}, {"output", other.channel}}}}}}});
	run(project.client, "midi.capture", {{"start", true}});
	run(project.client, "transport.locate", {{"position", 0}});
	run(project.client, "transport.play");
	run(project.client, "audio.render", {{"frames", 48000}});
	// The other track plays its own notes, none a semitone up from the frozen one's.
	const Json captured = run(project.client, "midi.capture").at("captured");
	INFO(captured.dump());
	CHECK(!captured.empty());
	for (const Json& message : captured)
		CHECK(message.at("bytes").at(1).get<int>() % 12 != 1);
	// The send keeps its output, which plays again once the track is unfrozen.
	run(project.client, "track.unfreeze", {{"tracks", {synth.track}}});
	run(project.client, "midi.capture", {{"start", true}});
	run(project.client, "transport.locate", {{"position", 0}});
	run(project.client, "audio.render", {{"frames", 48000}});
	const Json again = run(project.client, "midi.capture").at("captured");
	INFO(again.dump());
	CHECK(std::any_of(again.begin(), again.end(),
		[](const Json& message) { return message.at("bytes").at(1).get<int>() % 12 == 1; }));
}

TEST_CASE("background renders lock their tracks and let another client edit elsewhere", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const auto other = session.addTrack("Other");
	Client remote(session.engine, "remote");
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	const Json before = run(session.client, "history.get");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, command,
		{{"tracks", {source.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			CHECK_THAT(reject(remote, "channel.set", {{"channel", source.channel}, {"pre", {{"gain", -6}}}}),
				ContainsSubstring("being rendered"));
			CHECK_THAT(reject(remote, "track.endRender", {{"token", 1}}), ContainsSubstring("only a render job"));
			CHECK_THAT(reject(remote, "track.remove", {{"track", source.track}}), ContainsSubstring("being rendered"));
			run(remote, "channel.set", {{"channel", other.channel}, {"volume", -9}});
			// The fader is after both render points, so it remains editable too.
			run(remote, "channel.set", {{"channel", source.channel}, {"volume", -7}});
			CHECK(run(remote, "history.get").at("position") == before.at("position").get<int>() + 2);
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	CHECK(run(remote, "history.get").at("position") == before.at("position").get<int>() + 3);
	run(remote, "channel.set", {{"channel", source.channel}, {"volume", -3}});
}

TEST_CASE("background track renders name their completed undo step", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const bool freeze = GENERATE(true, false);
	run(session.client, freeze ? "track.freeze" : "track.renderInPlace", {{"tracks", {source.track}}, {"tail", 0}});
	CHECK(
		run(session.client, "history.get").at("steps").back().at("action") == (freeze ? "Freeze" : "Render in place"));
}

TEST_CASE("render locks allow version names and live input settings", "[integration]")
{
	Session session;
	const bool audio = GENERATE(false, true);
	const auto source = audio ? session.addTrack("Source") : session.addSynth();
	const Json input =
		run(session.client, "bus.add", {{"direction", "input"}, {"format", "stereo"}}).at("bus").at("id");
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, command,
		{{"tracks", {source.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			run(session.client, "trackVersion.set", {{"tracks", {source.track}}, {"name", "Renamed while rendering"}});
			run(session.client, "track.set", {{"track", source.track}, {"soloLanes", {0}}}); // the render ignores it
			if (audio)
			{
				run(session.client, "channel.set", {{"channel", source.channel}, {"input", input}});
			}
			else
			{
				run(session.client, "channel.set", {{"channel", source.channel}, {"midiInput", "none"}});
				run(session.client, "channel.set",
					{{"channel", source.channel}, {"inputTransformer", {{"mode", "track"}}}});
			}
			run(session.client, "history.undo");
			run(session.client, "history.redo");
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
}

TEST_CASE("undo and redo cannot change a rendering track's audio input", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const bool redo = GENERATE(false, true);
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	run(session.client, "channel.set", {{"channel", source.channel}, {"pre", {{"gain", -6}}}});
	if (redo)
		run(session.client, "history.undo");
	const Json before = run(session.client, "history.get");
	const Json project = run(session.client, "project.get");
	const Json finished =
		gnubase::test::whileHeld(session.engine, session.client, command, {{"tracks", {source.track}}, {"tail", 0}},
			[&](uint64_t)
			{
				CHECK_THAT(reject(session.client, redo ? "history.redo" : "history.undo", Json::object()),
					ContainsSubstring("being rendered"));
				CHECK(run(session.client, "history.get") == before);
				CHECK(run(session.client, "project.get") == project);
			});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
}

TEST_CASE("private renders instantiate only selected channels and their audio dependencies", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const auto unrelated = session.addTrack("Unrelated");
	const Json group = run(session.client, "track.add", {{"type", "group"}, {"name", "Group"}});
	const ObjectId groupChannel = group.at("channel").at("id").get<ObjectId>();
	run(session.client, "channel.set", {{"channel", source.channel}, {"output", groupChannel}});
	session.insertGain(source.channel, -6);
	run(session.client, "plugin.insert", {{"channel", unrelated.channel}, {"plugin", "builtin:gainPan"}});
	session.activate({unrelated.channel});
	const auto made = std::make_shared<std::atomic<int>>(0);
	session.engine.setRenderPluginFactory(
		[made](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{
			++*made;
			return processors::BuiltinFactory(channels).create(plugin, host);
		});
	const Json result = run(session.client, "mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "Group"}, {"channels", {groupChannel}}, {"start", 0},
			{"end", 7000}, {"sampleFormat", "float32"}});
	CHECK(made->load() == 1);
	CHECK(peakOf(samplesOf(result.at("files").at(0).at("path").get<std::string>())) > 0.1f);
}

TEST_CASE("a private render fails if a live active plugin cannot be instantiated", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	session.insertGain(source.channel, -6);
	session.engine.setRenderPluginFactory(
		[](const std::string&, uint32_t, gnubase::plugin::Host&) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return nullptr; });
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	const Json history = run(session.client, "history.get");
	CHECK_THAT(reject(session.client, command, {{"tracks", {source.track}}, {"tail", 0}}), ContainsSubstring("plugin"));
	CHECK(run(session.client, "history.get") == history);
	CHECK(run(session.client, "track.renderLocks").at("locks").empty());
}

TEST_CASE("a private render fails, and leaves no file, when a plugin fails during it (#2754)", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	session.insertGain(source.channel, -6);
	session.engine.setRenderPluginFactory([](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{ return std::make_unique<FailsAfter>(processors::BuiltinFactory(channels).create(plugin, host), 10); });
	const Json history = run(session.client, "history.get");
	const Json before = run(session.client, "project.get");
	const std::string command =
		GENERATE(std::string("mixdown.export"), std::string("track.freeze"), std::string("track.renderInPlace"));
	Json parameters = {{"tracks", {source.track}}, {"tail", 0}};
	if (command == "mixdown.export")
		parameters = {{"folder", session.folder.path().u8string()}, {"name", "failed"}, {"start", 0}, {"end", 7000}};
	// The error names the plugin and its channel, as when a plugin can't be made.
	const std::string error = reject(session.client, command, parameters);
	CHECK_THAT(error, ContainsSubstring("Gain and pan on Source"));
	CHECK_THAT(error, ContainsSubstring("failed during the render"));
	CHECK(session.leavesNoFile(command));
	CHECK(run(session.client, "history.get") == history);
	CHECK(run(session.client, "project.get") == before);
	CHECK(run(session.client, "track.renderLocks").at("locks").empty());
}

TEST_CASE("a private render doesn't fail for a bypassed plugin that fails during it (#2754)", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const ObjectId slot = session.insertGain(source.channel, -6);
	// A bypassed slot passes its input on, so the failed plugin leaves no gap in the file.
	run(session.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	session.engine.setRenderPluginFactory([](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{ return std::make_unique<FailsAfter>(processors::BuiltinFactory(channels).create(plugin, host), 10); });
	const Json result = run(session.client, "mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "bypassed"}, {"start", 0}, {"end", 7000},
			{"sampleFormat", "float32"}});
	CHECK(peakOf(samplesOf(result.at("files").at(0).at("path").get<std::string>())) > 0.1f);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE(
	"a private render fails, and leaves no file, when a plugin's host process crashes in it (#2754)", "[integration]")
{
	Session session;
	session.engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const auto source = session.addTrack("Source");
	const ObjectId slot =
		run(session.client, "plugin.insert", {{"channel", source.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	// Make the slot the test crash plugin, which runs in a plugin host process: save the project and load it back
	// with the slot's plugin changed.
	const std::string file = (session.media.path() / "project.dawproject").u8string();
	run(session.client, "project.save", {{"path", file}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:crash";
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(file, entries);
	run(session.client, "project.load", {{"path", file}});
	session.activate({source.channel});
	// The render knows the parameters that the plugin reported, which the document learns from the engine.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	bool listed = false;
	while (!listed && std::chrono::steady_clock::now() < deadline)
	{
		run(session.client, "audio.updatePlugins");
		const Json parameters = run(session.client, "parameter.list", {{"channel", source.channel}});
		for (const Json& parameter : parameters.at("parameters"))
			listed = listed || parameter.value("name", std::string()) == "Crash";
		if (!listed)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(listed);
	// Its Crash parameter goes On at sample 3000, which crashes the host process in the render's block there. The
	// live engine doesn't play, so the live plugin lives.
	constexpr uint32_t crash = 1;
	const ObjectId lane = run(session.client, "automationLane.add",
		{{"track", source.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", crash}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(session.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 3000}, {"value", 1.0}, {"shape", "step"}}}}});
	const Json history = run(session.client, "history.get");
	const Json before = run(session.client, "project.get");
	const std::string command =
		GENERATE(std::string("mixdown.export"), std::string("track.freeze"), std::string("track.renderInPlace"));
	INFO(command);
	Json parameters = {{"tracks", {source.track}}, {"tail", 0}};
	if (command == "mixdown.export")
		parameters = {{"folder", session.folder.path().u8string()}, {"name", "crashed"}, {"start", 0}, {"end", 7000}};
	const std::string error = reject(session.client, command, parameters);
	CHECK_THAT(error, ContainsSubstring("Gain and pan on Source"));
	CHECK_THAT(error, ContainsSubstring("failed during the render"));
	CHECK(session.leavesNoFile(command));
	CHECK(run(session.client, "history.get") == history);
	CHECK(run(session.client, "project.get") == before);
	CHECK(run(session.client, "track.renderLocks").at("locks").empty());
}
#endif

TEST_CASE("a private render waits for a live plugin that is still loading", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	session.engine.setRenderPluginFactory(
		[](const std::string&, uint32_t, gnubase::plugin::Host&) -> std::unique_ptr<gnubase::plugin::Plugin>
		{ return nullptr; });
	// The plugin job thread waits, so the live slot is still loading when the export starts (#725): the export
	// must still have its plugin, and fails without it.
	std::promise<void> release;
	std::future<void> blocked = session.engine.pluginHosts().run([go = release.get_future().share()] { go.wait(); });
	run(session.client, "plugin.insert", {{"channel", source.channel}, {"plugin", "builtin:gainPan"}});
	const Result started = session.client.call("mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "loading"}, {"start", 0}, {"end", 7000}});
	CHECK(
		run(session.client, "plugin.list", {{"channel", source.channel}}).at("slots").at(0).at("status") == "loading");
	release.set_value();
	blocked.get();
	REQUIRE(started.ok());
	const Json finished = waitForJob(session.client, started.value.at("job").at("id").get<uint64_t>());
	CHECK(finished.at("state") == "failed");
	// The error, which File > Export > Quick Audio Export shows, names the plugin and its channel.
	CHECK_THAT(finished.value("error", std::string()), ContainsSubstring("Gain and pan on Source"));
}

TEST_CASE("a private render's plugins are activated and process offline", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	session.insertGain(source.channel, -6);
	const auto modes = std::make_shared<Modes>();
	session.engine.setRenderPluginFactory(
		[modes](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{ return std::make_unique<ModeRecorder>(processors::BuiltinFactory(channels).create(plugin, host), modes); });
	run(session.client, "mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "offline"}, {"start", 0}, {"end", 7000}});
	// The job has ended, and its plugin with it (#725).
	CHECK(modes->activated == std::vector<gnubase::plugin::ProcessMode>{gnubase::plugin::ProcessMode::Offline});
	CHECK(modes->offlineBlocks.load() > 0);
	CHECK(modes->realtimeBlocks.load() == 0);
}

TEST_CASE("cancelling a background track render unlocks without an undo step or files", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	const Json before = run(session.client, "project.get");
	const Json history = run(session.client, "history.get");
	const Json finished =
		gnubase::test::whileHeld(session.engine, session.client, command, {{"tracks", {source.track}}, {"tail", 0}},
			[&](uint64_t job) { run(session.client, "job.cancel", {{"job", job}}); });
	CHECK(finished.at("state") == "cancelled");
	CHECK(run(session.client, "project.get") == before);
	CHECK(run(session.client, "history.get") == history);
	run(session.client, "track.remove", {{"track", source.track}});
}

TEST_CASE("a background mixdown keeps its starting audio while clients edit the project", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const auto expected = session.mainMix();
	Client remote(session.engine, "remote");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "snapshot"}, {"start", 0}, {"end", 40000},
			{"sampleFormat", "float32"}},
		[&](uint64_t)
		{
			run(remote, "channel.set", {{"channel", source.channel}, {"volume", -12}});
			run(remote, "track.remove", {{"track", source.track}});
			CHECK(run(remote, "track.renderLocks").at("locks").empty());
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	CHECK(firstDifference(samplesOf(finished.at("result").at("files").at(0).at("path").get<std::string>()), expected) ==
		-1);
}

TEST_CASE("a render range locks intersecting audio and transactions but allows events outside it", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const auto outside =
		run(session.client, "audioEvent.add", {{"track", source.track}, {"clip", session.clip}, {"position", 10000}})
			.at("event")
			.at("id");
	const Json project = run(session.client, "project.get");
	const auto inside = project.at("audioEvents").at(0).at("id");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"start", 1000}, {"end", 7000}},
		[&](uint64_t)
		{
			CHECK_THAT(reject(session.client, "audioEvent.set", {{"event", inside}, {"volume", -3}}),
				ContainsSubstring("being rendered"));
			run(session.client, "audioEvent.set", {{"event", outside}, {"volume", -3}});
			CHECK_THAT(
				reject(session.client, "history.transaction",
					{{"description", "Change locked audio"},
						{"commands",
							{{{"command", "audioEvent.set"}, {"parameters", {{"event", inside}, {"mute", true}}}}}}}),
				ContainsSubstring("being rendered"));
			run(session.client, "history.undo"); // the unrelated event's edit
			CHECK_THAT(reject(session.client, "track.move", {{"track", source.track}, {"parent", 0}, {"index", 0}}),
				ContainsSubstring("being rendered"));
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("tracks").size() == 1);
}

TEST_CASE("a held render refuses changes of the project settings every render hears", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	// Only the project-wide part of the lock check catches these (#1850).
	const Json setting =
		GENERATE(Json{{"rootKey", "D"}}, Json{{"panLaw", "-6dB"}}, Json{{"tempo", 90}}, Json{{"sampleRate", 44100}});
	const Json before = run(session.client, "project.get");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			INFO(setting.dump());
			CHECK_THAT(reject(session.client, "project.set", setting), ContainsSubstring("being rendered"));
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	const Json after = run(session.client, "project.get");
	for (const char* key : {"rootKey", "panLaw", "tempo", "sampleRate"})
		CHECK(after.value(key, Json()) == before.value(key, Json()));
}

TEST_CASE("a failed background render removes files and unlocks its tracks", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const Json before = run(session.client, "history.get");
	const auto progress = std::make_shared<int>(0);
	session.engine.setJobProgressHook(
		[progress](uint64_t, const std::string&)
		{
			if (++*progress == 3)
				throw std::runtime_error("render failed");
		});
	const auto started = session.client.call("track.freeze", {{"tracks", {source.track}}, {"tail", 0}});
	REQUIRE(started.ok());
	const Json finished = waitForJob(session.client, started.value.at("job").at("id").get<uint64_t>());
	CHECK(finished.at("state") == "failed");
	CHECK(finished.at("error") == "render failed");
	CHECK(run(session.client, "track.renderLocks").at("locks").empty());
	CHECK(run(session.client, "history.get") == before);
	CHECK(fs::directory_iterator(session.media.path() / "Freeze") == fs::directory_iterator());
	run(session.client, "track.remove", {{"track", source.track}});
}

TEST_CASE("a background instrument render locks the MIDI tracks feeding it", "[integration]")
{
	Session session;
	const auto synth = session.addSynth();
	const Json midi =
		run(session.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}, {"output", synth.channel}});
	const auto track = midi.at("track").at("id");
	const auto channel = midi.at("channel").at("id");
	const Json unrelated = run(session.client, "track.add", {{"type", "midi"}, {"output", 0}}).at("channel").at("id");
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.freeze",
		{{"tracks", {synth.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			// Newly routed inputs and newly inserted slots have no id in the render's starting input.
			CHECK_THAT(reject(session.client, "channel.set", {{"channel", unrelated}, {"output", synth.channel}}),
				ContainsSubstring("being rendered"));
			CHECK_THAT(
				reject(session.client, "plugin.insert", {{"channel", synth.channel}, {"plugin", "builtin:gainPan"}}),
				ContainsSubstring("being rendered"));
			CHECK_THAT(reject(session.client, "track.remove", {{"track", track}}), ContainsSubstring("being rendered"));
			CHECK_THAT(reject(session.client, "channel.set", {{"channel", channel}, {"output", 0}}),
				ContainsSubstring("being rendered"));
			// No render reads solo: soloing the MIDI track changes nothing in the freeze.
			run(session.client, "channel.set", {{"channel", channel}, {"solo", true}});
			const Json locks = run(session.client, "track.renderLocks").at("locks").at(0).at("tracks");
			CHECK(std::find(locks.begin(), locks.end(), track) != locks.end());
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	run(session.client, "track.remove", {{"track", track}});
}

TEST_CASE("undo cannot move a rendering track but can undo a move elsewhere", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	const auto other = session.addTrack("Other");
	run(session.client, "track.move", {{"track", source.track}, {"parent", 0}, {"index", 1}});
	const Json finished = gnubase::test::whileHeld(session.engine, session.client, "track.freeze",
		{{"tracks", {source.track}}, {"tail", 0}},
		[&](uint64_t)
		{
			CHECK_THAT(reject(session.client, "history.undo", Json::object()), ContainsSubstring("being rendered"));
			run(session.client, "track.move", {{"track", other.track}, {"parent", 0}, {"index", 1}});
			run(session.client, "history.undo");
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
}

TEST_CASE("engine shutdown releases running track renders before the sample loader", "[integration]")
{
	const std::string command = GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"));
	const gnubase::test::TempDir folder;
	const fs::path path = folder.path() / "sample.wav";
	gnubase::test::writeWav(path, {std::vector<float>(12000, 0.25f), 2, 48000});
	std::promise<void> rendering;
	const auto atProgress = rendering.get_future();
	std::atomic<bool> stopped{false};
	auto engine = std::make_unique<Engine>();
	Engine* renderingEngine = engine.get();
	{
		Client client(*engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"captureSeconds", 0}});
		run(client, "project.save", {{"path", (folder.path() / "project.dawproject").u8string()}});
		const Json media = run(client, "media.add", {{"path", path.u8string()}}).at("media");
		const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id");
		const Json sampler = run(client, "sampler.create").at("track").at("id");
		run(client, "sampler.load", {{"track", sampler}, {"clip", clip}});
		const Json part = run(
			client, "midiPart.add", {{"track", sampler}, {"position", 0}, {"length", gnubase::time::g_ticksPerQuarter}})
							  .at("part")
							  .at("id");
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", gnubase::time::g_ticksPerQuarter}, {"pitch", 60},
						{"velocity", 0.8}}}}});
		const Json audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id");
		run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}});

		engine->setJobProgressHook(
			[&, renderingEngine](uint64_t, const std::string&)
			{
				rendering.set_value();
				// Keep the render past its first block until shutdown refuses command posting. Its cleanup then
				// cannot remove the TrackRender from the project, including the second, unstarted work function.
				for (;;)
				{
					const auto reply = std::make_shared<std::promise<Result>>();
					auto result = reply->get_future();
					renderingEngine->post("engine.version", Json::object(),
						[reply](Result value) { reply->set_value(std::move(value)); });
					if (!result.get().ok())
					{
						stopped = true;
						throw JobCancelled();
					}
				}
			});
		const Result started = client.call(command, {{"tracks", {sampler, audio}}, {"tail", 0}});
		REQUIRE(started.ok());
		REQUIRE(atProgress.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
	}
	engine.reset();
	CHECK(stopped.load());
	const fs::path output = folder.path() / (command == "track.freeze" ? "Freeze" : "Audio");
	CHECK(fs::directory_iterator(output) == fs::directory_iterator());
}

TEST_CASE("complete signal path rendering follows child destinations and protects their parents", "[integration]")
{
	const bool master = GENERATE(false, true);
	Session project;
	const Session::Track source = project.addTrack("Source");
	const Json group = run(project.client, "track.add", {{"type", "group"}, {"format", "5.1"}}).at("channel").at("id");
	const Json effect =
		run(project.client, "track.add", {{"type", "effect"}, {"format", "5.1"}}).at("channel").at("id");
	const Json rear =
		run(project.client, "bus.add", {{"parent", group}, {"parentChannels", {4, 5}}}).at("bus").at("id");
	const Json front = run(project.client, "bus.add", {{"parent", effect}}).at("bus").at("id");
	run(project.client, "channel.set", {{"channel", group}, {"volume", -6.0}});
	run(project.client, "channel.set", {{"channel", effect}, {"volume", -9.0}});
	run(project.client, "channel.set",
		{{"channel", source.channel}, {"output", rear},
			{"sends", {{{"send", 1}, {"destination", front}, {"on", true}}}}});
	run(project.client, "bus.set", {{"bus", rear}, {"volume", -2.0}});
	run(project.client, "bus.set", {{"bus", mainBus(project)}, {"volume", master ? -3.0 : 0.0}});
	run(project.client, "audio.render", {{"frames", 4096}});
	const std::vector<float> expected = project.mainMix();
	run(project.client, "bus.set", {{"bus", mainBus(project)}, {"volume", -3.0}});
	Client remote(project.engine, "remote");
	const Json finished = gnubase::test::whileHeld(project.engine, project.client, "track.renderInPlace",
		{{"tracks", {source.track}}, {"processing", master ? "completeSignalPathMasterFx" : "completeSignalPath"},
			{"start", 0}, {"end", 40000}},
		[&](uint64_t)
		{
			for (const Json& channel : {group, effect})
				CHECK_THAT(reject(remote, "channel.set", {{"channel", channel}, {"volume", -12.0}}),
					ContainsSubstring("being rendered"));
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	const Json& result = finished.at("result");
	CHECK(firstDifference(samplesOf(mediaPath(project, result.at("media").at(0))), expected) == -1);
	const Json channels = run(project.client, "project.get").at("channels");
	for (const Json& channel : channels)
		if (channel.at("track") == result.at("tracks").at(0))
			CHECK(channel.at("output") == mainBus(project));
}

TEST_CASE("a button-muted MIDI track's notes count for the project's end, a quick export's start and a render's span",
	"[integration]")
{
	Session project;
	const Json instrument = run(project.client, "track.add",
		{{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "noteProbe"}, {"name", "Synth"}});
	const ObjectId synth = instrument.at("track").at("id").get<ObjectId>();
	const ObjectId synthChannel = instrument.at("channel").at("id").get<ObjectId>();
	const ObjectId ownPart =
		run(project.client, "midiPart.add", {{"track", synth}, {"position", 20000}, {"length", 10000}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(project.client, "note.add",
		{{"part", ownPart}, {"notes", {{{"position", 0}, {"length", ticks(500)}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const Json midi = run(project.client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}});
	const ObjectId midiTrack = midi.at("track").at("id").get<ObjectId>();
	run(project.client, "channel.set",
		{{"channel", midi.at("channel").at("id")}, {"output", synthChannel}, {"mute", true}});
	const ObjectId midiPart =
		run(project.client, "midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", 30000}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	run(project.client, "note.add",
		{{"part", midiPart},
			{"notes",
				{{{"position", 0}, {"length", ticks(500)}, {"pitch", 67}, {"velocity", 0.8}},
					{{"position", ticks(22000)}, {"length", ticks(3000)}, {"pitch", 69}, {"velocity", 0.8}}}}});
	// The project spans the muted track's notes, and a quick export spans from the first note to the project's end.
	CHECK(run(project.client, "transport.locate", {{"target", "projectEnd"}}).at("position") == 25000);
	const fs::path path = project.folder.path() / "quick.wav";
	const Json quick = run(project.client, "mixdown.quickExport", {{"path", path.u8string()}});
	const Json quickJob = waitForJob(project.client, quick.at("job").at("id").get<uint64_t>());
	REQUIRE(quickJob.at("state") == "done");
	CHECK(quickJob.at("result").at("frames") == 25000);
	// Render in place and freeze span the muted routed track's notes around the instrument track's own.
	const Json rendered = run(project.client, "track.renderInPlace", {{"tracks", {synth}}});
	CHECK(AudioFileReader::open(mediaPath(project, rendered.at("media").at(0)))->info().frames == 25000);
	run(project.client, "history.undo");
	const Json frozen = run(project.client, "track.freeze", {{"tracks", {synth}}, {"tail", 0}});
	CHECK(frozen.at("tracks").at(0).at("frozen").at("length") == 25000);
}

TEST_CASE("freeze refusals include standalone returns among the supported track types", "[unit]")
{
	Session session;
	const std::string command = GENERATE("track.freeze", "track.unfreeze");
	const Json midi = run(session.client, "track.add", {{"type", "midi"}});
	CHECK_THAT(reject(session.client, command, {{"tracks", {midi.at("track").at("id")}}}),
		ContainsSubstring("standalone rack returns"));
}

TEST_CASE("a real-time mixdown's plugins are activated and process in real-time mode", "[integration]")
{
	Session session;
	const auto source = session.addTrack("Source");
	session.insertGain(source.channel, -6);
	const auto modes = std::make_shared<Modes>();
	session.engine.setRenderPluginFactory(
		[modes](const std::string& plugin, uint32_t channels, gnubase::plugin::Host& host)
		{ return std::make_unique<ModeRecorder>(processors::BuiltinFactory(channels).create(plugin, host), modes); });
	run(session.client, "mixdown.export",
		{{"folder", session.folder.path().u8string()}, {"name", "realtime"}, {"start", 0}, {"end", 7000},
			{"realTime", true}});
	CHECK(modes->activated == std::vector<gnubase::plugin::ProcessMode>{gnubase::plugin::ProcessMode::Realtime});
	CHECK(modes->offlineBlocks.load() == 0);
	CHECK(modes->realtimeBlocks.load() > 0);
}

TEST_CASE("render in place of a range leaves the tails of earlier events on the source track (#2860)", "[integration]")
{
	// The source track still plays those events, so their tails would be heard twice; a mixdown of the range has them.
	Session project;
	const auto source = project.addTrack("Mono", 1);
	const Json slot = run(project.client, "plugin.insert", {{"channel", source.channel}, {"plugin", "builtin:delay"}})
						  .at("slot")
						  .at("id");
	gnubase::test::waitForPlugin(project.client, slot);
	const Json range = {{"start", 24500}, {"end", 25500}};
	const auto peak = [](const std::vector<float>& samples)
	{
		return *std::max_element(
			samples.begin(), samples.end(), [](float a, float b) { return std::abs(a) < std::abs(b); });
	};
	Json parameters = range;
	parameters.update({{"folder", project.folder.path().u8string()}, {"name", "mix"}, {"channels", {source.channel}}});
	const Json mixed = run(project.client, "mixdown.export", parameters);
	CHECK(std::abs(peak(samplesOf(mixed.at("files").at(0).at("path").get<std::string>()))) > 0.001F);
	parameters = range;
	parameters["tracks"] = {source.track};
	const Json media = run(project.client, "track.renderInPlace", parameters).at("media").at(0);
	const Json state = run(project.client, "project.get");
	const auto file = std::find_if(state.at("media").begin(), state.at("media").end(),
		[&media](const Json& candidate) { return candidate.at("id") == media; });
	REQUIRE(file != state.at("media").end());
	CHECK(peak(samplesOf(file->at("path").get<std::string>())) == 0.0F);
}
