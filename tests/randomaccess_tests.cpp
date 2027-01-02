// SPDX-License-Identifier: GPL-3.0-or-later
// Plugins with random access to audio, ARA 2 (#185, docs/features/extensions.md): the ARA test plugin
// (tests/plugins/common/ara.cpp) through the CLAP and VST3 adapters, in the test process and in a plugin host process.
// Its ARA library checks every call of the host and reports a wrong one to it, which logs it.
#include "engine/plugins/hostmanager.h"
#include "platform/log.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "plugin/sourceedits.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/formats.h"
#include "pluginhost/vst3/vst3format.h"
#include "testutils/araplugin.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;

namespace
{
	constexpr size_t g_frames = 1000;
	constexpr uint32_t g_block = 256;

	class DirtyHost final : public plugin::Host, public plugin::HostState, public plugin::HostPlayback
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostState, plugin::HostPlayback>(this, id);
		}
		void markStateDirty() override { ++dirty; }
		void playbackRequest(const plugin::PlaybackRequest& request) override
		{
			const std::scoped_lock lock(playbackMutex);
			playbacks.push_back(request);
		}
		std::vector<plugin::PlaybackRequest> takePlaybacks()
		{
			const std::scoped_lock lock(playbackMutex);
			return std::exchange(playbacks, {});
		}

		int dirty = 0;
		std::mutex playbackMutex;
		std::vector<plugin::PlaybackRequest> playbacks;
	};

	std::string pluginFile(const std::string& format)
	{
		return (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / format / ("gnubase-test-ara." + format)).u8string();
	}

	// A stereo ramp, so that a sample says which frame it is.
	plugin::AudioSource writeSource(const std::filesystem::path& file)
	{
		test::Audio audio;
		audio.channels = 2;
		for (size_t i = 0; i < g_frames; ++i)
		{
			audio.samples.push_back(static_cast<float>(i) / 1024.0f);
			audio.samples.push_back(static_cast<float>(i) / -2048.0f);
		}
		test::writeWav(file, audio);
		return {"source", "Ramp", file.u8string(), 48000.0, 2, g_frames};
	}

	void setGain(plugin::Plugin& plugin, double gain)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		plugin::ParamInfo info;
		REQUIRE(params->paramInfo(0, info));
		plugin::EventList in(16);
		plugin::EventList out(16);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = info.id;
		event.value = info.maximum * gain / 2.0; // VST3 has it from 0 to 1, CLAP from 0 to 2
		REQUIRE(in.push(event));
		params->flushParams(in, out);
	}

	std::vector<uint8_t> stateOf(plugin::Plugin& plugin)
	{
		std::vector<uint8_t> data;
		REQUIRE(plugin::extension<plugin::State>(plugin)->saveState(data, plugin::StateContext::Project));
		return data;
	}

	void setPlainParam(plugin::Plugin& plugin, uint32_t index, double value, double maximum)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		plugin::ParamInfo info;
		REQUIRE(params->paramInfo(index, info));
		plugin::EventList in(16);
		plugin::EventList out(16);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = info.id;
		event.value = info.maximum * value / maximum;
		REQUIRE(in.push(event));
		params->flushParams(in, out);
	}

	plugin::MusicalContent musicalContent()
	{
		plugin::MusicalContent content;
		content.tempo = {{0.0, 0.0}, {2.0, 4.0}};
		content.bars = {{4, 4, 0.0}, {3, 4, 8.0}};
		plugin::MusicalKeySignature key;
		key.root = 2;
		key.quarters = 0.0;
		for (const int interval : {0, 2, 4, 5, 7, 9, 11})
			key.intervals[static_cast<size_t>(interval)] = 0xFF;
		content.keys.push_back(key);
		plugin::MusicalChord first;
		first.root = 0;
		first.bass = 0;
		first.name = "Cmaj7";
		first.quarters = 0.0;
		for (const int interval : {0, 4, 7, 11})
			first.intervals[static_cast<size_t>(interval)] = 0xFF;
		content.chords.push_back(first);
		plugin::MusicalChord second;
		second.root = 1;
		second.bass = 5;
		second.name = "G/B";
		second.quarters = 4.0;
		for (const int interval : {0, 4, 7})
			second.intervals[static_cast<size_t>(interval)] = 0xFF;
		content.chords.push_back(second);
		content.concertPitch = 442.0f;
		content.startSeconds = 1.25;
		return content;
	}

	void checkMusicalContent(const plugin::MusicalContent& content, const test::AraObserved& observed)
	{
		CHECK(observed.tempoCount == content.tempo.size());
		CHECK(observed.tempoFirstSeconds == content.tempo.front().seconds - content.startSeconds);
		CHECK(observed.tempoFirstQuarters == content.tempo.front().quarters);
		CHECK(observed.tempoLastSeconds == content.tempo.back().seconds - content.startSeconds);
		CHECK(observed.tempoLastQuarters == content.tempo.back().quarters);
		CHECK(observed.barCount == content.bars.size());
		CHECK(observed.barFirstNumerator == content.bars.front().numerator);
		CHECK(observed.barFirstDenominator == content.bars.front().denominator);
		CHECK(observed.barLastNumerator == content.bars.back().numerator);
		CHECK(observed.barLastDenominator == content.bars.back().denominator);
		CHECK(observed.barLastQuarters == content.bars.back().quarters);
		CHECK(observed.keyCount == content.keys.size());
		CHECK(observed.keyFirstRoot == content.keys.front().root);
		CHECK(observed.keyFirstIntervals == content.keys.front().intervals);
		CHECK(observed.chordCount == content.chords.size());
		CHECK(observed.chordFirstName == content.chords.front().name);
		CHECK(observed.chordFirstRoot == content.chords.front().root);
		CHECK(observed.chordFirstBass == content.chords.front().bass);
		CHECK(observed.chordFirstIntervals == content.chords.front().intervals);
		CHECK(observed.chordLastRoot == content.chords.back().root);
		CHECK(observed.chordLastBass == content.chords.back().bass);
		CHECK(observed.chordLastName == content.chords.back().name);
		CHECK(observed.chordLastQuarters == content.chords.back().quarters);
		CHECK(observed.concertPitch == content.concertPitch);
	}

	// Plays the project from its start, with a block's worth beyond the audio's end, and checks that it is the source
	// at that gain.
	void checkPlays(plugin::Plugin& plugin, const plugin::AudioSource& source, float gain)
	{
		const test::Audio expected = test::readWav(std::filesystem::u8path(source.path));
		REQUIRE(plugin.setProcessMode(plugin::ProcessMode::Offline));
		REQUIRE(plugin.activate(source.sampleRate, 1, g_block));
		REQUIRE(plugin.startProcessing());
		std::array<std::vector<float>, 2> silence;
		std::array<std::vector<float>, 2> output;
		silence.fill(std::vector<float>(g_block));
		output.fill(std::vector<float>(g_block));
		std::array<float*, 2> inputs = {silence[0].data(), silence[1].data()};
		std::array<float*, 2> outputs = {output[0].data(), output[1].data()};
		size_t wrong = 0;
		for (size_t at = 0; at < g_frames + g_block; at += g_block)
		{
			const plugin::AudioBuffer input{inputs.data(), 2, 3};
			plugin::AudioBuffer played{outputs.data(), 2, 0};
			const plugin::EventList none(1);
			plugin::EventList out(16);
			plugin::TransportSegment segment;
			segment.transport.flags = plugin::Transport::Playing;
			segment.transport.position = static_cast<int64_t>(at);
			const plugin::Process process{g_block, static_cast<int64_t>(at), plugin::ProcessMode::Offline, &input, 1,
				&played, 1, none, out, &segment, 1};
			REQUIRE(plugin.process(process) != plugin::ProcessStatus::Error);
			for (size_t c = 0; c < 2; ++c)
				for (size_t i = 0; i < g_block; ++i)
					wrong += output[c][i] != (at + i < g_frames ? expected.samples[((at + i) * 2) + c] * gain : 0.0f)
						? 1
						: 0;
		}
		CHECK(wrong == 0);
		plugin.stopProcessing();
		plugin.deactivate();
	}
}

TEST_CASE("an ARA plugin edits, saves, restores and plays an audio file through its format's adapter", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::filesystem::path log = dir.path() / "host.log";
	{
		const logging::Session session(log);
		const std::unique_ptr<pluginhost::Format> format =
			formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
		const std::unique_ptr<plugin::Factory> factory = format->load(pluginFile(formatName));
		REQUIRE(factory->count() == 1);
		const plugin::Descriptor& descriptor = factory->descriptor(0);
		CHECK(std::count(descriptor.features.begin(), descriptor.features.end(), plugin::g_randomAccessFeature) == 1);

		DirtyHost host;
		const auto make = [&]
		{
			std::unique_ptr<plugin::Plugin> made = factory->create(descriptor.id, host);
			REQUIRE(made != nullptr);
			REQUIRE(made->init());
			return made;
		};
		const std::unique_ptr<plugin::Plugin> plugin = make();
		auto* access = plugin::extension<plugin::RandomAccess>(*plugin);
		REQUIRE(access != nullptr);
		REQUIRE(access->openAudioSources({source}, false));
		CHECK(!access->openAudioSources({source}, false)); // only once
		plugin->onMainThread();
		host.dirty = 0;
		checkPlays(*plugin, source, 1.0f);

		setGain(*plugin, 0.5);
		CHECK(host.dirty == 0); // an ARA plugin reports its edits when the host asks
		plugin->onMainThread();
		CHECK(host.dirty == 1);
		checkPlays(*plugin, source, 0.5f);

		const std::vector<uint8_t> edits = stateOf(*plugin);
		const std::unique_ptr<plugin::Plugin> other = make();
		REQUIRE(plugin::extension<plugin::RandomAccess>(*other)->openAudioSources({source}, false));
		auto* state = plugin::extension<plugin::State>(*other);
		host.dirty = 0;
		REQUIRE(state->loadState(edits.data(), edits.size(), plugin::StateContext::Project));
		other->onMainThread();
		CHECK(host.dirty == 0); // loading edits is no edit
		CHECK(stateOf(*other) == edits);
		checkPlays(*other, source, 0.5f);

		// Not the plugin's archive.
		const std::vector<uint8_t> foreign = {'x', 0, 1, 2};
		CHECK(!state->loadState(foreign.data(), foreign.size(), plugin::StateContext::Project));
		CHECK(!state->loadState(foreign.data(), 1, plugin::StateContext::Project));

		// Audio that isn't there, or isn't what the engine says.
		plugin::AudioSource wrong = source;
		wrong.frames += 1;
		CHECK(!plugin::extension<plugin::RandomAccess>(*make())->openAudioSources({wrong}, false));
		wrong = source;
		wrong.path += ".missing";
		CHECK(!plugin::extension<plugin::RandomAccess>(*make())->openAudioSources({wrong}, false));
	}
	CHECK_THAT(test::readText(log), !Catch::Matchers::ContainsSubstring("refuses a call"));
}

TEST_CASE("an ARA plugin reads musical content through its format's adapter and reports updates", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::unique_ptr<pluginhost::Format> format =
		formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
	const std::unique_ptr<plugin::Factory> factory = format->load(pluginFile(formatName));
	DirtyHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* access = plugin::extension<plugin::RandomAccess>(*plugin);
	REQUIRE(access != nullptr);
	REQUIRE(access->openAudioSources({source}, false));
	const plugin::MusicalContent content = musicalContent();
	REQUIRE(access->setMusicalContent(content));
	plugin->onMainThread();
	test::AraObserved observed;
	REQUIRE(test::readAraState(stateOf(*plugin), observed));
	CHECK(observed.updates == 1);
	checkMusicalContent(content, observed);

	// New content is no edit, though the plugin reports what it changed, which its archive shows.
	plugin::MusicalContent changed = content;
	changed.tempo.back().seconds = 3.0;
	changed.tempo.back().quarters = 4.0;
	changed.chords.back().name = "G/Bm";
	host.dirty = 0;
	REQUIRE(access->setMusicalContent(changed));
	plugin->onMainThread();
	CHECK(host.dirty == 0);
	REQUIRE(test::readAraState(stateOf(*plugin), observed));
	CHECK(observed.updates == 2);
	checkMusicalContent(changed, observed);

	// Restoring the edits gives the plugin the content the project has now again, though the archive had the old.
	const std::vector<uint8_t> archived = stateOf(*plugin);
	plugin::MusicalContent current = changed;
	current.tempo.back().seconds = 4.0;
	current.startSeconds = 2.5;
	REQUIRE(access->setMusicalContent(current));
	plugin->onMainThread();
	CHECK(host.dirty == 0);
	auto* state = plugin::extension<plugin::State>(*plugin);
	REQUIRE(state != nullptr);
	REQUIRE(state->loadState(archived.data(), archived.size(), plugin::StateContext::Project));
	plugin->onMainThread();
	CHECK(host.dirty == 0);
	REQUIRE(test::readAraState(stateOf(*plugin), observed));
	CHECK(observed.updates == 3);
	checkMusicalContent(current, observed);

	plugin::MusicalContent invalid = content;
	invalid.tempo.clear();
	CHECK(!access->setMusicalContent(invalid));
}

TEST_CASE("an ARA plugin edits several files in one document and keeps each one's edits apart", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource first = writeSource(dir.path() / "first.wav");
	plugin::AudioSource second = writeSource(dir.path() / "second.wav");
	second.id = "other";
	const std::filesystem::path log = dir.path() / "host.log";
	{
		const logging::Session session(log);
		const std::unique_ptr<pluginhost::Format> format =
			formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
		const std::unique_ptr<plugin::Factory> factory = format->load(pluginFile(formatName));
		DirtyHost host;
		const auto make = [&](const std::vector<plugin::AudioSource>& sources, bool editing)
		{
			std::unique_ptr<plugin::Plugin> made = factory->create(factory->descriptor(0).id, host);
			REQUIRE(made != nullptr);
			REQUIRE(made->init());
			REQUIRE(plugin::extension<plugin::RandomAccess>(*made)->openAudioSources(sources, editing));
			return made;
		};
		const auto load = [](plugin::Plugin& plugin, const std::vector<uint8_t>& state)
		{
			return plugin::extension<plugin::State>(plugin)->loadState(
				state.data(), state.size(), plugin::StateContext::Project);
		};
		const std::unique_ptr<plugin::Plugin> editor = make({first, second}, true);
		auto* access = plugin::extension<plugin::RandomAccess>(*editor);
		plugin::MusicalContent content = musicalContent();
		content.startSeconds = 1.0;
		content.places = {1.0};
		CHECK(!access->setMusicalContent(content)); // one place is missing
		content.places = {1.0, 1.0 + (500.0 / 48000.0)};
		REQUIRE(access->setMusicalContent(content));
		editor->onMainThread();

		// The plugin edits the first file. Each one's edits work in a document of its own.
		host.dirty = 0;
		setGain(*editor, 0.5);
		editor->onMainThread();
		CHECK(host.dirty == 1);
		const std::vector<uint8_t> state = stateOf(*editor);
		const auto edits =
			plugin::unpackEdits(state.data(), state.size(), 2).value_or(std::vector<std::vector<uint8_t>>());
		REQUIRE(edits.size() == 2);
		plugin::AudioSource alone = second;
		alone.id = "audio";
		const std::unique_ptr<plugin::Plugin> player = make({alone}, false);
		REQUIRE(load(*player, edits[0]));
		checkPlays(*player, alone, 0.5f);
		CHECK(stateOf(*player) == edits[0]); // nobody edited them
		REQUIRE(load(*player, edits[1]));
		checkPlays(*player, alone, 1.0f);

		// Edits of documents that both had their file under the same id go together.
		setGain(*player, 0.25);
		player->onMainThread();
		const std::vector<uint8_t> quarter = stateOf(*player);
		const std::vector<uint8_t> both = plugin::packEdits({quarter, quarter});
		host.dirty = 0;
		REQUIRE(load(*editor, both));
		editor->onMainThread();
		CHECK(host.dirty == 0);
		CHECK(stateOf(*editor) == both);
		// A file without edits in the state keeps those it has.
		REQUIRE(load(*editor, plugin::packEdits({edits[0], {}})));
		CHECK(stateOf(*editor) == plugin::packEdits({edits[0], quarter}));
		// A new document takes its own state, here how often the musical content changed, from the first file with
		// edits, and the files without any have none afterwards either.
		content.concertPitch = 443.0f;
		REQUIRE(access->setMusicalContent(content));
		const auto apart = [&](plugin::Plugin& plugin)
		{
			const std::vector<uint8_t> saved = stateOf(plugin);
			return plugin::unpackEdits(saved.data(), saved.size(), 2).value_or(std::vector<std::vector<uint8_t>>(2));
		};
		const std::vector<std::vector<uint8_t>> newer = apart(*editor);
		test::AraObserved observed;
		REQUIRE(test::readAraState(newer[0], observed));
		REQUIRE(observed.updates == 2);
		for (const size_t edited : {size_t{0}, size_t{1}})
		{
			CAPTURE(edited);
			const std::unique_ptr<plugin::Plugin> fresh = make({first, second}, true);
			REQUIRE(plugin::extension<plugin::RandomAccess>(*fresh)->setMusicalContent(content));
			std::vector<std::vector<uint8_t>> expected = apart(*fresh);
			REQUIRE(test::readAraState(expected[edited], observed));
			REQUIRE(observed.updates == 1);
			const std::vector<uint8_t> unedited = expected[1 - edited];
			std::vector<std::vector<uint8_t>> given(2);
			given[edited] = expected[edited] = newer[edited];
			REQUIRE(load(*fresh, plugin::packEdits(given)));
			CHECK(apart(*fresh) == expected);
			// An undo of the other file's first edit, which leaves the document's state.
			given[edited].clear();
			given[1 - edited] = unedited;
			REQUIRE(load(*fresh, plugin::packEdits(given)));
			CHECK(apart(*fresh) == expected);
			// An edit has the state that came with the edits.
			setGain(*fresh, 0.75);
			fresh->onMainThread();
			REQUIRE(test::readAraState(apart(*fresh)[0], observed));
			CHECK(observed.updates == 2);
		}
		CHECK(!load(*editor, quarter));
		CHECK(!load(*editor, plugin::packEdits({quarter, {'x', 0}})));
		CHECK(!load(*editor, plugin::packEdits({quarter})));

		// For editing it plays no audio, only its previews, which the test plugin has where each file's region is.
		const auto preview = [&](int64_t position, bool playing)
		{
			std::array<std::vector<float>, 2> input;
			std::array<std::vector<float>, 2> output;
			input.fill(std::vector<float>(g_block, 1.0f));
			output.fill(std::vector<float>(g_block));
			std::array<float*, 2> inputs = {input[0].data(), input[1].data()};
			std::array<float*, 2> outputs = {output[0].data(), output[1].data()};
			const plugin::AudioBuffer in{inputs.data(), 2, 0};
			plugin::AudioBuffer out{outputs.data(), 2, 0};
			const plugin::EventList none(1);
			plugin::EventList events(16);
			plugin::TransportSegment segment;
			segment.transport.flags = playing ? uint32_t{plugin::Transport::Playing} : 0U;
			segment.transport.position = position;
			const plugin::Process process{
				g_block, 0, plugin::ProcessMode::Realtime, &in, 1, &out, 1, none, events, &segment, 1};
			REQUIRE(editor->process(process) != plugin::ProcessStatus::Error);
			return output[1].front() - 1.0f; // on top of the input
		};
		REQUIRE(editor->activate(48000.0, 1, g_block));
		REQUIRE(editor->startProcessing());
		CHECK(preview(0, false) == 0.5f);
		CHECK(preview(10, true) == 0.125f);
		CHECK(preview(600, true) == 0.375f);
		CHECK(preview(1200, true) == 0.25f);
		CHECK(preview(2000, true) == 0.0f);
		content.places.back() = 3.0;
		REQUIRE(access->setMusicalContent(content)); // while it plays
		CHECK(preview(600, true) == 0.125f);
		editor->stopProcessing();
		editor->deactivate();
	}
	CHECK_THAT(test::readText(log), !Catch::Matchers::ContainsSubstring("refuses a call"));
}

TEST_CASE("an ARA plugin asks the host to control playback through its format's adapter", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::unique_ptr<pluginhost::Format> format =
		formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
	const std::unique_ptr<plugin::Factory> factory = format->load(pluginFile(formatName));
	DirtyHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* access = plugin::extension<plugin::RandomAccess>(*plugin);
	REQUIRE(access != nullptr);
	REQUIRE(access->openAudioSources({source}, false));
	const plugin::MusicalContent content = musicalContent();
	REQUIRE(access->setMusicalContent(content));
	plugin->onMainThread();

	const auto request = [&](double value, plugin::PlaybackAction action, double position, double duration, bool enable)
	{
		setPlainParam(*plugin, 1, value, 6.0);
		plugin->onMainThread();
		const std::vector<plugin::PlaybackRequest> requests = host.takePlaybacks();
		REQUIRE(requests.size() == 1);
		CHECK(requests[0].action == action);
		const double shift =
			action == plugin::PlaybackAction::SetPosition || action == plugin::PlaybackAction::SetCycleRange
			? content.startSeconds
			: 0.0;
		CHECK(requests[0].position == Catch::Approx(position + shift));
		CHECK(requests[0].duration == duration);
		CHECK(requests[0].enable == enable);
	};
	request(1.0, plugin::PlaybackAction::Start, 0.0, 0.0, false);
	request(2.0, plugin::PlaybackAction::Stop, 0.0, 0.0, false);
	request(3.0, plugin::PlaybackAction::SetPosition, 1.5, 0.0, false);
	request(4.0, plugin::PlaybackAction::SetCycleRange, 1.0, 2.0, false);
	request(5.0, plugin::PlaybackAction::EnableCycle, 0.0, 0.0, true);
	request(6.0, plugin::PlaybackAction::EnableCycle, 0.0, 0.0, false);
}

TEST_CASE("a plugin without ARA has no random access", "[integration]")
{
	const std::string file =
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "vst3" / "gnubase-test-gain.vst3").u8string();
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeVst3Format()->load(file);
	DirtyHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin->init());
	CHECK(plugin::extension<plugin::RandomAccess>(*plugin) == nullptr);
}

TEST_CASE("an ARA plugin works in a plugin host process and moves to another one with its edits", "[integration]")
{
	const std::string formatName = GENERATE("clap", "vst3");
	CAPTURE(formatName);
	const test::TempDir dir;
	const plugin::AudioSource source = writeSource(dir.path() / "source.wav");
	const std::string file = pluginFile(formatName);
	const std::string id = (formatName == "clap" ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format())
							   ->load(file)
							   ->descriptor(0)
							   .id;

	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.launchTimeout = std::chrono::seconds(60);
	engine::plugins::HostManager manager(options);
	DirtyHost host;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create({id, file, "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* access = plugin::extension<plugin::RandomAccess>(*remote);
	REQUIRE(access != nullptr);
	REQUIRE(access->openAudioSources({source}, false));
	CHECK(!access->openAudioSources({source}, false));
	const plugin::MusicalContent content = musicalContent();
	REQUIRE(access->setMusicalContent(content));
	setGain(*remote, 0.25);
	const auto giveUp = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (host.dirty == 0 && std::chrono::steady_clock::now() < giveUp)
	{
		REQUIRE(remote->refresh());
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	CHECK(host.dirty != 0);
	checkPlays(*remote, source, 0.25f);
	{
		test::AraObserved observed;
		REQUIRE(test::readAraState(stateOf(*remote), observed));
		checkMusicalContent(content, observed);
	}

	const uint32_t before = remote->host()->processId();
	CHECK(manager.setMode(engine::plugins::HostingMode::PerInstance).get().empty());
	CHECK(remote->host()->processId() != before);
	checkPlays(*remote, source, 0.25f);
	{
		test::AraObserved observed;
		REQUIRE(test::readAraState(stateOf(*remote), observed));
		checkMusicalContent(content, observed);
	}
}
