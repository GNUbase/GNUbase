// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/processors/builtinplugin.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::readZip;
using gnubase::test::settlePeaks;
using gnubase::test::writeZip;
using gnubase::time::g_ticksPerQuarter;

#ifndef GNUBASE_NO_TEST_PLUGINS
// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file on
// its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#endif

namespace
{
#ifndef GNUBASE_NO_TEST_PLUGINS
	// What a plugin asks of its host in these tests.
	class LocalHost final : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};

	// A plugin's state as its State extension saves it.
	std::vector<uint8_t> savedState(gnubase::plugin::Plugin& plugin)
	{
		std::vector<uint8_t> state;
		REQUIRE(gnubase::plugin::extension<gnubase::plugin::State>(plugin)->saveState(
			state, gnubase::plugin::StateContext::Project));
		return state;
	}

	// The state of the state blob test plugin in the test process.
	std::vector<uint8_t> testPluginState()
	{
		LocalHost host;
		std::unique_ptr<gnubase::plugin::Plugin> plugin = gnubase::testformat::createTestPlugin("test:stateblob", host);
		REQUIRE(plugin != nullptr);
		REQUIRE(plugin->init());
		return savedState(*plugin);
	}
#endif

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
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& value, const char* key)
	{
		return value.at(key).at("id").get<ObjectId>();
	}

	// The channel whose post-fader audio goes into that channel's decoder side-chain input (#190), or 0 for none.
	ObjectId decoderSideChainOf(const Json& project, ObjectId channel)
	{
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("decoderSideChain").get<ObjectId>();
		throw std::runtime_error("no channel " + std::to_string(channel));
	}

	std::string utf8(const std::filesystem::path& path)
	{
		return path.u8string();
	}

	void writeWav(const std::string& path, double sampleRate, int channels, size_t frames)
	{
		WriteOptions options;
		options.sampleFormat = SampleFormat::Int16;
		options.sampleRate = sampleRate;
		options.channels = channels;
		const auto writer = AudioFileWriter::create(path, options);
		std::vector<float> samples(frames * static_cast<size_t>(channels));
		for (size_t i = 0; i < samples.size(); ++i)
			samples[i] = static_cast<float>(std::sin(static_cast<double>(i) * 0.01) * 0.5);
		writer->write(samples.data(), frames);
		writer->close();
	}

	std::string fileText(const std::string& path)
	{
		return test::readText(std::filesystem::u8path(path));
	}

	// Writes a file as writeZip does, with one more entry whose name starts with a slash or a backslash. The zip
	// library writes no name with a slash at its start, so the entry goes in with '#' there, and the names are changed
	// in the written file: an entry's name is no part of its checksum.
	void writeZipWithRootedEntry(const std::string& path, std::map<std::string, std::string> entries,
		const std::string& rooted, const std::string& data)
	{
		const std::string placeholder = "#" + rooted.substr(1);
		entries[placeholder] = data;
		writeZip(path, entries);
		std::string bytes = fileText(path);
		size_t changed = 0;
		for (size_t at = bytes.find(placeholder); at != std::string::npos; at = bytes.find(placeholder, at + 1))
		{
			bytes[at] = rooted.front();
			++changed;
		}
		REQUIRE(changed == 2); // the entry's own header and the central directory
		std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
		out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		out.close();
		REQUIRE(static_cast<bool>(out));
	}

	// A project with every kind of object GNUbase has, and gaps in its ids.
	void buildProject(Client& client, const std::string& audioFile)
	{
		run(client, "project.set", {{"name", "Song"}, {"sampleRate", 44100.0}});
		const ObjectId mic =
			idOf(run(client, "bus.add", {{"direction", "input"}, {"name", "Mic"}, {"channels", 1}}), "bus");
		const ObjectId cue =
			idOf(run(client, "bus.add", {{"direction", "output"}, {"name", "Cue"}, {"channels", 2}}), "bus");
		// Six channels that aren't 5.1: only GNUbase's entry knows the format.
		run(client, "bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "6.0 music"}});
		const ObjectId folder =
			idOf(run(client, "track.add", {{"type", "folder"}, {"name", "Band"}, {"groupChannel", true}}), "track");
		const Json vocals = run(client, "track.add",
			{{"type", "audio"}, {"name", "Vocals"}, {"channels", 1}, {"parent", folder}, {"color", "#c03040"},
				{"timeBase", "linear"}});
		run(client, "channel.set", {{"channel", vocals.at("channel").at("id")}, {"input", mic}});
		run(client, "track.remove", {{"track", idOf(run(client, "track.add", {{"type", "audio"}}), "track")}}); // a gap
		const Json piano = run(client, "track.add", {{"type", "instrument"}, {"name", "Piano"}});
		const Json midi = run(client, "track.add", {{"type", "midi"}, {"name", "Strings"}});
		run(client, "channel.set",
			{{"channel", midi.at("channel").at("id")}, {"output", piano.at("channel").at("id")}});
		const Json reverb = run(client, "track.add", {{"type", "effect"}, {"name", "Reverb"}});
		run(client, "channel.set", {{"channel", reverb.at("channel").at("id")}, {"output", cue}});
		run(client, "track.add", {{"type", "group"}, {"name", "Sub"}, {"parent", folder}});
		run(client, "track.add", {{"type", "folder"}, {"name", "Empty"}});

		const ObjectId media = idOf(run(client, "media.add", {{"path", audioFile}}), "media");
		const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}, {"name", "Take 1"}}), "clip");
		const ObjectId take = idOf(run(client, "audioEvent.add",
									   {{"track", idOf(vocals, "track")}, {"clip", clip}, {"position", 12345},
										   {"offset", 777}, {"length", 20001}, {"volume", -3.5}, {"mute", true}}),
			"event");
		// An inverted phase is GNUbase's own: project.xml has no attribute for it (#2178). The event's own name is
		// its clip's there (#1313).
		run(client, "event.set", {{"events", {take}}, {"invertPhase", true}, {"name", "Lead vocal"}});
		const ObjectId part = idOf(run(client, "midiPart.add",
									   {{"track", idOf(piano, "track")}, {"position", 4 * g_ticksPerQuarter},
										   {"length", 8 * g_ticksPerQuarter}, {"name", "Chords"}}),
			"part");
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 0.7}},
						{{"position", g_ticksPerQuarter / 3}, {"length", 12345}, {"pitch", 64}, {"velocity", 0.123456},
							{"channel", 3}}}}});
		run(client, "controller.add",
			{{"part", part},
				{"controllers",
					{{{"position", 0}, {"number", 7}, {"value", 0.9}},
						{{"position", g_ticksPerQuarter}, {"number", 1}, {"value", 0.333333}, {"channel", 2}},
						{{"position", 10}, {"type", "pitchBend"}, {"value", 0.75}, {"channel", 1}},
						{{"position", 20}, {"type", "channelPressure"}, {"value", 0.5}},
						{{"position", 30}, {"type", "polyPressure"}, {"number", 61}, {"value", 0.25}},
						{{"position", 40}, {"type", "program"}, {"number", 5}, {"bank", 129}},
						{{"position", 50}, {"type", "sysEx"}, {"data", {0xF0, 0x43, 0x10, 0x4C, 0xF7}}}}}});
		run(client, "midiPart.add", {{"track", idOf(midi, "track")}, {"position", 0}, {"length", g_ticksPerQuarter}});

		// Two marker tracks, the first one active, with position and cycle markers.
		const ObjectId markers = idOf(run(client, "track.add", {{"type", "marker"}, {"index", 0}}), "track");
		const ObjectId linear =
			idOf(run(client, "track.add", {{"type", "marker"}, {"name", "Takes"}, {"timeBase", "linear"}}), "track");
		run(client, "marker.add", {{"track", markers}, {"position", 0}, {"name", "Intro"}, {"color", "#ff0000"}});
		run(client, "marker.add",
			{{"track", markers}, {"type", "cycle"}, {"position", 4 * g_ticksPerQuarter},
				{"end", 12 * g_ticksPerQuarter}, {"name", "Verse"}});
		run(client, "marker.add",
			{{"track", markers}, {"position", 16 * g_ticksPerQuarter}, {"name", "Bridge"}, {"number", 5}});
		run(client, "marker.add", {{"track", linear}, {"position", 44100}, {"name", "Take"}}); // 2 beats
		run(client, "marker.activateTrack", {{"track", markers}});
		// A ruler track, which only GNUbase's entry keeps.
		run(client, "track.add",
			{{"type", "ruler"}, {"timeFormat", "timecode"}, {"timeOffset", 2 * g_ticksPerQuarter},
				{"timeOffsetOn", true}});
		// Channel volume and pan, and automation of each kind.
		run(client, "channel.set", {{"channel", vocals.at("channel").at("id")}, {"volume", -4.5}});
		run(client, "channel.set", {{"channel", piano.at("channel").at("id")}, {"volume", 3.0}, {"pan", -0.25}});
		run(client, "channel.set", {{"channel", piano.at("channel").at("id")}, {"instrument", "testSynth"}});
		const auto lane = [&client](const Json& track, const Json& target, bool read = true)
		{
			return idOf(run(client, "automationLane.add",
							{{"track", idOf(track, "track")}, {"target", target}, {"read", read}}),
				"lane");
		};
		run(client, "automationPoint.add", // in samples on the linear track: a quarter note is 22050
			{{"lane", lane(vocals, {{"type", "volume"}})},
				{"points",
					{{{"position", 0}, {"value", -20.0}, {"shape", "step"}},
						{{"position", 22050}, {"value", -6.0}, {"shape", "linear"}},
						{{"position", 2 * 22050}, {"value", 0.0}, {"shape", "curve"}, {"curve", 0.4}},
						{{"position", 3 * 22050}, {"value", -144.0}}}}});
		run(client, "automationPoint.add",
			{{"lane", lane(piano, {{"type", "pan"}})},
				{"points",
					{{{"position", 0}, {"value", -1.0}}, {{"position", 4 * g_ticksPerQuarter}, {"value", 0.5}}}}});
		run(client, "automationPoint.add",
			{{"lane", lane(piano, {{"type", "instrument"}, {"parameter", 0}})},
				{"points", {{{"position", 0}, {"value", 0.75}}}}});
		run(client, "automationPoint.add",
			{{"lane", lane(midi, {{"type", "controller"}, {"number", 11}, {"channel", 1}})},
				{"points",
					{{{"position", 0}, {"value", 0.25}, {"shape", "step"}},
						{{"position", g_ticksPerQuarter / 2}, {"value", 1.0}}}}});
		run(client, "automationPoint.add",
			{{"lane", lane(midi, {{"type", "polyPressure"}, {"number", 62}, {"channel", 4}})},
				{"points", {{{"position", 0}, {"value", 0.5}}}}});
		run(client, "automationPoint.add",
			{{"lane", lane(reverb, {{"type", "pan"}}, false)}, {"points", {{{"position", 0}, {"value", 0.5}}}}});
	}

	// The README's example project, exported from Bitwig Studio 5.0 (https://github.com/bitwig/dawproject, MIT).
	const char* const g_bitwigExample = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Project version="1.0">
  <Application name="Bitwig Studio" version="5.0"/>
  <Transport>
    <Tempo max="666.000000" min="20.000000" unit="bpm" value="149.000000" id="id0" name="Tempo"/>
    <TimeSignature denominator="4" numerator="4" id="id1"/>
  </Transport>
  <Structure>
    <Track contentType="notes" loaded="true" id="id2" name="Bass" color="#a2eabf">
      <Channel audioChannels="2" destination="id15" role="regular" solo="false" id="id3">
        <Devices>
          <ClapPlugin deviceID="org.surge-synth-team.surge-xt" deviceName="Surge XT" deviceRole="instrument" loaded="true" id="id7" name="Surge XT">
            <Parameters/>
            <Enabled value="true" id="id8" name="On/Off"/>
            <State path="plugins/d19b1f6e-bbb6-42fe-a6c9-54b41d97a05d.clap-preset"/>
          </ClapPlugin>
        </Devices>
        <Mute value="false" id="id6" name="Mute"/>
        <Pan max="1.000000" min="0.000000" unit="normalized" value="0.500000" id="id5" name="Pan"/>
        <Volume max="2.000000" min="0.000000" unit="linear" value="0.659140" id="id4" name="Volume"/>
      </Channel>
    </Track>
    <Track contentType="audio" loaded="true" id="id9" name="Drumloop" color="#b53bba">
      <Channel audioChannels="2" destination="id15" role="regular" solo="false" id="id10">
        <Mute value="false" id="id13" name="Mute"/>
        <Pan max="1.000000" min="0.000000" unit="normalized" value="0.500000" id="id12" name="Pan"/>
        <Volume max="2.000000" min="0.000000" unit="linear" value="0.177125" id="id11" name="Volume"/>
      </Channel>
    </Track>
    <Track contentType="audio notes" loaded="true" id="id14" name="Master">
      <Channel audioChannels="2" role="master" solo="false" id="id15">
        <Mute value="false" id="id18" name="Mute"/>
        <Pan max="1.000000" min="0.000000" unit="normalized" value="0.500000" id="id17" name="Pan"/>
        <Volume max="2.000000" min="0.000000" unit="linear" value="1.000000" id="id16" name="Volume"/>
      </Channel>
    </Track>
  </Structure>
  <Arrangement id="id19">
    <Lanes timeUnit="beats" id="id20">
      <Lanes track="id2" id="id21">
        <Clips id="id22">
          <Clip time="0.0" duration="8.0" playStart="0.0">
            <Notes id="id23">
              <Note time="0.000000" duration="0.250000" channel="0" key="65" vel="0.787402" rel="0.787402"/>
              <Note time="1.000000" duration="0.250000" channel="0" key="65" vel="0.787402" rel="0.787402"/>
              <Note time="4.000000" duration="0.250000" channel="0" key="65" vel="0.787402" rel="0.787402"/>
              <Note time="5.000000" duration="0.250000" channel="0" key="65" vel="0.787402" rel="0.787402"/>
              <Note time="0.500000" duration="0.250000" channel="0" key="64" vel="0.787402" rel="0.787402"/>
              <Note time="4.500000" duration="0.250000" channel="0" key="64" vel="0.787402" rel="0.787402"/>
              <Note time="1.500000" duration="2.500000" channel="0" key="53" vel="0.787402" rel="0.787402"/>
              <Note time="5.500000" duration="0.250000" channel="0" key="53" vel="0.787402" rel="0.787402"/>
              <Note time="6.000000" duration="2.000000" channel="0" key="53" vel="0.787402" rel="0.787402"/>
            </Notes>
          </Clip>
        </Clips>
      </Lanes>
      <Lanes track="id9" id="id24">
        <Clips id="id25">
          <Clip time="0.0" duration="8.00003433227539" playStart="0.0" loopStart="0.0" loopEnd="8.00003433227539" fadeTimeUnit="beats" fadeInTime="0.0" fadeOutTime="0.0" name="Drumfunk3 170bpm">
            <Clips id="id26">
              <Clip time="0.0" duration="8.00003433227539" contentTimeUnit="beats" playStart="0.0" fadeTimeUnit="beats" fadeInTime="0.0" fadeOutTime="0.0">
                <Warps contentTimeUnit="seconds" timeUnit="beats" id="id28">
                  <Audio algorithm="stretch" channels="2" duration="2.823541666666667" sampleRate="48000" id="id27">
                    <File path="audio/Drumfunk3 170bpm.wav"/>
                  </Audio>
                  <Warp time="0.0" contentTime="0.0"/>
                  <Warp time="8.00003433227539" contentTime="2.823541666666667"/>
                </Warps>
              </Clip>
            </Clips>
          </Clip>
        </Clips>
      </Lanes>
      <Lanes track="id14" id="id29">
        <Clips id="id30"/>
      </Lanes>
    </Lanes>
  </Arrangement>
  <Scenes/>
</Project>
)";

	// Folders, a group, an effect channel, nested clips, an external file, markers and tempo and signature changes.
	const char* const g_richExample = R"(<?xml version="1.0" encoding="UTF-8"?>
<Project version="1.0">
  <Application name="Test" version="1"/>
  <Transport>
    <Tempo unit="bpm" value="100" id="tempo"/>
    <TimeSignature numerator="3" denominator="4" id="signature"/>
  </Transport>
  <Structure>
    <Track id="drums" name="Drums" contentType="tracks">
      <Channel id="drumsBus" role="submix" audioChannels="2" destination="master"/>
      <Track id="kick" name="Kick" contentType="audio">
        <Channel id="kickChannel" role="regular" audioChannels="1" destination="drumsBus"/>
      </Track>
    </Track>
    <Track id="loop" name="Loop" contentType="audio">
      <Channel id="loopChannel" role="regular" audioChannels="2" destination="master"/>
    </Track>
    <Track id="fx" name="Reverb" contentType="audio">
      <Channel id="fxChannel" role="effect" audioChannels="2" destination="master"/>
    </Track>
    <Track id="keys" name="Keys" contentType="notes">
      <Channel id="keysChannel" role="regular" audioChannels="2" destination="master"/>
    </Track>
    <Track id="main" name="Main" contentType="audio notes">
      <Channel id="master" role="master" audioChannels="2"/>
    </Track>
  </Structure>
  <Arrangement id="arrangement">
    <Lanes timeUnit="beats" id="lanes">
      <Lanes track="kick" id="kickLanes">
        <Clips id="kickClips">
          <Clip time="4" duration="2" playStart="0" name="Outer">
            <Clips id="inner">
              <Clip time="1" duration="1" playStart="0.5" contentTimeUnit="seconds">
                <Audio channels="1" sampleRate="48000" duration="2" id="kickAudio"><File path="audio/kick.wav"/></Audio>
              </Clip>
            </Clips>
          </Clip>
        </Clips>
      </Lanes>
      <Lanes track="loop" id="loopLanes" timeUnit="seconds">
        <Clips id="loopClips">
          <Clip time="1.5" duration="0.5" playStart="0" contentTimeUnit="seconds">
            <Audio channels="2" sampleRate="44100" duration="1" id="loopAudio"><File path="loop.wav" external="true"/></Audio>
          </Clip>
        </Clips>
      </Lanes>
      <Lanes track="keys" id="keysLanes">
        <Clips id="keysClips">
          <Clip time="8" duration="4" playStart="1" name="Riff">
            <Lanes id="riff">
              <Notes id="notes">
                <Note time="0.5" duration="1" key="59" vel="0.5" channel="0"/>
                <Note time="0.999999" duration="0.5" key="60" vel="0.5" channel="0"/>
                <Note time="2.5" duration="1" key="64" vel="1" channel="0"/>
              </Notes>
              <Points id="modulation" unit="normalized">
                <Target expression="channelController" channel="0" controller="1"/>
                <RealPoint time="1" value="0.25"/>
              </Points>
            </Lanes>
          </Clip>
        </Clips>
      </Lanes>
    </Lanes>
    <Markers id="markers">
      <Marker time="0" name="Intro" color="#ff0000"/>
      <Marker time="12" name="Verse"/>
    </Markers>
    <TempoAutomation id="tempoAutomation" unit="bpm">
      <Target parameter="tempo"/>
      <RealPoint time="0" value="100" interpolation="linear"/>
      <RealPoint time="8" value="120" interpolation="hold"/>
      <RealPoint time="16" value="90"/>
    </TempoAutomation>
    <TimeSignatureAutomation id="signatureAutomation">
      <Target parameter="signature"/>
      <TimeSignaturePoint time="0" numerator="3" denominator="4"/>
      <TimeSignaturePoint time="12" numerator="4" denominator="4"/>
    </TimeSignatureAutomation>
  </Arrangement>
</Project>
)";

	// The highest object id anywhere in project.get.
	ObjectId highestId(const Json& json)
	{
		ObjectId highest = 0;
		if (json.is_object() && json.contains("id") && json.at("id").is_number_unsigned())
			highest = json.at("id").get<ObjectId>();
		if (json.is_structured())
			for (const Json& item : json)
				highest = std::max(highest, highestId(item));
		return highest;
	}

	Json withId(const Json& list, const std::string& key, const Json& value)
	{
		const auto found =
			std::find_if(list.begin(), list.end(), [&](const Json& item) { return item.value(key, Json()) == value; });
		REQUIRE(found != list.end());
		return *found;
	}
}

TEST_CASE("a GNUbase project comes back exactly from its DAWproject file", "[integration]")
{
	for (const bool embed : {true, false})
	{
		INFO("embedMedia " << embed);
		const test::TempDir dir;
		const std::string audio = utf8(dir.path() / "take.wav");
		writeWav(audio, 44100.0, 1, 44100);
		Engine engine;
		Client client(engine);
		buildProject(client, audio);
		const Json before = run(client, "project.get");
		const std::string file = utf8(dir.path() / "song.dawproject");
		run(client, "project.save", {{"path", file}, {"embedMedia", embed}});

		run(client, "project.new");
		run(client, "project.load", {{"path", file}, {"mediaFolder", utf8(dir.path() / "media")}});
		Json after = run(client, "project.get");
		const std::string expectedPath = embed ? utf8(dir.path() / "media" / "audio" / "take.wav") : audio;
		CHECK(after.at("media")[0].at("path") == expectedPath);
		after["media"][0]["path"] = audio;
		CHECK(after == before);

		// Ids continue where they would have without saving and loading.
		const ObjectId next = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
		CHECK(next == highestId(before) + 1);
	}
}

TEST_CASE("a folder's mute and solo come back from its DAWproject file (#2726)", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId folder = idOf(run(client, "track.add", {{"type", "folder"}}), "track");
	run(client, "track.add", {{"type", "audio"}, {"parent", folder}});
	run(client, "track.set", {{"track", folder}, {"mute", true}, {"solo", true}});
	const std::string file = utf8(dir.path() / "folder.dawproject");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json tracks = run(client, "project.get").at("tracks");
	CHECK(tracks.at(0).at("mute") == true);
	CHECK(tracks.at(0).at("solo") == true);
	CHECK(tracks.at(1).at("mute") == false);
}

TEST_CASE("a missing media file is referred to by its path, and loading extracts over no file with other content",
	"[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 44100);
	Engine engine;
	Client client(engine);
	buildProject(client, audio);
	const std::string file = utf8(dir.path() / "song.dawproject");
	const std::string media = utf8(dir.path() / "media");
	run(client, "project.save", {{"path", file}});

	// A file that is there with other content stays; the entry goes beside it under a numbered name.
	const std::filesystem::path extracted = dir.path() / "media" / "audio" / "take.wav";
	std::filesystem::create_directories(extracted.parent_path());
	writeWav(utf8(extracted), 44100.0, 1, 100);
	run(client, "project.load", {{"path", file}, {"mediaFolder", media}});
	CHECK(run(client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "media" / "audio" / "2-take.wav"));
	CHECK(std::filesystem::file_size(extracted) < std::filesystem::file_size(std::filesystem::u8path(audio)));
	// A file with the entry's content is used as it is.
	run(client, "project.load", {{"path", file}, {"mediaFolder", media}});
	CHECK(run(client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "media" / "audio" / "2-take.wav"));

	// A numbered name that is there with other content is skipped too.
	const std::filesystem::path numbered = dir.path() / "media" / "audio" / "2-take.wav";
	settlePeaks(client);
	run(client, "project.new");
	writeWav(utf8(numbered), 44100.0, 1, 100);
	run(client, "project.load", {{"path", file}, {"mediaFolder", media}});
	CHECK(run(client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "media" / "audio" / "3-take.wav"));

	// Saved while its media file is missing, the project refers to the file where it was.
	settlePeaks(client);
	std::filesystem::remove(std::filesystem::u8path(audio));
	run(client, "project.load", {{"path", file}, {"mediaFolder", utf8(dir.path() / "other")}});
	settlePeaks(client);
	std::filesystem::remove_all(dir.path() / "other");
	// The result lists it, for the UI to say that the file has no copy of it (#1614).
	CHECK(run(client, "project.save", {{"path", file}}).at("missing") ==
		Json::array({utf8(dir.path() / "other" / "audio" / "take.wav")}));
	// So does a new version's (#1736).
	CHECK(run(client, "project.saveNewVersion").at("missing") ==
		Json::array({utf8(dir.path() / "other" / "audio" / "take.wav")}));
	run(client, "project.load", {{"path", file}, {"mediaFolder", media}});
	CHECK(run(client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "other" / "audio" / "take.wav"));
	CHECK(run(client, "project.save", {{"path", file}, {"embedMedia", false}}).at("missing").empty());
	const Json exported = run(client, "track.export",
		{{"tracks", Json::array({run(client, "project.get").at("audioEvents")[0].at("track")})},
			{"path", utf8(dir.path() / "tracks.dawproject")}});
	CHECK(exported.at("missing").size() == 1);
}

TEST_CASE("a load doesn't read a file again whose size and write time a load of this run saw", "[integration]")
{
	// Every load compares the files that are there with the entries by their CRC-32; one that a load extracted or
	// compared already is taken by its size and write time, not read again (#1827).
	namespace fs = std::filesystem;
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 44100);
	Engine engine;
	Client client(engine);
	run(client, "media.add", {{"path", audio}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	const std::string media = utf8(dir.path() / "media");
	run(client, "project.save", {{"path", file}});
	const fs::path extracted = dir.path() / "media" / "audio" / "take.wav";
	const auto loadedPath = [&]
	{
		run(client, "project.load", {{"path", file}, {"mediaFolder", media}});
		const std::string path = run(client, "project.get").at("media")[0].at("path").get<std::string>();
		settlePeaks(client);
		run(client, "project.new"); // so that nothing has the file open while it changes
		settlePeaks(client);
		return path;
	};
	REQUIRE(loadedPath() == utf8(extracted));

	// Changed in place with its size and write time kept, it is taken as the entry's content, unread.
	const auto written = fs::last_write_time(extracted);
	{
		std::fstream stream(extracted, std::ios::in | std::ios::out | std::ios::binary);
		stream.seekp(-1, std::ios::end);
		stream.put('\x7f');
	}
	fs::last_write_time(extracted, written);
	CHECK(loadedPath() == utf8(extracted));
	// With another write time it is read: its content differs, so the entry goes beside it.
	fs::last_write_time(extracted, written + std::chrono::seconds(2));
	CHECK(loadedPath() == utf8(dir.path() / "media" / "audio" / "2-take.wav"));
}

#ifndef _WIN32
// Not on Windows, where a folder's permissions don't keep its files from being found.
TEST_CASE("a save fails on a media file that the file system can't say is there", "[integration]")
{
	// It isn't missing, so the save doesn't refer to it instead of having it: it fails and leaves the file as it was
	// (#1614, #1736).
	namespace fs = std::filesystem;
	const test::TempDir dir;
	const fs::path locked = dir.path() / "locked";
	fs::create_directories(locked);
	writeWav(utf8(locked / "take.wav"), 44100.0, 1, 4410);
	Engine engine;
	Client client(engine);
	run(client, "media.add", {{"path", utf8(locked / "take.wav")}});
	settlePeaks(client);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	const auto size = fs::file_size(fs::u8path(file));
	fs::permissions(locked, fs::perms::none);
	std::error_code error;
	if (fs::exists(locked / "take.wav", error) || !error)
	{
		fs::permissions(locked, fs::perms::owner_all);
		SKIP("the folder can be searched here anyway, e.g. by root");
	}
	const Result failed = client.call("project.save", Json::object());
	fs::permissions(locked, fs::perms::owner_all); // before a check can end the test, so that the folder can go
	CHECK(!failed.ok());
	CHECK_THAT(failed.error, ContainsSubstring("take.wav"));
	CHECK(fs::file_size(fs::u8path(file)) == size);
	CHECK(!fs::exists(fs::u8path(file + ".saving")));
}
#endif

#ifdef __linux__
// Only on Linux, where a file that takes all writes but can't be flushed to the disk is at hand.
TEST_CASE("a save that can't be flushed to the disk fails and keeps the old file", "[integration]")
{
	namespace fs = std::filesystem;
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	const auto read = [&file]
	{
		std::ifstream in(fs::u8path(file), std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), {});
	};
	const std::string earlier = read();
	REQUIRE(!earlier.empty());
	run(client, "tempo.add", {{"position", 3840}, {"bpm", 90.0}});
	fs::create_symlink("/dev/null", fs::u8path(file + ".saving")); // the save writes into it, but fsync refuses it
	const Result failed = client.call("project.save", Json::object());
	CHECK(!failed.ok());
	CHECK_THAT(failed.error, ContainsSubstring("song.dawproject"));
	CHECK(!fs::is_symlink(fs::u8path(file)));
	CHECK(read() == earlier);
	CHECK(!fs::is_symlink(fs::u8path(file + ".saving")));
	CHECK(run(client, "project.revision").at("modified") == true);
}
#endif

TEST_CASE("projects saved on two threads at the same time both load", "[integration]")
{
	// Backup jobs save beside each other and beside a save. Unless built with MINIZ_NO_TIME, miniz stamps ZIP entries
	// through localtime(), whose result is one static struct outside Windows: the tsan job fails this test then
	// (#1425).
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}});
	const Project project = projectFromJson(run(client, "project.get"));
	const std::vector<std::string> files{utf8(dir.path() / "one.dawproject"), utf8(dir.path() / "two.dawproject")};
	std::vector<std::string> errors(files.size());
	std::vector<std::thread> threads;
	threads.reserve(files.size());
	for (size_t i = 0; i < files.size(); ++i)
		threads.emplace_back(
			[&project, &file = files[i], &error = errors[i]]
			{
				try
				{
					for (int save = 0; save < 10; ++save)
						saveDawProject(project, file, DawProjectSaveOptions());
				}
				catch (const std::exception& e)
				{
					error = e.what();
				}
			});
	for (std::thread& thread : threads)
		thread.join();
	for (size_t i = 0; i < files.size(); ++i)
	{
		INFO(errors[i]);
		CHECK(errors[i].empty());
		CHECK(loadDawProject(files[i], utf8(dir.path() / "media")).tracks == project.tracks);
	}
}

TEST_CASE("without GNUbase's entry, a project is read from project.xml", "[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 44100);
	Engine engine;
	Client client(engine);
	buildProject(client, audio);
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	std::map<std::string, std::string> entries = readZip(file);
	CHECK(entries.count("project.xml") == 1);
	CHECK(entries.count("metadata.xml") == 1);
	CHECK(entries.count("audio/take.wav") == 1);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);

	run(client, "project.load", {{"path", other}});
	const Json after = run(client, "project.get");
	// Tracks, their order, types, folders and colors. Marker and ruler tracks aren't DAWproject tracks.
	const auto withoutMarkerTracks = [](const Json& list)
	{
		Json tracks = Json::array();
		for (const Json& track : list)
			if (track.at("type") != "marker" && track.at("type") != "ruler")
				tracks.push_back(track);
		return tracks;
	};
	const Json tracks = withoutMarkerTracks(after.at("tracks"));
	const Json expected = withoutMarkerTracks(before.at("tracks"));
	REQUIRE(tracks.size() == expected.size());
	for (size_t i = 0; i < tracks.size(); ++i)
	{
		INFO(expected[i].at("name"));
		CHECK(tracks[i].at("name") == expected[i].at("name"));
		CHECK(tracks[i].at("type") == expected[i].at("type"));
		CHECK(tracks[i].at("color") == expected[i].at("color"));
		CHECK((tracks[i].at("parent") == 0) == (expected[i].at("parent") == 0));
	}
	// The markers of every marker track, cycle markers by their start, come back on one marker track at the top.
	const Json& markerTrack = after.at("tracks").at(0);
	CHECK(markerTrack.at("type") == "marker");
	CHECK(markerTrack.at("name") == "Markers");
	CHECK(after.at("activeMarkerTrack") == markerTrack.at("id"));
	const Json& markers = after.at("markers");
	REQUIRE(markers.size() == 4);
	for (const Json& marker : markers)
	{
		CHECK(marker.at("track") == markerTrack.at("id"));
		CHECK(marker.at("type") == "position");
	}
	CHECK(withId(markers, "name", "Intro").at("color") == "#ff0000");
	CHECK(withId(markers, "name", "Intro").at("number") == 1);
	CHECK(withId(markers, "name", "Take").at("position") == 2 * g_ticksPerQuarter);
	CHECK(withId(markers, "name", "Take").at("number") == 2); // numbered in timeline order
	CHECK(withId(markers, "name", "Verse").at("position") == 4 * g_ticksPerQuarter);
	CHECK(withId(markers, "name", "Bridge").at("number") == 4);
	// Routing: Vocals into the folder's group channel, Reverb into the Cue bus.
	const auto channelOf = [&after](const std::string& name)
	{ return withId(after.at("channels"), "id", withId(after.at("tracks"), "name", name).at("channel")); };
	CHECK(channelOf("Vocals").at("output") == channelOf("Band").at("id"));
	CHECK(channelOf("Vocals").at("channels") == 1);
	// DAWproject has only channel counts: six channels come back as 5.1.
	CHECK(withId(after.at("busses"), "name", "Surround").at("format") == "5.1");
	CHECK(channelOf("Reverb").at("output") == withId(after.at("busses"), "name", "Cue").at("id"));
	// The audio event, to the sample frame, and the notes and controllers.
	REQUIRE(after.at("audioEvents").size() == 1);
	const Json& event = after.at("audioEvents")[0];
	CHECK(event.at("offset") == 777);
	CHECK(std::abs(event.at("length").get<int64_t>() - 20001) <= 1);
	CHECK(event.at("mute") == true); // DAWproject's enable; it has no event volume
	CHECK(event.at("volume") == 0.0);
	CHECK(event.at("name") == "Lead vocal");
	const Json& part = withId(after.at("midiParts"), "name", "Chords");
	CHECK(part.at("position") == 4 * g_ticksPerQuarter);
	CHECK(part.at("length") == 8 * g_ticksPerQuarter);
	REQUIRE(part.at("notes").size() == 2);
	const Json& second = withId(part.at("notes"), "pitch", 64);
	CHECK(second.at("position") == g_ticksPerQuarter / 3);
	CHECK(second.at("channel") == 3);
	CHECK(std::abs(second.at("velocity").get<double>() - 0.123456) < 1e-4);
	// Pitch bend and pressure too; DAWproject has no program changes with banks or SysEx.
	REQUIRE(part.at("controllers").size() == 5);
	CHECK(std::abs(withId(part.at("controllers"), "number", 1).at("value").get<double>() - 0.333333) < 1e-6);
	const Json bend = withId(part.at("controllers"), "type", "pitchBend");
	CHECK(bend.at("position") == 10);
	CHECK(bend.at("channel") == 1);
	CHECK(std::abs(bend.at("value").get<double>() - 0.75) < 1e-9);
	CHECK(std::abs(withId(part.at("controllers"), "type", "channelPressure").at("value").get<double>() - 0.5) < 1e-9);
	CHECK(withId(part.at("controllers"), "type", "polyPressure").at("number") == 61);

	// Channel volume and pan, and the automation DAWproject has: volume, pan and MIDI controllers. Instrument
	// parameters wait for plugin devices; the read state isn't in project.xml.
	CHECK(std::abs(channelOf("Vocals").at("volume").get<double>() + 4.5) < 1e-9);
	CHECK(std::abs(channelOf("Piano").at("volume").get<double>() - 3.0) < 1e-9);
	CHECK(std::abs(channelOf("Piano").at("pan").get<double>() + 0.25) < 1e-9);
	const Json& lanes = after.at("automation");
	REQUIRE(lanes.size() == 5);
	const auto laneOf = [&](const std::string& track, const std::string& type)
	{
		const ObjectId id = withId(after.at("tracks"), "name", track).at("id").get<ObjectId>();
		Json found;
		for (const Json& lane : lanes)
			if (lane.at("track") == id && lane.at("target").at("type") == type)
				found = lane;
		INFO(type << " lane on " << track);
		REQUIRE(found.is_object());
		return found;
	};
	const Json volume = laneOf("Vocals", "volume");
	const Json& points = volume.at("points");
	REQUIRE(points.size() == 3 + 8); // the curve in eight straight pieces
	CHECK(points[0].at("shape") == "step");
	CHECK(std::abs(points[0].at("value").get<double>() + 20.0) < 1e-9);
	CHECK(std::abs(points[1].at("position").get<int64_t>() - g_ticksPerQuarter) <= 1); // through seconds
	CHECK(std::abs(points[1].at("value").get<double>() + 6.0) < 1e-9);
	CHECK(points[1].at("shape") == "linear");
	CHECK(points.back().at("value") == -144.0);
	const Json pan = laneOf("Piano", "pan");
	CHECK(pan.at("points")[0].at("value") == -1.0);
	CHECK(pan.at("points")[1].at("position") == 4 * g_ticksPerQuarter);
	CHECK(std::abs(pan.at("points")[1].at("value").get<double>() - 0.5) < 1e-9);
	const Json controller = laneOf("Strings", "controller");
	CHECK(controller.at("target") == Json{{"type", "controller"}, {"number", 11}, {"channel", 1}});
	REQUIRE(controller.at("points").size() == 2);
	CHECK(controller.at("points")[1].at("position") == g_ticksPerQuarter / 2);
	const Json pressure = laneOf("Strings", "polyPressure");
	CHECK(pressure.at("target") == Json{{"type", "polyPressure"}, {"number", 62}, {"channel", 4}});
	CHECK(pressure.at("points")[0].at("value") == 0.5);
	CHECK(laneOf("Reverb", "pan").at("read") == true);
}

TEST_CASE("a project exported from Bitwig Studio loads", "[integration]")
{
	const test::TempDir dir;
	const std::string loop = utf8(dir.path() / "loop.wav");
	writeWav(loop, 48000.0, 2, 135530); // 2.8235 s, as the example says
	const std::string file = utf8(dir.path() / "bitwig.dawproject");
	writeZip(file, {{"project.xml", g_bitwigExample}, {"audio/Drumfunk3 170bpm.wav", fileText(loop)}});

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", file}});
	const Json project = run(client, "project.get");
	CHECK(project.at("tempo")[0].at("bpm").get<double>() == 149.0);
	CHECK(project.at("signatures")[0].at("numerator") == 4);
	CHECK(withId(project.at("busses"), "direction", "output").at("name") == "Master");
	REQUIRE(project.at("tracks").size() == 2);
	const Json& bass = project.at("tracks")[0];
	CHECK(bass.at("name") == "Bass");
	CHECK(bass.at("type") == "instrument");
	CHECK(bass.at("color") == "#a2eabf");
	CHECK(project.at("tracks")[1].at("type") == "audio");

	REQUIRE(project.at("midiParts").size() == 1);
	const Json& part = project.at("midiParts")[0];
	CHECK(part.at("length") == 8 * g_ticksPerQuarter);
	REQUIRE(part.at("notes").size() == 9);
	const Json& longest = withId(part.at("notes"), "length", 10 * g_ticksPerQuarter / 4);
	CHECK(longest.at("pitch") == 53);
	CHECK(longest.at("position") == 3 * g_ticksPerQuarter / 2);
	CHECK(std::abs(longest.at("velocity").get<double>() - 0.787402) < 1e-4);

	REQUIRE(project.at("audioEvents").size() == 1);
	const Json& event = project.at("audioEvents")[0];
	CHECK(event.at("position") == 0);
	CHECK(event.at("offset") == 0);
	CHECK(event.at("length") == 135530); // the whole file, which its Warps play as eight beats
	// Musical mode at the tempo that puts the file's 2.8235 seconds on eight beats, in the file's own clip.
	REQUIRE(project.at("clips").size() == 1);
	CHECK(project.at("clips")[0].at("name") == "Drumfunk3 170bpm");
	CHECK(project.at("clips")[0].at("warp").at("musical") == true);
	CHECK(std::abs(project.at("clips")[0].at("warp").at("tempo").get<double>() - 170.0) < 0.1);
	CHECK(project.at("media")[0].at("sampleRate").get<double>() == 48000.0);
	CHECK(std::filesystem::exists(std::filesystem::u8path(project.at("media")[0].at("path").get<std::string>())));

	// What was imported survives GNUbase's own save and load.
	const std::string saved = utf8(dir.path() / "again.dawproject");
	run(client, "project.save", {{"path", saved}, {"embedMedia", false}});
	run(client, "project.load", {{"path", saved}});
	CHECK(run(client, "project.get") == project);
}

TEST_CASE("folders, groups, nested clips, markers and tempo changes load from project.xml", "[integration]")
{
	const test::TempDir dir;
	const std::string kick = utf8(dir.path() / "kick.wav");
	writeWav(kick, 48000.0, 1, 96000);
	writeWav(utf8(dir.path() / "loop.wav"), 44100.0, 2, 44100);
	const std::string file = utf8(dir.path() / "rich.dawproject");
	writeZip(file, {{"project.xml", g_richExample}, {"audio/kick.wav", fileText(kick)}});

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", file}, {"mediaFolder", utf8(dir.path() / "media")}});
	const Json project = run(client, "project.get");

	CHECK(project.at("tempo") ==
		Json::parse(
			R"([{"position": 0, "bpm": 100.0, "ramp": false}, {"position": 13762560, "bpm": 120.0, "ramp": true},
			{"position": 27525120, "bpm": 90.0, "ramp": false}])"));
	CHECK(project.at("signatures") ==
		Json::parse(R"([{"bar": 0, "numerator": 3, "denominator": 4}, {"bar": 4, "numerator": 4, "denominator": 4}])"));
	REQUIRE(project.at("markers").size() == 2);
	CHECK(project.at("markers")[0].at("name") == "Intro");
	CHECK(project.at("markers")[0].at("color") == "#ff0000");
	CHECK(project.at("markers")[1].at("position") == 12 * g_ticksPerQuarter);
	CHECK(project.at("markers")[1].at("type") == "position");
	CHECK(project.at("markers")[1].at("number") == 2);
	const Json markerTrack = project.at("tracks").at(0);
	CHECK(markerTrack.at("type") == "marker");
	CHECK(project.at("markers")[1].at("track") == markerTrack.at("id"));
	CHECK(project.at("activeMarkerTrack") == markerTrack.at("id"));

	const auto track = [&project](const std::string& name) { return withId(project.at("tracks"), "name", name); };
	const auto channel = [&project, &track](const std::string& name)
	{ return withId(project.at("channels"), "id", track(name).at("channel")); };
	CHECK(track("Drums").at("type") == "folder");
	CHECK(track("Kick").at("parent") == track("Drums").at("id"));
	CHECK(channel("Kick").at("output") == channel("Drums").at("id"));
	CHECK(channel("Kick").at("channels") == 1);
	CHECK(track("Reverb").at("type") == "effect");
	CHECK(track("Keys").at("type") == "instrument");
	CHECK(withId(project.at("busses"), "direction", "output").at("name") == "Main");

	// The kick's inner clip starts a beat into the outer one, half a second into the file.
	const Json kickEvent = withId(project.at("audioEvents"), "track", track("Kick").at("id"));
	CHECK(kickEvent.at("position") == 5 * g_ticksPerQuarter);
	CHECK(kickEvent.at("offset") == 24000);
	const gnubase::time::TempoMap tempo(
		{{0, 100.0, false}, {8 * g_ticksPerQuarter, 120.0, true}, {16 * g_ticksPerQuarter, 90.0, false}});
	const double seconds = tempo.toSeconds(6 * g_ticksPerQuarter) - tempo.toSeconds(5 * g_ticksPerQuarter);
	CHECK(std::abs(kickEvent.at("length").get<double>() - (seconds * 48000.0)) <= 1.0);
	CHECK(std::filesystem::exists(dir.path() / "media" / "audio" / "kick.wav"));

	// The external file stays where it is; its lane counts in seconds.
	const Json loopEvent = withId(project.at("audioEvents"), "track", track("Loop").at("id"));
	CHECK(loopEvent.at("position") == tempo.toTicks(1.5));
	CHECK(loopEvent.at("length") == 22050);
	CHECK(withId(project.at("media"), "sampleRate", 44100.0).at("path") == utf8(dir.path() / "loop.wav"));

	// Notes and controllers count from the clip's playStart, one beat in; what starts before it is hidden (#2958).
	const Json part = withId(project.at("midiParts"), "track", track("Keys").at("id"));
	CHECK(part.at("name") == "Riff");
	CHECK(part.at("position") == 8 * g_ticksPerQuarter);
	CHECK(withId(part.at("notes"), "pitch", 60).at("position") == 0);
	CHECK(withId(part.at("notes"), "pitch", 64).at("position") == 3 * g_ticksPerQuarter / 2);
	CHECK(withId(part.at("notes"), "pitch", 64).at("velocity").get<double>() == 1.0);
	CHECK(part.at("notes").size() == 2);
	REQUIRE(part.at("hiddenNotes").size() == 1);
	CHECK(part.at("hiddenNotes")[0].at("position") == -g_ticksPerQuarter / 2);
	REQUIRE(part.at("controllers").size() == 1);
	CHECK(part.at("controllers")[0].at("position") == 0);
	CHECK(std::abs(part.at("controllers")[0].at("value").get<double>() - 0.25) < 1e-9);
}

TEST_CASE("markers from before marker tracks load onto a new marker track", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId vocals =
		idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Vocals"}, {"timeBase", "linear"}}), "track");
	const ObjectId input =
		idOf(run(client, "bus.add", {{"direction", "input"}, {"name", "Mic"}, {"channels", 1}}), "bus");
	run(client, "track.add", {{"type", "marker"}});
	const ObjectId later =
		idOf(run(client, "marker.add", {{"position", 8 * g_ticksPerQuarter}, {"name", "Later"}}), "marker");
	const ObjectId first =
		idOf(run(client, "marker.add", {{"position", 2 * g_ticksPerQuarter}, {"name", "First"}, {"color", "#00ff00"}}),
			"marker");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// An entry as GNUbase wrote it before marker tracks: markers have no track, type or number, in ticks.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& project = extension.at("project");
	Json tracks = Json::array();
	for (const Json& track : project.at("tracks"))
		if (track.at("type") != "marker")
			tracks.push_back(track);
	project["tracks"] = tracks;
	for (Json& marker : project.at("markers"))
		for (const char* key : {"track", "type", "number", "end"})
			marker.erase(key);
	project.erase("activeMarkerTrack");
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json after = run(client, "project.get");
	// Read from GNUbase's entry, not project.xml: ids, the linear time base and the input bus are still there.
	CHECK(withId(after.at("tracks"), "id", vocals).at("timeBase") == "linear");
	CHECK(withId(after.at("busses"), "id", input).at("name") == "Mic");
	REQUIRE(after.at("tracks").size() == 2);
	const Json& markerTrack = after.at("tracks").at(0);
	CHECK(markerTrack.at("type") == "marker");
	CHECK(markerTrack.at("name") == "Markers");
	CHECK(after.at("activeMarkerTrack") == markerTrack.at("id"));
	const Json& markers = after.at("markers");
	REQUIRE(markers.size() == 2);
	for (const Json& marker : markers)
	{
		CHECK(marker.at("track") == markerTrack.at("id"));
		CHECK(marker.at("type") == "position");
	}
	CHECK(withId(markers, "id", first).at("number") == 1); // numbered in timeline order
	CHECK(withId(markers, "id", first).at("position") == 2 * g_ticksPerQuarter);
	CHECK(withId(markers, "id", first).at("color") == "#00ff00");
	CHECK(withId(markers, "id", later).at("number") == 2);
	CHECK(withId(markers, "id", later).at("name") == "Later");
	// The new marker track's id is new, and the next id comes after it.
	CHECK(markerTrack.at("id").get<ObjectId>() > std::max(first, later));
	const ObjectId next = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	CHECK(next == highestId(after) + 1);
}

TEST_CASE("project.load repairs an out-of-range sample rate without losing native data", "[integration]")
{
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "rate.dawproject");
	Engine engine;
	Client client(engine);
	run(client, "project.set", {{"barOffset", -3}, {"recordBitDepth", "float32"}});
	run(client, "bus.add", {{"direction", "input"}, {"name", "Native input"}, {"channels", 1}});
	run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId markers = idOf(run(client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}), "track");
	run(client, "marker.add", {{"track", markers}, {"position", 48000}, {"name", "One second"}});
	const Json original = run(client, "project.get");
	run(client, "project.save", {{"path", file}});
	const auto saved = readZip(file);
	const std::vector<std::pair<double, double>> rates = {{-1.0, g_lowestSampleRate}, {0.0, g_lowestSampleRate},
		{4000.0, g_lowestSampleRate}, {7999.0, g_lowestSampleRate}, {g_lowestSampleRate, g_lowestSampleRate},
		{44100.0, 44100.0}, {g_highestSampleRate, g_highestSampleRate}, {768001.0, g_highestSampleRate},
		{1000000.0, g_highestSampleRate}};
	for (const auto& [rate, repaired] : rates)
	{
		CAPTURE(rate);
		auto entries = saved;
		Json extension = Json::parse(entries.at("gnubase.json"));
		extension["project"]["sampleRate"] = rate;
		// A positive rate has a meaningful time: sample rate samples are exactly one second.
		extension["project"]["markers"][0]["position"] = rate > 0.0 ? rate : 48000.0;
		entries["gnubase.json"] = extension.dump();
		writeZip(file, entries);
		run(client, "project.new");
		const Json loaded = run(client, "project.load", {{"path", file}});
		Json expected = original;
		expected["sampleRate"] = repaired;
		expected["markers"][0]["position"] = rate > 0.0 ? repaired : 48000.0;
		// The marker track is linear, so its position in samples is its position.
		expected["markers"][0]["positionSamples"] = expected["markers"][0]["position"];
		const Json after = run(client, "project.get");
		if (rate > 0.0)
		{
			CHECK(after.at("markers").at(0).at("position").get<double>() / repaired == 1.0);
		}
		else
		{
			CHECK(after.at("markers").at(0).at("position") == 48000);
		}
		CHECK(run(client, "project.get") == expected);
		const Json& warnings = loaded.at("warnings");
		if (rate == repaired)
		{
			CHECK(warnings.empty());
		}
		else
		{
			REQUIRE(warnings.size() == 1);
			const std::string warning = warnings.at(0).get<std::string>();
			CHECK_THAT(warning, ContainsSubstring("sample rate"));
			CHECK_THAT(warning, ContainsSubstring(Json(rate).dump()));
			CHECK_THAT(warning, ContainsSubstring(Json(repaired).dump()));
		}
		// A subsequent save keeps the repaired rate and all the native data, with no warning on the next load.
		run(client, "project.save", {{"path", file}});
		run(client, "project.new");
		CHECK(run(client, "project.load", {{"path", file}}).at("warnings").empty());
		CHECK(run(client, "project.get") == expected);
	}
}

TEST_CASE("project.load bounds rescaled linear positions when repairing a tiny sample rate", "[integration]")
{
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "tiny-rate.dawproject");
	Engine engine;
	Client client(engine);
	const ObjectId markers = idOf(run(client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}), "track");
	run(client, "marker.add", {{"track", markers}, {"position", 1}});
	run(client, "marker.add", {{"track", markers}, {"position", 0}});
	run(client, "marker.add", {{"track", markers}, {"type", "cycle"}, {"position", 1}, {"end", 2}});
	run(client, "track.add", {{"type", "ruler"}, {"timeBase", "linear"}, {"timeOffset", 1}});
	run(client, "project.save", {{"path", file}});
	auto entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	// A value whose product overflows still saturates safely, and zero stays zero.
	extension["project"]["tracks"][1]["timeOffset"] = gnubase::time::g_maxPosition - 1;
	for (const double rate : {1e-300, 1e-308})
	{
		CAPTURE(rate);
		extension["project"]["sampleRate"] = rate;
		entries["gnubase.json"] = extension.dump();
		writeZip(file, entries);
		const Json loaded = run(client, "project.load", {{"path", file}});
		REQUIRE(loaded.at("warnings").size() == 1);
		const Json project = run(client, "project.get");
		CHECK(project.at("sampleRate") == g_lowestSampleRate);
		CHECK(project.at("markers").at(0).at("position") == gnubase::time::g_maxPosition);
		CHECK(project.at("markers").at(1).at("position") == 0);
		CHECK(project.at("markers").at(2).at("position") == gnubase::time::g_maxPosition - 1);
		CHECK(project.at("markers").at(2).at("end") == gnubase::time::g_maxPosition);
		CHECK(project.at("tracks").at(1).at("timeOffset") == gnubase::time::g_maxPosition);
	}
}

TEST_CASE("VCA faders that would control themselves are left out when a project loads", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const auto add = [&client](const char* type)
	{ return idOf(run(client, "track.add", {{"type", type}}), "channel"); };
	const ObjectId first = add("vca");
	const ObjectId second = add("vca");
	const ObjectId third = add("vca");
	const ObjectId a = add("audio");
	const ObjectId b = add("audio");
	const ObjectId c = add("audio");
	run(client, "linkGroup.add", {{"channels", {a}}, {"vca", first}});
	run(client, "linkGroup.add", {{"channels", {first}}, {"vca", second}});
	run(client, "linkGroup.add", {{"channels", {b}}, {"vca", third}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// A hand-edited entry: the first VCA fader controls the second through the first group, which controls it back,
	// and the third one is in the group it controls.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& groups = extension.at("project").at("linkGroups");
	REQUIRE(groups.size() == 3);
	groups[0]["channels"] = {a, second};
	groups[2]["channels"] = {b, third};
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get").at("linkGroups");
	REQUIRE(loaded.size() == 3);
	CHECK(loaded[0].at("channels") == Json({a, second}));
	CHECK(loaded[0].at("vca") == 0);       // the first group in the loop loses its VCA fader, which ends the loop
	CHECK(loaded[0].at("volume") == true); // and links the volume again
	CHECK(loaded[1].at("vca") == second);
	CHECK(loaded[2].at("channels") == Json({b, third}));
	CHECK(loaded[2].at("vca") == 0);
	CHECK(loaded[2].at("volume") == true);
	// Link groups can be changed again.
	run(client, "linkGroup.add", {{"channels", {c}}});
	run(client, "linkGroup.set", {{"group", loaded[2].at("id")}, {"channels", {b}}, {"vca", third}});
}

TEST_CASE(
	"link groups without channels, which older builds left behind, are left out when a project loads", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId vca = idOf(run(client, "track.add", {{"type", "vca"}}), "channel");
	const ObjectId a = idOf(run(client, "track.add", {{"type", "audio"}}), "channel");
	const ObjectId b = idOf(run(client, "track.add", {{"type", "audio"}}), "channel");
	const ObjectId c = idOf(run(client, "track.add", {{"type", "audio"}}), "channel");
	run(client, "linkGroup.add", {{"channels", {a}}, {"vca", vca}});
	run(client, "linkGroup.add", {{"channels", {c}}});
	const ObjectId kept = idOf(run(client, "linkGroup.add", {{"channels", {b}}}), "group");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// The first two groups lost their channels, the first one still with its VCA fader, which the third one has too.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& groups = extension.at("project").at("linkGroups");
	REQUIRE(groups.size() == 3);
	groups[0]["channels"] = Json::array();
	groups[1]["channels"] = {999999};
	groups[2]["vca"] = vca;
	groups[2]["volume"] = false;
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get").at("linkGroups");
	REQUIRE(loaded.size() == 1);
	CHECK(loaded[0].at("id") == kept);
	CHECK(loaded[0].at("vca") == vca); // the empty group before it doesn't take it
	CHECK(loaded[0].at("volume") == false);
	run(client, "linkGroup.add", {{"channels", {a, c}}});
}

TEST_CASE("a link group whose VCA fader is left out when a project loads links the volume again", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const auto add = [&client](const char* type)
	{ return idOf(run(client, "track.add", {{"type", type}}), "channel"); };
	const ObjectId vca = add("vca");
	const ObjectId a = add("audio");
	const ObjectId b = add("audio");
	const ObjectId c = add("audio");
	const ObjectId d = add("audio");
	const ObjectId audio = add("audio");
	run(client, "linkGroup.add", {{"channels", {a}}, {"vca", vca}});
	for (const ObjectId channel : {b, c, d})
		run(client, "linkGroup.add", {{"channels", {channel}}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// A hand-edited entry: the second group's VCA fader is an audio channel, the third one's a channel that doesn't
	// exist, and the fourth one's controls the first group already; none of them links the volume.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& groups = extension.at("project").at("linkGroups");
	REQUIRE(groups.size() == 4);
	groups[1]["vca"] = audio;
	groups[2]["vca"] = 999999;
	groups[3]["vca"] = vca;
	for (Json& group : groups)
		group["volume"] = false;
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get").at("linkGroups");
	REQUIRE(loaded.size() == 4);
	CHECK(loaded[0].at("vca") == vca);
	CHECK(loaded[0].at("volume") == false);
	for (size_t i = 1; i < loaded.size(); ++i)
	{
		INFO("group " << i + 1);
		CHECK(loaded[i].at("vca") == 0);
		CHECK(loaded[i].at("volume") == true);
	}
}

TEST_CASE("a VCA channel in GNUbase's entry gets no audio, routing, pan, sends or slots", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId vca = idOf(run(client, "track.add", {{"type", "vca"}}), "channel");
	const Json audio = run(client, "track.add", {{"type", "audio"}}).at("channel");
	const ObjectId effect = idOf(run(client, "track.add", {{"type", "effect"}}), "channel");
	const Json slot =
		run(client, "plugin.insert", {{"channel", audio.at("id")}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	run(client, "channel.set", {{"channel", vca}, {"volume", -4.5}, {"mute", true}});
	// The link group, which only GNUbase's entry has, shows that the project loads from it, not from project.xml.
	run(client, "linkGroup.add", {{"channels", {audio.at("id")}}, {"vca", vca}});
	const Json before = withId(run(client, "project.get").at("channels"), "id", vca);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// A hand-edited entry gives the VCA channel audio channels, an input and an output, a pan, a send and the audio
	// channel's slot.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& project = extension.at("project");
	for (Json& channel : project.at("channels"))
		if (channel.at("id") == vca)
		{
			channel["format"] = "stereo";
			channel["input"] = audio.at("input");
			channel["output"] = audio.at("output");
			channel["pan"] = 0.5;
			channel["panner"] = "combined";
			channel["panLeft"] = 0.25;
			channel["panBypass"] = true;
			channel["sends"] = {{{"destination", effect}, {"on", true}, {"level", -3.0}, {"preFader", true}}};
			channel["slots"] = {slot};
		}
		else if (channel.at("id") == audio.at("id"))
		{
			channel["slots"] = Json::array();
		}
	for (Json& item : project.at("slots"))
		if (item.at("id") == slot)
			item["channel"] = vca;
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	// It loads as GNUbase made it: its fader and buttons stay, the slot goes with the rest.
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("linkGroups").size() == 1);
	CHECK(withId(run(client, "project.get").at("channels"), "id", vca) == before);
	CHECK(run(client, "plugin.list", {{"channel", audio.at("id")}}).at("slots") == Json::array());
	// It saves and loads again, with no slot left over.
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("linkGroups").size() == 1);
	CHECK(withId(run(client, "project.get").at("channels"), "id", vca) == before);
}

TEST_CASE("a VCA track's volume automation loads from GNUbase's entry", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json vca = run(client, "track.add", {{"type", "vca"}});
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "channel");
	run(client, "linkGroup.add", {{"channels", {audio}}, {"vca", idOf(vca, "channel")}});
	const ObjectId lane = idOf(
		run(client, "automationLane.add", {{"track", idOf(vca, "track")}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// Not from project.xml, which has no link groups.
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json after = run(client, "project.get");
	CHECK(after.at("linkGroups") == before.at("linkGroups"));
	CHECK(after.at("automation") == before.at("automation"));
}

TEST_CASE("a VCA channel from another application gets no pan, sends or routing", "[integration]")
{
	const char* const xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<Project version="1.0">
  <Application name="Test" version="1"/>
  <Transport><Tempo unit="bpm" value="120" id="tempo"/></Transport>
  <Structure>
    <Track id="vca" name="Strings" contentType="automation">
      <Channel id="vcaChannel" role="vca" audioChannels="2" destination="fxChannel" solo="true">
        <Mute id="vcaMute" value="true"/>
        <Volume id="vcaVolume" unit="linear" value="0.5"/>
        <Pan id="vcaPan" unit="normalized" value="0.25"/>
        <Sends>
          <Send id="vcaSend" destination="fxChannel" type="post"><Volume id="vcaSendLevel" unit="linear" value="1"/></Send>
        </Sends>
      </Channel>
    </Track>
    <Track id="fx" name="Reverb" contentType="audio">
      <Channel id="fxChannel" role="effect" audioChannels="2" destination="master"/>
    </Track>
    <Track id="main" name="Main" contentType="audio">
      <Channel id="master" role="master" audioChannels="2"/>
    </Track>
  </Structure>
  <Arrangement id="arrangement">
    <Lanes timeUnit="beats" id="lanes">
      <Lanes track="vca" id="vcaLanes">
        <Points id="vcaVolumePoints" unit="linear"><Target parameter="vcaVolume"/><RealPoint time="0" value="1"/></Points>
        <Points id="vcaPanPoints" unit="normalized"><Target parameter="vcaPan"/><RealPoint time="0" value="1"/></Points>
      </Lanes>
    </Lanes>
  </Arrangement>
</Project>
)";
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "vca.dawproject");
	writeZip(file, {{"project.xml", xml}});
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", file}});
	const Json project = run(client, "project.get");

	const Json track = withId(project.at("tracks"), "name", "Strings");
	CHECK(track.at("type") == "vca");
	const Json channel = withId(project.at("channels"), "id", track.at("channel"));
	CHECK(channel.at("format") == "none");
	CHECK(channel.at("output") == 0);
	CHECK(channel.at("pan") == 0.0);
	for (const Json& send : channel.at("sends"))
		CHECK(send.at("destination") == 0);
	// What a VCA channel has stays: the fader, mute and solo, and the volume's automation.
	CHECK(std::abs(channel.at("volume").get<double>() - (20.0 * std::log10(0.5))) < 1e-9);
	CHECK(channel.at("mute") == true);
	CHECK(channel.at("solo") == true);
	REQUIRE(project.at("automation").size() == 1);
	CHECK(project.at("automation")[0].at("target") == Json({{"type", "volume"}}));
	CHECK(project.at("automation")[0].at("track") == track.at("id"));
	// It saves and loads as GNUbase's own VCA tracks do.
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("channels") == project.at("channels"));
}

TEST_CASE("a DAWproject from another application is cut at the longest project", "[integration]")
{
	// Without GNUbase's entry the importer reads project.xml, which can hold any time and duration (#1906): an audio
	// clip of a missing file and a note clip, both 10^11 beats in, far past the longest project's 2^48 samples.
	const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<Project version="1.0">
  <Application name="Test" version="1"/>
  <Transport><Tempo unit="bpm" value="120" id="tempo"/></Transport>
  <Structure>
    <Track id="audio" name="Audio" contentType="audio">
      <Channel id="audioChannel" role="regular" audioChannels="1" destination="master"/>
    </Track>
    <Track id="keys" name="Keys" contentType="notes">
      <Channel id="keysChannel" role="regular" audioChannels="2" destination="master"/>
    </Track>
    <Track id="main" name="Main" contentType="audio notes">
      <Channel id="master" role="master" audioChannels="2"/>
    </Track>
  </Structure>
  <Arrangement id="arrangement">
    <Lanes timeUnit="beats" id="lanes">
      <Lanes track="audio" id="audioLanes">
        <Clips id="audioClips">
          <Clip time="100000000000" duration="100000000000" playStart="0" contentTimeUnit="seconds">
            <Audio channels="1" sampleRate="48000" duration="100000000000" id="longAudio">
              <File path="missing.wav" external="true"/>
            </Audio>
          </Clip>
        </Clips>
      </Lanes>
      <Lanes track="keys" id="keysLanes">
        <Clips id="keysClips">
          <Clip time="100000000000" duration="100000000000" playStart="0" name="Long">
            <Notes id="notes">
              <Note time="100000000000" duration="100000000000" key="60" vel="0.5" channel="0"/>
            </Notes>
          </Clip>
        </Clips>
      </Lanes>
    </Lanes>
  </Arrangement>
</Project>
)";
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "long.dawproject");
	writeZip(file, {{"project.xml", xml}});
	const Project project = loadDawProject(file, utf8(dir.path() / "media"), false);
	const int64_t longestTicks = longestProjectTicks(project);
	REQUIRE(project.media.size() == 1);
	CHECK(project.media.begin()->second.length == gnubase::time::g_maxPosition);
	REQUIRE(project.audioEvents.size() == 1);
	const AudioEvent& event = project.audioEvents.begin()->second;
	CHECK(event.position.value == longestTicks);
	CHECK(event.length == gnubase::time::g_maxPosition);
	REQUIRE(project.midiParts.size() == 1);
	const MidiPart& part = project.midiParts.begin()->second;
	CHECK(part.position.value == longestTicks);
	CHECK(part.length == longestTicks);
	REQUIRE(part.notes.size() == 1);
	CHECK(part.notes.begin()->second.position == longestTicks);
	CHECK(part.notes.begin()->second.length == longestTicks);
}

TEST_CASE("a project.xml changed by another application wins over GNUbase's entry", "[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 44100);
	Engine engine;
	Client client(engine);
	buildProject(client, audio);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	std::map<std::string, std::string> entries = readZip(file);
	std::string& xml = entries.at("project.xml");
	const size_t name = xml.find("name=\"Vocals\"");
	REQUIRE(name != std::string::npos);
	xml.replace(name, 13, "name=\"Lead\"");
	writeZip(file, entries);

	run(client, "project.load", {{"path", file}});
	CHECK(withId(run(client, "project.get").at("tracks"), "name", "Lead").at("type") == "audio");
}

TEST_CASE("unsafe and broken DAWproject files are refused", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);

	const std::string escaping = utf8(dir.path() / "escaping.dawproject");
	std::string xml = g_bitwigExample;
	const std::string inside = "audio/Drumfunk3 170bpm.wav";
	xml.replace(xml.find(inside), inside.size(), "../escaped.wav");
	writeZip(escaping, {{"project.xml", xml}, {"../escaped.wav", "data"}});
	CHECK_THAT(reject(client, "project.load", {{"path", escaping}, {"mediaFolder", utf8(dir.path() / "media")}}),
		ContainsSubstring("unsafe"));
	CHECK_FALSE(std::filesystem::exists(dir.path() / "escaped.wav"));

	const std::string text = utf8(dir.path() / "text.dawproject");
	writeZip(utf8(dir.path() / "empty.dawproject"), {{"readme.txt", "nothing"}});
	{
		const auto writer = AudioFileWriter::create(text, {});
		writer->close();
	}
	CHECK_THAT(reject(client, "project.load", {{"path", text}}), ContainsSubstring("not a DAWproject file"));
	CHECK_THAT(reject(client, "project.load", {{"path", utf8(dir.path() / "empty.dawproject")}}),
		ContainsSubstring("project.xml"));
	CHECK_THAT(reject(client, "project.load", {{"path", utf8(dir.path() / "missing.dawproject")}}),
		ContainsSubstring("missing.dawproject"));
}

TEST_CASE("embedded files with a rooted path are never extracted outside the media folder", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::string mediaFolder = utf8(dir.path() / "media");

	// A project of GNUbase's own, whose entry names its media files, freeze files and track pictures.
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 4410);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Vocals"}}), "track");
	const ObjectId media = idOf(run(client, "media.add", {{"path", audio}}), "media");
	const std::string saved = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", saved}});
	const std::map<std::string, std::string> own = readZip(saved);

	int cases = 0;
	for (const bool backslashes : {false, true})
	{
		// The file names its entry in project.xml, or in one of the lists of GNUbase's entry.
		for (const std::string list : {"project.xml", "media", "frozen", "pictures"})
		{
			// On Windows a path with a root directory but no drive is not absolute and has no root name, and the media
			// folder with it appended is that path on the folder's drive. The entry's name leads into a folder of this
			// case's own beside the media folder, so that a load which extracts it leaves nothing elsewhere.
			const std::filesystem::path outside = dir.path() / ("outside" + std::to_string(++cases));
			std::string rooted = "/" + (outside / "escaped.wav").relative_path().generic_u8string();
			if (backslashes)
				std::replace(rooted.begin(), rooted.end(), '/', '\\');
			CAPTURE(rooted, list);
			// Outside Windows a backslash is a character of a file name like any other: that path has no root there,
			// and its file goes into the media folder under that name.
			const bool hasRoot = std::filesystem::u8path(rooted).has_root_path();

			std::map<std::string, std::string> entries;
			if (list == "project.xml")
			{
				std::string xml = g_bitwigExample;
				const std::string inside = "audio/Drumfunk3 170bpm.wav";
				xml.replace(xml.find(inside), inside.size(), rooted);
				entries["project.xml"] = xml;
			}
			else
			{
				entries = own;
				Json extension = Json::parse(own.at("gnubase.json"));
				extension[list][std::to_string(list == "media" ? media : track)] = rooted;
				if (list == "frozen")
				{
					for (Json& each : extension.at("project").at("tracks"))
					{
						if (each.at("id") == track)
							each["frozen"] = {{"path", "freeze.wav"}, {"sampleRate", 44100.0}, {"channels", 1},
								{"length", 4410}, {"inserts", true}};
					}
				}
				entries["gnubase.json"] = extension.dump();
			}
			const std::string file = utf8(dir.path() / ("rooted" + std::to_string(cases) + ".dawproject"));
			writeZipWithRootedEntry(file, entries, rooted, "data");
			const Result result = client.call("project.load", {{"path", file}, {"mediaFolder", mediaFolder}});
			CHECK(!std::filesystem::exists(outside));
			if (!hasRoot)
				continue;
			if (list == "project.xml")
			{
				// Named by project.xml, the file is refused.
				CHECK(!result.ok());
				CHECK_THAT(result.error, ContainsSubstring("unsafe"));
			}
			else
			{
				// Named by GNUbase's entry, the entry isn't used: the project opens from its project.xml, with a
				// warning that says why.
				REQUIRE(result.ok());
				CHECK_THAT(result.value.at("warnings").dump(), ContainsSubstring("unsafe"));
			}
		}
	}
}

TEST_CASE(
	"fades and crossfades are fade times in project.xml and come back exactly from GNUbase's entry", "[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 44100.0, 1, 88200);
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId media = idOf(run(client, "media.add", {{"path", audio}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const auto add = [&](int64_t position, int64_t length)
	{
		return idOf(run(client, "audioEvent.add",
						{{"track", track}, {"clip", clip}, {"position", position}, {"length", length}}),
			"event");
	};
	const ObjectId a = add(0, 20000);
	const ObjectId b = add(15000, 20000); // overlaps a from 15000 / 48000 s to 20000 / 44100 s
	const ObjectId c = add(96000, 20000);
	run(client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"points", {{{"position", 0.5}, {"gain", 0.25}}}},
			{"outPoints", {{{"position", 0.25}, {"gain", 0.125}}}}, {"outInterpolation", "linear"}});
	run(client, "audioEvent.setFades",
		{{"event", c}, {"fadeIn", {{"length", 4410}, {"shape", "sCurve"}}},
			{"fadeOut",
				{{"length", 2205}, {"points", {{{"position", 0.375}, {"gain", 0.6}}}},
					{"interpolation", "dampedSpline"}}}});
	run(client, "clip.setFades", {{"clip", clip}, {"fadeIn", {{"length", 441}, {"shape", "exponential"}}}});
	// The volume curve is GNUbase-only too (#139).
	run(client, "audioEvent.setVolumeCurve",
		{{"event", c}, {"points", {{{"position", 1000}, {"volume", -12.5}, {"curve", 0.25}}, {{"position", 9000}}}}});
	run(client, "autoFades.set", {{"crossfades", true}, {"length", 3.0}});
	run(client, "autoFades.set", {{"track", track}, {"fadeIn", true}, {"crossfadeMode", "equalPower"}});
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});

	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	// Other applications read the fade times: the crossfade's as a fade out and a fade in.
	std::map<std::string, std::string> entries = readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	CHECK_THAT(entries.at("project.xml"), ContainsSubstring("fadeTimeUnit=\"seconds\""));
	const auto loaded = [&](const std::map<std::string, std::string>& zip)
	{
		const std::string other = utf8(dir.path() / "other.dawproject");
		writeZip(other, zip);
		run(client, "project.load", {{"path", other}});
		return run(client, "project.get").at("audioEvents");
	};
	const auto near = [](const Json& value, double expected)
	{
		INFO(value << " instead of about " << expected);
		CHECK(std::abs(value.get<double>() - expected) <= 1.0);
	};
	Json events = loaded(entries);
	REQUIRE(events.size() == 3);
	near(events[0].at("fadeIn").at("length"), 0.0);
	near(events[2].at("fadeIn").at("length"), 4410.0);
	near(events[2].at("fadeOut").at("length"), 2205.0);
	CHECK(events[2].at("fadeIn").at("shape") == "linear");
	// The fade out and fade in over the overlap come back as a crossfade over all of it, not as fades that would
	// leave the event behind cut off at full volume.
	CHECK(events[1].at("crossfade") ==
		Json{{"from", events[0].at("id")}, {"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"},
			{"length", 0}, {"outLength", 0}});
	CHECK(events[0].at("fadeOut").at("length") == 0);
	CHECK(events[1].at("fadeIn").at("length") == 0);

	// Fade times in beats, at 120 beats per minute.
	std::string& xml = entries.at("project.xml");
	for (size_t at = xml.find("fadeTimeUnit=\"seconds\""); at != std::string::npos;
		at = xml.find("fadeTimeUnit=\"seconds\"", at))
		xml.replace(at, 22, "fadeTimeUnit=\"beats\"");
	events = loaded(entries);
	near(events[2].at("fadeIn").at("length"), 2205.0);
	near(events[2].at("fadeOut").at("length"), 1102.5);
}

TEST_CASE("without GNUbase's entry, crossfades come back from the fade times of the events they join", "[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 48000.0, 1, 200000);
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId media = idOf(run(client, "media.add", {{"path", audio}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const auto add = [&](int64_t position, int64_t length)
	{
		return idOf(run(client, "audioEvent.add",
						{{"track", track}, {"clip", clip}, {"position", position}, {"length", length}}),
			"event");
	};
	// A crossfade over part of the overlap.
	const ObjectId a = add(0, 20000);
	const ObjectId b = add(15000, 20000);
	run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "custom"}, {"length", 2000}, {"outLength", 3000}});
	// A crossfade that rests since its events no longer overlap: they play their own fades.
	const ObjectId c = add(50000, 20000);
	const ObjectId d = add(60000, 20000);
	run(client, "crossfade.set", {{"from", c}, {"to", d}});
	run(client, "audioEvent.set", {{"event", d}, {"position", 75000}});
	run(client, "audioEvent.setFades", {{"event", c}, {"fadeOut", {{"length", 500}}}});
	run(client, "audioEvent.setFades", {{"event", d}, {"fadeIn", {{"length", 1000}}}});
	// Overlapping events of which only one fades there.
	const ObjectId e = add(100000, 20000);
	add(110000, 20000);
	run(client, "audioEvent.setFades", {{"event", e}, {"fadeOut", {{"length", 4000}}}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});

	std::map<std::string, std::string> entries = readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json events = run(client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 6);
	const auto near = [](const Json& value, double expected)
	{
		INFO(value << " instead of about " << expected);
		CHECK(std::abs(value.get<double>() - expected) <= 1.0);
	};
	const Json& crossfade = events[1].at("crossfade");
	REQUIRE(!crossfade.is_null());
	CHECK(crossfade.at("from") == events[0].at("id"));
	near(crossfade.at("length"), 2000.0);
	near(crossfade.at("outLength"), 3000.0);
	CHECK(events[0].at("fadeOut").at("length") == 0);
	CHECK(events[1].at("fadeIn").at("length") == 0);

	CHECK(events[3].at("crossfade").is_null());
	near(events[2].at("fadeOut").at("length"), 500.0);
	near(events[3].at("fadeIn").at("length"), 1000.0);

	CHECK(events[5].at("crossfade").is_null());
	near(events[4].at("fadeOut").at("length"), 4000.0);
}

TEST_CASE("crossfades are written no longer than the overlap they play over", "[integration]")
{
	const test::TempDir dir;
	const std::string audio = utf8(dir.path() / "take.wav");
	writeWav(audio, 48000.0, 1, 100000);
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId media = idOf(run(client, "media.add", {{"path", audio}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const auto add = [&](int64_t position, int64_t length)
	{
		return idOf(run(client, "audioEvent.add",
						{{"track", track}, {"clip", clip}, {"position", position}, {"length", length}}),
			"event");
	};
	const ObjectId a = add(0, 20000);
	const ObjectId b = add(15000, 20000);
	run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "custom"}, {"length", 4000}, {"outLength", 4500}});
	// The overlap shrinks to 1000 frames; the crossfade still plays, clamped to it.
	run(client, "audioEvent.set", {{"event", b}, {"position", 19000}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});

	pugi::xml_document xml;
	REQUIRE(xml.load_string(readZip(file).at("project.xml").c_str()));
	std::vector<double> fadeIns;
	std::vector<double> fadeOuts;
	for (const pugi::xpath_node& node : xml.select_nodes("//Clip[@fadeTimeUnit]"))
	{
		fadeIns.push_back(node.node().attribute("fadeInTime").as_double());
		fadeOuts.push_back(node.node().attribute("fadeOutTime").as_double());
	}
	REQUIRE(fadeIns.size() == 2);
	const double overlap = 1000.0 / 48000.0;
	CHECK(std::abs(fadeOuts[0] - overlap) < 1e-9);
	CHECK(std::abs(fadeIns[1] - overlap) < 1e-9);
	CHECK(fadeIns[0] == 0.0);
	CHECK(fadeOuts[1] == 0.0);
}

TEST_CASE("a clip inside another one has only its own fades", "[integration]")
{
	const test::TempDir dir;
	const std::string kick = utf8(dir.path() / "kick.wav");
	writeWav(kick, 48000.0, 1, 96000);
	writeWav(utf8(dir.path() / "loop.wav"), 44100.0, 2, 44100);
	std::string xml = g_richExample;
	const std::string outer = R"(name="Outer")";
	xml.replace(xml.find(outer), outer.size(), outer + R"( fadeTimeUnit="seconds" fadeInTime="0.1" fadeOutTime="0.2")");
	const std::string file = utf8(dir.path() / "rich.dawproject");
	writeZip(file, {{"project.xml", xml}, {"audio/kick.wav", fileText(kick)}});

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", file}, {"mediaFolder", utf8(dir.path() / "media")}});
	const Json project = run(client, "project.get");
	const Json kickTrack = withId(project.at("tracks"), "name", "Kick");
	const Json kickEvent = withId(project.at("audioEvents"), "track", kickTrack.at("id"));
	CHECK(kickEvent.at("fadeIn").at("length") == 0);
	CHECK(kickEvent.at("fadeOut").at("length") == 0);
}

TEST_CASE("instruments this build doesn't have are left out when a project loads", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"inputChannels", 0}, {"captureSeconds", 1}});
	const Json synth = run(client, "track.add", {{"type", "instrument"}, {"name", "Synth"}});
	const Json probe = run(client, "track.add", {{"type", "instrument"}, {"name", "Probe"}});
	const Json midi = run(client, "track.add", {{"type", "midi"}, {"name", "Lead"}});
	run(client, "channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", "testSynth"}});
	run(client, "channel.set", {{"channel", probe.at("channel").at("id")}, {"instrument", "noteProbe"}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// As if from a newer build or edited by hand: an unknown instrument, a generator that isn't one, and an
	// instrument on a MIDI track.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	const std::map<ObjectId, std::string> instruments = {{idOf(synth, "channel"), "futureSynth"},
		{idOf(probe, "channel"), "sine"}, {idOf(midi, "channel"), "testSynth"}};
	for (Json& channel : extension.at("project").at("channels"))
		channel["instrument"] = instruments.at(channel.at("id").get<ObjectId>());
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get");
	REQUIRE(loaded.at("channels").size() == 3);
	for (const Json& channel : loaded.at("channels"))
		CHECK(channel.at("instrument").get<std::string>().empty());
	CHECK(withId(loaded.at("tracks"), "name", "Synth").at("type") == "instrument");

	// The engine plays the project, and later commands change it.
	run(client, "track.add", {{"type", "audio"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 256}});
	CHECK(run(client, "project.get").at("tracks").size() == 4);
}

TEST_CASE("an instrument device on a track that doesn't play instruments is ignored", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::pair<const char*, const char*> tracks[] = {
		{"audio", "Audio"}, {"group", "Group"}, {"effect", "FX"}, {"instrument", "Instrument"}};
	for (const auto& [type, name] : tracks)
		run(client, "track.add", {{"type", type}, {"name", name}});
	const std::string file = utf8(dir.path() / "other.dawproject");
	run(client, "project.save", {{"path", file}});

	// Another application's file: an instrument-role device on each track, with GNUbase's entry gone.
	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	const pugi::xml_node structure = xml.child("Project").child("Structure");
	int index = 0;
	for (const auto& track : tracks)
	{
		pugi::xml_node channel = structure.find_child_by_attribute("Track", "name", track.second).child("Channel");
		pugi::xml_node device = channel.prepend_child("Devices").append_child("ClapPlugin");
		device.append_attribute("id") = ("d" + std::to_string(index++)).c_str();
		device.append_attribute("deviceID") = "com.example.instrument";
		device.append_attribute("deviceName") = "Instrument";
		device.append_attribute("deviceRole") = "instrument";
		device.append_attribute("loaded") = true;
	}
	std::ostringstream changed;
	xml.save(changed);
	entries["project.xml"] = changed.str();
	REQUIRE(entries.erase("gnubase.json") == 1);
	writeZip(file, entries);

	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get");
	for (const Json& channel : loaded.at("channels"))
	{
		const Json track = withId(loaded.at("tracks"), "id", channel.at("track").get<ObjectId>());
		if (track.at("name") == "Instrument")
			CHECK(channel.at("instrument") == "clap:com.example.instrument");
		else
			CHECK(channel.at("instrument").get<std::string>().empty());
	}
}

TEST_CASE("saving keeps the history, loading starts a new one", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	CHECK(run(client, "history.get").at("position") == 1);
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "history.get").at("steps").empty());
	CHECK(run(client, "project.get").at("tracks").size() == 1);
}

TEST_CASE("snap settings saved before #413 load with the time format of their grid type", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});

	// An entry as GNUbase wrote it before #413: a single grid type, no time format.
	std::map<std::string, std::string> entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	extension.at("project")["snap"] = {
		{"on", true}, {"type", "grid"}, {"grid", "quarterFrame"}, {"zeroCrossing", false}};
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	run(client, "project.load", {{"path", file}});
	const Json snap = run(client, "snap.get");
	CHECK(snap.at("on") == true);
	CHECK(snap.at("format") == "timecode");
	CHECK(snap.at("grid") == "quarterFrame");
	CHECK(snap.at("grids") ==
		Json{{"barsBeats", "bar"}, {"seconds", "100ms"}, {"timecode", "quarterFrame"}, {"samples", "100samples"},
			{"userFrames", "frame"}});
	// A newer build's names keep the defaults, the rest loads.
	extension.at("project")["snap"] = {{"on", true}, {"type", "wobble"}, {"format", "feetFrames"}, {"grid", "5ms"},
		{"grids", {{"seconds", "5ms"}, {"samples", "10samples"}, {"timecode", "bar"}, {"feetFrames", "1foot"}}},
		{"zeroCrossing", true}};
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "snap.get") ==
		Json{{"on", true}, {"type", "grid"}, {"format", "barsBeats"}, {"grid", "bar"},
			{"grids",
				{{"barsBeats", "bar"}, {"seconds", "100ms"}, {"timecode", "frame"}, {"samples", "10samples"},
					{"userFrames", "frame"}}},
			{"zeroCrossing", true}, {"clickPatternEmphasis", false}});

	// Older builds read the grid type in use.
	run(client, "snap.set", {{"format", "seconds"}});
	run(client, "project.save", {{"path", file}});
	Json saved = Json::parse(readZip(file).at("gnubase.json")).at("project").at("snap");
	CHECK(saved.at("grid") == "100ms");
	// The newer build's grid types are written back for it (#565), not a grid type of another format.
	CHECK(saved.at("grids") ==
		Json{{"barsBeats", "bar"}, {"seconds", "5ms"}, {"timecode", "frame"}, {"samples", "10samples"},
			{"userFrames", "frame"}, {"feetFrames", "1foot"}});
	CHECK(run(client, "project.get").at("snap").at("grids").at("seconds") == "100ms");
	// Until this build chooses one for that format.
	run(client, "snap.set", {{"grid", "1ms"}});
	run(client, "project.save", {{"path", file}});
	saved = Json::parse(readZip(file).at("gnubase.json")).at("project").at("snap");
	CHECK(saved.at("grids").at("seconds") == "1ms");
	CHECK(saved.at("grids").at("feetFrames") == "1foot");

	// Damaged settings leave out what is damaged, not the extension entry.
	extension.at("project")["snap"] = {{"on", 1}, {"format", "samples"}};
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "snap.get").at("format") == "samples");
	CHECK(run(client, "snap.get").at("on") == false);
	extension.at("project")["snap"] = 5;
	extension.at("project")["maxVolume"] = 12.0;
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("maxVolume") == 12.0);
}

TEST_CASE("mute, solo, solo defeat, listen, notes and disabled tracks are saved, mute and solo also in project.xml",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json muted = run(client, "track.add", {{"type", "audio"}, {"name", "Muted"}});
	const Json soloed = run(client, "track.add", {{"type", "group"}, {"name", "Soloed"}});
	const Json disabled = run(client, "track.add", {{"type", "midi"}, {"name", "Disabled"}});
	run(client, "channel.set",
		{{"channel", idOf(muted, "channel")}, {"mute", true}, {"notes", "Too loud"}, {"soloDefeat", true},
			{"listen", true}});
	run(client, "channel.set", {{"channel", idOf(soloed, "channel")}, {"solo", true}});
	run(client, "track.set", {{"track", idOf(disabled, "track")}, {"enabled", false}});
	// So is a single MIDI input port as a track's MIDI input (#641).
	run(client, "channel.set", {{"channel", idOf(disabled, "channel")}, {"midiInput", "dummy/in/Keys"}});
	const Json before = run(client, "project.get");
	CHECK(before.at("channels")[2].at("midiInput") == "dummy/in/Keys");
	CHECK(before.at("channels")[0].at("soloDefeat") == true);
	CHECK(before.at("channels")[0].at("listen") == true);
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	const pugi::xml_node structure = xml.child("Project").child("Structure");
	const auto trackNode = [&structure](const char* name)
	{ return structure.find_child_by_attribute("Track", "name", name); };
	CHECK(trackNode("Muted").child("Channel").child("Mute").attribute("value").as_bool());
	CHECK_FALSE(trackNode("Soloed").child("Channel").child("Mute").attribute("value").as_bool(true));
	CHECK(trackNode("Soloed").child("Channel").attribute("solo").as_bool());
	CHECK(std::string(trackNode("Muted").child("Channel").attribute("comment").as_string()) == "Too loud");
	CHECK_FALSE(trackNode("Soloed").child("Channel").attribute("comment"));
	CHECK_FALSE(trackNode("Disabled").attribute("loaded").as_bool(true));
	CHECK(trackNode("Muted").attribute("loaded").as_bool());

	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json loaded = run(client, "project.get");
	REQUIRE(loaded.at("tracks").size() == 3);
	CHECK(loaded.at("channels")[0].at("mute") == true);
	CHECK(loaded.at("channels")[1].at("solo") == true);
	CHECK(loaded.at("channels")[1].at("mute") == false);
	CHECK(loaded.at("channels")[0].at("notes") == "Too loud");
	CHECK(loaded.at("channels")[0].at("soloDefeat") == false); // GNUbase's own
	CHECK(loaded.at("channels")[0].at("listen") == false);
	CHECK(loaded.at("channels")[1].at("notes") == "");
	CHECK(loaded.at("tracks")[2].at("enabled") == false);
	CHECK(loaded.at("tracks")[0].at("enabled") == true);
}

TEST_CASE(
	"mute lanes are saved, also as BoolPoints in project.xml; plugin lanes only in GNUbase's entry", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	const Json midi = run(client, "track.add", {{"type", "midi"}, {"name", "MIDI"}});
	const ObjectId gain = idOf(
		run(client, "plugin.insert", {{"channel", idOf(audio, "channel")}, {"plugin", "builtin:gainPan"}}), "slot");
	const auto lane = [&client](const Json& track, const Json& target, const Json& points)
	{
		run(client, "automationPoint.add",
			{{"lane",
				 idOf(
					 run(client, "automationLane.add", {{"track", idOf(track, "track")}, {"target", target}}), "lane")},
				{"points", points}});
	};
	// 0, 1 and 2 beats.
	lane(audio, {{"type", "mute"}},
		{{{"position", 0}, {"value", 0.0}}, {{"position", 960}, {"value", 1.0}}, {{"position", 1920}, {"value", 0.0}}});
	lane(midi, {{"type", "mute"}}, {{{"position", 960}, {"value", 1.0}}});
	lane(audio, {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}},
		{{{"position", 0}, {"value", -6.0}}, {{"position", 960}, {"value", 0.0}}});
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("automation") == before.at("automation"));

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	size_t lanes = 0;
	size_t boolPoints = 0;
	for (const pugi::xpath_node& points : xml.select_nodes("//Points"))
	{
		++lanes;
		const std::string parameter = points.node().child("Target").attribute("parameter").as_string();
		const pugi::xml_node mute = xml.select_node(("//Mute[@id='" + parameter + "']").c_str()).node();
		CHECK(!mute.empty()); // the plugin's lane isn't there
		CHECK(points.node().child("RealPoint").empty());
		for (const pugi::xml_node point : points.node().children("BoolPoint"))
		{
			CHECK(!point.attribute("value").empty());
			++boolPoints;
		}
	}
	CHECK(lanes == 2);
	CHECK(boolPoints == 4);

	// From project.xml alone: the mute lanes, as steps.
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json loaded = run(client, "project.get");
	REQUIRE(loaded.at("automation").size() == 2);
	std::vector<std::vector<double>> values;
	for (const Json& read : loaded.at("automation"))
	{
		CHECK(read.at("target") == Json{{"type", "mute"}});
		values.emplace_back();
		for (const Json& point : read.at("points"))
		{
			CHECK(point.at("shape") == "step");
			values.back().push_back(point.at("value").get<double>());
		}
	}
	std::sort(values.begin(), values.end());
	CHECK(values == std::vector<std::vector<double>>{{0.0, 1.0, 0.0}, {1.0}});
}

TEST_CASE("sends are saved, with their destination, type, level and on also in project.xml", "[integration]")
{
	const bool bypass = GENERATE(false, true);
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	const Json reverb = run(client, "track.add", {{"type", "effect"}, {"name", "Reverb"}});
	const Json group = run(client, "track.add", {{"type", "group"}, {"name", "Group"}});
	run(client, "channel.set",
		{{"channel", idOf(audio, "channel")}, {"pan", -0.5}, {"panBypass", bypass},
			{"sends",
				{{{"send", 1}, {"destination", idOf(reverb, "channel")}, {"on", true}, {"level", -6.0}, {"pan", 0.25}},
					{{"send", 3}, {"destination", idOf(group, "channel")}, {"preFader", true}, {"level", -144.0},
						{"linkPan", true}}}}});
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	const pugi::xml_node sends = xml.child("Project")
									 .child("Structure")
									 .find_child_by_attribute("Track", "name", "Audio")
									 .child("Channel")
									 .child("Sends");
	size_t count = 0;
	for (const pugi::xml_node send : sends.children("Send"))
		count += send.empty() ? 0 : 1;
	REQUIRE(count == 2);
	const pugi::xml_node first = sends.child("Send");
	CHECK(std::string(first.attribute("type").as_string()) == "post");
	CHECK(std::abs(first.child("Volume").attribute("value").as_double() - std::pow(10.0, -6.0 / 20.0)) < 1e-9);
	CHECK(first.child("Enable").attribute("value").as_bool());
	CHECK(std::string(first.child("Pan").attribute("unit").as_string()) == "normalized");
	CHECK(first.child("Pan").attribute("min").as_double() == 0.0);
	CHECK(first.child("Pan").attribute("max").as_double() == 1.0);
	CHECK(first.child("Pan").attribute("value").as_double() == 0.625);
	CHECK(first.next_sibling("Send").child("Pan").attribute("value").as_double() == (bypass ? 0.5 : 0.25));
	CHECK(std::string(first.next_sibling("Send").attribute("type").as_string()) == "pre");

	// From project.xml alone the sends come one after the other, with the right destinations.
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json loaded = run(client, "project.get");
	REQUIRE(loaded.at("channels").size() == 3);
	const Json& loadedSends = loaded.at("channels")[0].at("sends");
	CHECK(loadedSends[0].at("destination") == loaded.at("channels")[1].at("id"));
	CHECK(loadedSends[0].at("on") == true);
	CHECK(std::abs(loadedSends[0].at("level").get<double>() + 6.0) < 1e-9);
	CHECK(loadedSends[0].at("preFader") == false);
	CHECK(loadedSends[0].at("pan") == 0.25);
	CHECK(loadedSends[0].at("linkPan") == false);
	CHECK(loadedSends[1].at("destination") == loaded.at("channels")[2].at("id"));
	CHECK(loadedSends[1].at("on") == false);
	CHECK(loadedSends[1].at("level") == -144.0);
	CHECK(loadedSends[1].at("preFader") == true);
	CHECK(loadedSends[1].at("pan") == (bypass ? 0.0 : -0.5));
	CHECK(loadedSends[1].at("linkPan") == false);
	CHECK(loadedSends[2].at("destination") == 0);
}

TEST_CASE("outputs into effect channels load from project.xml alone", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}}), "channel");
	const ObjectId reverb = idOf(run(client, "track.add", {{"type", "effect"}, {"name", "Reverb"}}), "channel");
	const ObjectId delay = idOf(run(client, "track.add", {{"type", "effect"}, {"name", "Delay"}}), "channel");
	run(client, "channel.set", {{"channel", audio}, {"output", reverb}});
	run(client, "channel.set", {{"channel", reverb}, {"output", delay}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	std::map<std::string, std::string> entries = readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);

	// An audio channel plays into an effect channel, which plays into another one.
	run(client, "project.load", {{"path", other}});
	const Json project = run(client, "project.get");
	const auto channel = [&project](const std::string& name)
	{
		const Json track = withId(project.at("tracks"), "name", name);
		return withId(project.at("channels"), "id", track.at("channel"));
	};
	CHECK(channel("Audio").at("output") == channel("Reverb").at("id"));
	CHECK(channel("Reverb").at("output") == channel("Delay").at("id"));
	CHECK(withId(project.at("busses"), "id", channel("Delay").at("output")).at("direction") == "output");
}

TEST_CASE(
	"loading clears sends to what can't take them and sends that close a loop, from either entry", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}}), "channel");
	const ObjectId other = idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Other"}}), "channel");
	const ObjectId first = idOf(run(client, "track.add", {{"type", "effect"}, {"name", "First"}}), "channel");
	const ObjectId second = idOf(run(client, "track.add", {{"type", "effect"}, {"name", "Second"}}), "channel");
	const ObjectId bus = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();
	Json toFirst = Json::array();
	for (int s = 1; s <= 4; ++s)
		toFirst.push_back({{"send", s}, {"destination", first}});
	run(client, "channel.set", {{"channel", audio}, {"sends", toFirst}});
	run(client, "channel.set", {{"channel", first}, {"sends", {{{"send", 1}, {"destination", second}}}}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	const std::map<std::string, std::string> saved = readZip(file);

	// Audio sends to an audio channel, a bus and nothing there; Second sends back to First.
	const auto check = [&client](const std::string& path)
	{
		run(client, "project.load", {{"path", path}});
		const Json project = run(client, "project.get");
		const auto sendsOf = [&project](const std::string& name)
		{
			for (const Json& track : project.at("tracks"))
				if (track.at("name") == name)
					for (const Json& channel : project.at("channels"))
						if (channel.at("id") == track.at("channel"))
							return channel.at("sends");
			return Json(); // no such track: the checks below fail
		};
		const Json audioSends = sendsOf("Audio");
		const Json firstSends = sendsOf("First");
		const Json secondSends = sendsOf("Second");
		CHECK(audioSends[0].at("destination") != 0);
		CHECK(audioSends[1].at("destination") == 0);
		CHECK(audioSends[2].at("destination") == 0);
		CHECK(audioSends[3].at("destination") == 0);
		// Of the two sends that make a loop, one loses its destination.
		CHECK((firstSends[0].at("destination") == 0) != (secondSends[0].at("destination") == 0));
		const Json graph = run(client, "graph.get");
		CHECK(graph.at("order").size() == graph.at("nodes").size());
	};

	// GNUbase's entry.
	std::map<std::string, std::string> entries = saved;
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& channel : extension.at("project").at("channels"))
	{
		if (channel.at("id") == audio)
		{
			channel.at("sends")[1]["destination"] = other;
			channel.at("sends")[2]["destination"] = bus;
			channel.at("sends")[3]["destination"] = 999999;
		}
		if (channel.at("id") == second)
			channel.at("sends")[0]["destination"] = first;
	}
	entries["gnubase.json"] = extension.dump();
	const std::string fromJson = utf8(dir.path() / "json.dawproject");
	writeZip(fromJson, entries);
	check(fromJson);

	// project.xml alone.
	entries = saved;
	REQUIRE(entries.erase("gnubase.json") == 1);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	const pugi::xml_node structure = xml.child("Project").child("Structure");
	const auto channelNamed = [&structure](const char* name)
	{ return structure.find_child_by_attribute("Track", "name", name).child("Channel"); };
	const pugi::xml_node audioChannel = channelNamed("Audio");
	pugi::xml_node send = audioChannel.child("Sends").child("Send").next_sibling("Send");
	send.attribute("destination") = channelNamed("Other").attribute("id").as_string();
	send = send.next_sibling("Send");
	send.attribute("destination") = audioChannel.attribute("destination").as_string(); // the main output
	send = send.next_sibling("Send");
	send.attribute("destination") = "nothing";
	const pugi::xml_node firstSends = channelNamed("First").child("Sends");
	REQUIRE(firstSends);
	const pugi::xml_node secondSends = channelNamed("Second").append_copy(firstSends);
	secondSends.child("Send").attribute("destination") = channelNamed("First").attribute("id").as_string();
	std::ostringstream text;
	xml.save(text);
	entries["project.xml"] = text.str();
	const std::string xmlOnly = utf8(dir.path() / "xml.dawproject");
	writeZip(xmlOnly, entries);
	check(xmlOnly);
}

TEST_CASE("track, event and part colors and the color set are saved; the colors also in project.xml", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}, {"color", "#102030"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const std::string wav = utf8(dir.path() / "tone.wav");
	writeWav(wav, 48000.0, 1, 48000);
	const ObjectId media = idOf(run(client, "media.add", {{"path", wav}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const ObjectId event =
		idOf(run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}}), "event");
	run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 7680}});
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1920}}), "part");
	run(client, "event.set", {{"events", {event, part}}, {"color", "#c08040"}});
	run(client, "project.set", {{"colors", {{{"name", "Mine"}, {"color", "#abcdef"}}}}});
	const Json before = run(client, "project.get");
	const std::string file = utf8(dir.path() / "colors.dawproject");
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	// project.xml has the track and clip colors; the color set and "follows its track" are GNUbase's.
	std::map<std::string, std::string> entries = readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json loaded = run(client, "project.get");
	CHECK(loaded.at("tracks")[0].at("color") == "#102030");
	REQUIRE(loaded.at("audioEvents").size() == 2);
	std::vector<Json> eventColors;
	for (const Json& item : loaded.at("audioEvents"))
	{
		eventColors.push_back(item.at("color"));
		// Their Clips are named like their file, the pool clip: no names of their own (#1313).
		CHECK(item.at("name") == "");
	}
	CHECK(std::count(eventColors.begin(), eventColors.end(), Json("#c08040")) == 1);
	CHECK(std::count_if(eventColors.begin(), eventColors.end(), [](const Json& c) { return c.is_null(); }) == 1);
	REQUIRE(loaded.at("midiParts").size() == 1);
	CHECK(loaded.at("midiParts")[0].at("color") == "#c08040");
	CHECK(loaded.at("colors").size() == 16); // the factory set
}

TEST_CASE("automation on linear tracks is written in seconds; numbers that aren't finite don't load", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json track = run(client, "track.add", {{"type", "audio"}, {"name", "Linear"}, {"timeBase", "linear"}});
	run(client, "channel.set", {{"channel", idOf(track, "channel")}, {"volume", -6.0}});
	const ObjectId lane = idOf(
		run(client, "automationLane.add", {{"track", idOf(track, "track")}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add", // 10 s, 12.5 s and 15 s
		{{"lane", lane},
			{"points",
				{{{"position", 480000}, {"value", -20.0}}, {{"position", 600000}, {"value", -10.0}},
					{{"position", 720000}, {"value", 0.0}, {"shape", "curve"}, {"curve", 0.5}},
					{{"position", 768000}, {"value", -3.0}}}}});
	const std::string file = utf8(dir.path() / "song.dawproject");
	run(client, "project.save", {{"path", file}});
	const std::map<std::string, std::string> saved = readZip(file);
	const std::string& xml = saved.at("project.xml");
	CHECK(xml.find("<RealPoint time=\"10\"") != std::string::npos);
	CHECK(xml.find("<RealPoint time=\"12.5\"") != std::string::npos);

	// A curve in GNUbase's entry that would overflow: the entry is refused and project.xml loads.
	{
		std::map<std::string, std::string> entries = saved;
		Json extension = Json::parse(entries.at("gnubase.json"));
		for (Json& point : extension.at("project").at("automation").at(0).at("points"))
			if (point.contains("curve"))
				point["curve"] = -200.0;
		entries["gnubase.json"] = extension.dump();
		writeZip(file, entries);
		run(client, "project.load", {{"path", file}});
		const Json loaded = run(client, "project.get");
		const Json& points = loaded.at("automation").at(0).at("points");
		CHECK(points.size() > 4); // the curve in straight pieces, from project.xml
		for (const Json& point : points)
			CHECK(!point.contains("curve"));
	}

	// project.xml alone, with "nan" and "inf" for the channel's volume and pan and in the first two points.
	{
		std::map<std::string, std::string> entries = saved;
		entries.erase("gnubase.json");
		std::string& text = entries.at("project.xml");
		// Replaces the attribute's value in the nth element of the name.
		const auto replaceValue =
			[&text](const std::string& element, int nth, const std::string& attribute, const char* value)
		{
			size_t start = text.find("<" + element + " ");
			for (int i = 0; i < nth; ++i)
				start = text.find("<" + element + " ", start + 1);
			REQUIRE(start != std::string::npos);
			const size_t from = text.find(attribute + "=\"", start) + attribute.size() + 2;
			text.replace(from, text.find('"', from) - from, value);
		};
		replaceValue("Volume", 0, "value", "nan");
		replaceValue("Pan", 0, "value", "inf");
		replaceValue("RealPoint", 0, "time", "inf");
		replaceValue("RealPoint", 1, "value", "-nan");
		writeZip(file, entries);
		run(client, "project.load", {{"path", file}});
		const Json loaded = run(client, "project.get");
		const Json channel =
			withId(loaded.at("channels"), "id", withId(loaded.at("tracks"), "name", "Linear").at("channel"));
		CHECK(channel.at("volume") == 0.0); // the default: unity gain
		CHECK(channel.at("pan") == 0.0);
		const Json& points = loaded.at("automation").at(0).at("points");
		REQUIRE(!points.empty());
		CHECK(std::abs(points[0].at("value").get<double>()) < 1e-9); // the point at 15 s, 0 dB
		for (const Json& point : points)
			CHECK(std::isfinite(point.at("value").get<double>()));
	}
}

TEST_CASE("built-in plugins in slots are devices in project.xml, and come back from it", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	const ObjectId channel = idOf(audio, "channel");
	const ObjectId gain =
		idOf(run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}), "slot");
	run(client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}}, {"value", -3.0}});
	run(client, "plugin.set", {{"slot", gain}, {"bypass", true}});
	const ObjectId eq = idOf(run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}}), "slot");
	run(client, "plugin.set", {{"slot", eq}, {"active", false}});
	const std::string file = utf8(dir.path() / "slots.dawproject");
	run(client, "project.save", {{"path", file}});

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	pugi::xml_node devices = xml.child("Project")
								 .child("Structure")
								 .find_child_by_attribute("Track", "name", "Audio")
								 .child("Channel")
								 .child("Devices");
	CHECK(devices == devices.parent().first_child()); // a Channel's first element
	const pugi::xml_node first = devices.child("BuiltinDevice");
	CHECK(std::string(first.attribute("deviceID").as_string()) == "builtin:gainPan");
	CHECK(std::string(first.attribute("deviceRole").as_string()) == "audioFX");
	CHECK(first.attribute("loaded").as_bool());
	CHECK(!first.child("Enabled").attribute("value").as_bool(true));
	const pugi::xml_node parameter = first.child("Parameters").child("RealParameter");
	CHECK(parameter.attribute("parameterID").as_uint(99) == 0);
	CHECK(parameter.attribute("value").as_double() == -3.0);
	CHECK(std::string(parameter.attribute("unit").as_string()) == "decibel"); // required by the format
	for (const pugi::xml_node device : devices.children())
		for (const pugi::xml_node real : device.child("Parameters").children("RealParameter"))
			CHECK(!std::string(real.attribute("unit").as_string()).empty());
	CHECK(!first.next_sibling("BuiltinDevice").attribute("loaded").as_bool(true));

	// Another application's file: a built-in device this build doesn't have is left out, a plugin of another format is
	// kept with its id, values stop at their parameter's range, and a channel takes at most 16.
	pugi::xml_node unknown = devices.append_child("BuiltinDevice");
	unknown.append_attribute("deviceID") = "builtin:nothing";
	devices.append_child("Vst3Plugin").append_attribute("deviceID") = "0123456789ABCDEF0123456789ABCDEF";
	pugi::xml_node instrument = devices.append_child("ClapPlugin");
	instrument.append_attribute("deviceID") = "com.example.instrument";
	instrument.append_attribute("deviceRole") = "instrument"; // an instrument of another format isn't a slot
	for (int i = 0; i < 20; ++i)
	{
		pugi::xml_node extra = devices.append_child("BuiltinDevice");
		extra.append_attribute("deviceID") = "builtin:gainPan";
		pugi::xml_node real = extra.append_child("Parameters").append_child("RealParameter");
		real.append_attribute("parameterID") = 0;
		real.append_attribute("value") = 1000.0;
	}
	std::ostringstream changed;
	xml.save(changed);
	entries["project.xml"] = changed.str();
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	const Json loaded = run(client, "project.get");
	const Json slots = run(client, "plugin.list", {{"channel", loaded.at("channels")[0].at("id")}}).at("slots");
	REQUIRE(slots.size() == 16);
	CHECK(slots[0].at("plugin") == "builtin:gainPan");
	CHECK(slots[0].at("name") == "Gain and pan");
	CHECK(slots[0].at("bypass") == true);
	CHECK(slots[0].at("parameters") == Json::array({{{"parameter", 0}, {"value", -3.0}}}));
	CHECK(slots[1].at("plugin") == "builtin:eq");
	CHECK(slots[1].at("active") == false);
	// A plugin of another format is kept, with its id, so that its state and its automation survive a load.
	CHECK(slots[2].at("plugin") == "vst3:0123456789ABCDEF0123456789ABCDEF");
	CHECK(slots[3].at("parameters") == Json::array({{{"parameter", 0}, {"value", 12.0}}}));
}

// The test plugins are left out where they are not built (the macOS UI tests).
#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("plugin states are state files in the DAWproject container and come back bit for bit", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	const std::string first = utf8(dir.path() / "first.dawproject");
	run(client, "project.save", {{"path", first}});

	// A built-in plugin's state, and the state of the state blob test plugin in this process and through a host
	// process in every hosting mode.
	LocalHost host;
	std::unique_ptr<gnubase::plugin::Plugin> builtin = processors::BuiltinFactory(2).create("builtin:eq", host);
	REQUIRE(builtin != nullptr);
	REQUIRE(builtin->init());
	const std::vector<uint8_t> builtinState = savedState(*builtin);
	const std::vector<uint8_t> testState = testPluginState();
	std::vector<std::vector<uint8_t>> hosted;
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		plugins::HostManager manager;
		manager.setExecutable(GNUBASE_PLUGINHOST);
		manager.setMode(mode).get();
		std::unique_ptr<gnubase::plugin::remote::RemotePlugin> remote =
			manager.create({"test:stateblob", "", "GNUbase"});
		REQUIRE(remote != nullptr);
		REQUIRE(remote->init());
		const std::vector<uint8_t> state = savedState(*remote);
		CHECK(state == testState); // the same plugin has the same state however it is hosted
		hosted.push_back(state);
	}

	// A project.xml that another application wrote: a built-in device and plugins of other formats, each with its
	// state file in the container, and one plugin this build doesn't have. GNUbase's entry is gone, so the project is
	// read from project.xml alone.
	struct Device
	{
		std::string element;
		std::string deviceId;
		std::string extension;
		std::vector<uint8_t> state;
	};
	const std::vector<Device> expected = {
		{"BuiltinDevice", "builtin:eq", ".state", builtinState},
		{"Vst3Plugin", "0123456789ABCDEF0123456789ABCDEF", ".vstpreset", testState},
		{"ClapPlugin", "org.gnubase.test.stateblob", ".clap-preset", hosted[0]},
		{"ClapPlugin", "org.gnubase.test.stateblob", ".clap-preset", hosted[1]},
		{"ClapPlugin", "org.gnubase.test.stateblob", ".clap-preset", hosted[2]},
		{"ClapPlugin", "org.gnubase.test.stateblob", ".clap-preset", hosted[3]},
		{"ClapPlugin", "com.example.unknown", ".clap-preset", testState},
	};

	std::map<std::string, std::string> entries = readZip(first);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	pugi::xml_node channel =
		xml.child("Project").child("Structure").find_child_by_attribute("Track", "name", "Audio").child("Channel");
	pugi::xml_node devices = channel.prepend_child("Devices");
	for (size_t i = 0; i < expected.size(); ++i)
	{
		const Device& device = expected[i];
		pugi::xml_node node = devices.append_child(device.element.c_str());
		node.append_attribute("id") = ("d" + std::to_string(i)).c_str();
		node.append_attribute("name") = "Device";
		node.append_attribute("deviceID") = device.deviceId.c_str();
		node.append_attribute("deviceName") = ("Device " + std::to_string(i)).c_str();
		node.append_attribute("deviceRole") = "audioFX";
		node.append_attribute("loaded") = true;
		node.append_child("Parameters");
		pugi::xml_node enabled = node.append_child("Enabled");
		enabled.append_attribute("id") = ("e" + std::to_string(i)).c_str();
		enabled.append_attribute("value") = true;
		const std::string path = "plugins/" + std::to_string(i) + device.extension;
		node.append_child("State").append_attribute("path") = path.c_str();
		entries[path] = std::string(device.state.begin(), device.state.end());
	}
	std::ostringstream changed;
	xml.save(changed);
	entries["project.xml"] = changed.str();
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string crafted = utf8(dir.path() / "crafted.dawproject");
	writeZip(crafted, entries);

	// The plugins of other formats are slots, even the one this build doesn't have, with what the file says.
	run(client, "project.load", {{"path", crafted}});
	const Json project = run(client, "project.get");
	const Json list = run(client, "plugin.list", {{"channel", project.at("channels")[0].at("id")}});
	REQUIRE(list.at("slots").size() == expected.size());
	REQUIRE(project.at("slots").size() == expected.size());
	for (const Json& slot : project.at("slots"))
		CHECK(slot.contains("state"));
	for (size_t i = 0; i < expected.size(); ++i)
	{
		std::string prefix;
		if (expected[i].element == "Vst3Plugin")
			prefix = "vst3:";
		else if (expected[i].element == "ClapPlugin")
			prefix = "clap:";
		CHECK(list.at("slots")[i].at("plugin") == prefix + expected[i].deviceId);
	}

	// Saving again writes each state as a file that project.xml refers to, byte for byte as it came in.
	const auto saved = [&](const std::string& name)
	{
		const std::string file = utf8(dir.path() / name);
		run(client, "project.save", {{"path", file}});
		std::map<std::string, std::string> written = readZip(file);
		pugi::xml_document document;
		REQUIRE(document.load_string(written.at("project.xml").c_str()));
		const pugi::xml_node savedDevices = document.child("Project")
												.child("Structure")
												.find_child_by_attribute("Track", "name", "Audio")
												.child("Channel")
												.child("Devices");
		REQUIRE(savedDevices.child("BuiltinDevice") != pugi::xml_node());
		size_t index = 0;
		for (const pugi::xml_node node : savedDevices.children())
		{
			REQUIRE(index < expected.size());
			INFO("device " << index);
			CHECK(std::string(node.name()) == expected[index].element);
			CHECK(std::string(node.attribute("deviceID").as_string()) == expected[index].deviceId);
			CHECK(std::string(node.attribute("deviceRole").as_string()) == "audioFX");
			const std::string path = node.child("State").attribute("path").as_string();
			CHECK(path.rfind("plugins/", 0) == 0);
			CHECK(path.size() >= expected[index].extension.size());
			CHECK(path.compare(path.size() - expected[index].extension.size(), expected[index].extension.size(),
					  expected[index].extension) == 0);
			const auto entry = written.find(path);
			REQUIRE(entry != written.end());
			CHECK(std::vector<uint8_t>(entry->second.begin(), entry->second.end()) == expected[index].state);
			++index;
		}
		CHECK(index == expected.size());
		return written;
	};
	const std::map<std::string, std::string> written = saved("saved.dawproject");

	// And a file saved this way with GNUbase's entry gone reads back the same states.
	std::map<std::string, std::string> fallback = written;
	REQUIRE(fallback.erase("gnubase.json") == 1);
	const std::string again = utf8(dir.path() / "again.dawproject");
	writeZip(again, fallback);
	run(client, "project.load", {{"path", again}});
	saved("resaved.dawproject");
}
#endif

TEST_CASE("an external plugin state file is read only from inside the project's folder", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	std::filesystem::create_directories(dir.path() / "project");
	const std::string file = utf8(dir.path() / "project" / "first.dawproject");
	run(client, "project.save", {{"path", file}});

	// A state file next to the project, and two outside its folder: one by absolute path, one through "..".
	const auto writeFile = [](const std::filesystem::path& path, const std::string& content)
	{
		std::ofstream out(path, std::ios::binary);
		out << content;
	};
	writeFile(dir.path() / "project" / "inside.clap-preset", "inside");
	writeFile(dir.path() / "secret.bin", "secret");
	const std::vector<std::string> paths = {"inside.clap-preset", utf8(dir.path() / "secret.bin"), "../secret.bin"};

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	pugi::xml_node devices = xml.child("Project")
								 .child("Structure")
								 .find_child_by_attribute("Track", "name", "Audio")
								 .child("Channel")
								 .prepend_child("Devices");
	for (size_t i = 0; i < paths.size(); ++i)
	{
		pugi::xml_node node = devices.append_child("ClapPlugin");
		node.append_attribute("id") = ("d" + std::to_string(i)).c_str();
		node.append_attribute("deviceID") = "com.example.unknown";
		node.append_attribute("deviceName") = "Unknown";
		node.append_attribute("deviceRole") = "audioFX";
		pugi::xml_node state = node.append_child("State");
		state.append_attribute("path") = paths[i].c_str();
		state.append_attribute("external") = true;
	}
	std::ostringstream changed;
	xml.save(changed);
	entries["project.xml"] = changed.str();
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string crafted = utf8(dir.path() / "project" / "crafted.dawproject");
	writeZip(crafted, entries);

	// Every plugin is a slot, but only the one inside the folder has a state; the others have none, as for a
	// missing file.
	run(client, "project.load", {{"path", crafted}});
	const Json slots = run(client, "project.get").at("slots");
	REQUIRE(slots.size() == paths.size());
	CHECK(slots[0].value("state", "") == "aW5zaWRl"); // "inside" in base64
	CHECK_FALSE(slots[1].contains("state"));
	CHECK_FALSE(slots[2].contains("state"));
}

TEST_CASE("every built-in plugin parameter is saved with a unit DAWproject allows, and comes back", "[integration]")
{
	// The values of the Unit type in DAWproject's schema, and the one each unit of a built-in parameter becomes.
	const std::set<std::string> allowed = {
		"linear", "normalized", "percent", "decibel", "hertz", "semitones", "seconds", "beats", "bpm"};
	const std::map<std::string, std::string> expected = {{"dB", "decibel"}, {"Hz", "hertz"}, {"s", "seconds"},
		{"%", "percent"}, {"ms", "linear"}, {"°", "linear"}, {"", "linear"}};

	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	// Every parameter of every built-in effect set away from its default: a slot saves only the values set on it.
	std::map<std::string, std::map<uint32_t, double>> set; // by plugin
	std::map<std::string, std::map<uint32_t, std::string>> units;
	const Json processors = run(client, "processor.list").at("processors");
	for (const Json& processor : processors)
	{
		if (processor.at("instrument").get<bool>())
			continue;
		const std::string plugin = "builtin:" + processor.at("id").get<std::string>();
		const ObjectId channel = idOf(run(client, "track.add", {{"type", "audio"}, {"name", plugin}}), "channel");
		const ObjectId slot = idOf(run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}), "slot");
		set[plugin] = {}; // also without parameters
		for (const Json& parameter : processor.at("parameters"))
		{
			const auto id = parameter.at("id").get<uint32_t>();
			const auto maximum = parameter.at("maximum").get<double>();
			const double value =
				parameter.at("default").get<double>() != maximum ? maximum : parameter.at("minimum").get<double>();
			run(client, "parameter.set",
				{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", id}}},
					{"value", value}});
			set[plugin][id] = value;
			units[plugin][id] = parameter.at("unit").get<std::string>();
		}
	}
	const std::string file = utf8(dir.path() / "units.dawproject");
	run(client, "project.save", {{"path", file}});

	std::map<std::string, std::string> entries = readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	std::set<std::string> written;
	size_t parameters = 0;
	for (const pugi::xml_node track : xml.child("Project").child("Structure").children("Track"))
		for (const pugi::xml_node device : track.child("Channel").child("Devices").children("BuiltinDevice"))
		{
			const std::string plugin = device.attribute("deviceID").as_string();
			INFO(plugin);
			REQUIRE(set.count(plugin) == 1);
			for (const pugi::xml_node real : device.child("Parameters").children("RealParameter"))
			{
				const auto id = real.attribute("parameterID").as_uint();
				const std::string unit = real.attribute("unit").as_string();
				INFO("parameter " << id << ": " << units[plugin][id] << " as " << unit);
				CHECK(allowed.count(unit) == 1);
				REQUIRE(expected.count(units[plugin][id]) == 1); // a new unit needs its DAWproject unit
				CHECK(unit == expected.at(units[plugin][id]));
				CHECK(real.attribute("value").as_double() == set[plugin][id]);
				written.insert(unit);
				++parameters;
			}
		}
	size_t count = 0;
	for (const auto& [plugin, values] : set)
		count += values.size();
	CHECK(parameters == count);
	for (const char* unit : {"decibel", "hertz", "seconds", "percent", "linear"})
		CHECK(written.count(unit) == 1);

	// From project.xml alone, as another application's file: every value comes back.
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = utf8(dir.path() / "other.dawproject");
	writeZip(other, entries);
	run(client, "project.load", {{"path", other}});
	size_t slots = 0;
	const Json channels = run(client, "project.get").at("channels");
	for (const Json& channel : channels)
	{
		const Json list = run(client, "plugin.list", {{"channel", channel.at("id")}}).at("slots");
		for (const Json& slot : list)
		{
			const std::string plugin = slot.at("plugin").get<std::string>();
			INFO(plugin);
			std::map<uint32_t, double> loaded;
			for (const Json& parameter : slot.at("parameters"))
				loaded[parameter.at("parameter").get<uint32_t>()] = parameter.at("value").get<double>();
			CHECK(loaded == set[plugin]);
			++slots;
		}
	}
	CHECK(slots == set.size());
}

TEST_CASE("audio send automation survives the DAWproject XML fallback", "[integration][send-automation]")
{
	const std::string type = GENERATE("sendLevel", "sendOn");
	const double first = type == "sendLevel" ? -12.0 : 0.0;
	const double last = type == "sendLevel" ? -3.0 : 1.0;
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	const Json effect = run(client, "track.add", {{"type", "effect"}}).at("channel").at("id");
	run(client, "channel.set",
		{{"channel", audio.at("channel").at("id")},
			{"sends", {{{"send", 16}, {"destination", effect}, {"on", true}}}}});
	const Json lane = run(client, "automationLane.add",
		{{"track", audio.at("track").at("id")}, {"target", {{"type", type}, {"number", 16}}}})
						  .at("lane")
						  .at("id");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", first}, {"shape", "linear"}},
					{{"position", 960}, {"value", last}, {"shape", "step"}}}}});
	const test::TempDir dir;
	const std::string path = (dir.path() / "send-curve.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	auto entries = readZip(path);
	REQUIRE(entries.erase("gnubase.json") == 1);
	writeZip(path, entries);
	run(client, "project.load", {{"path", path}});
	const Json automation = run(client, "project.get").at("automation");
	REQUIRE(automation.size() == 1);
	// XML packs configured sends into consecutive slots; the curve follows the send's Volume parameter.
	CHECK(automation.at(0).at("target") == Json{{"type", type}, {"number", 1}});
	const Json& points = automation.at(0).at("points");
	REQUIRE(points.size() == 2);
	CHECK(std::abs(points.at(0).at("value").get<double>() - first) < 1e-9);
	CHECK(std::abs(points.at(1).at("value").get<double>() - last) < 1e-9);
}

TEST_CASE("sixteen sends round trip, and a project from before them loads unchanged", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"name", "Audio"}});
	const Json reverb = run(client, "track.add", {{"type", "effect"}, {"name", "Reverb"}});
	const Json delay = run(client, "track.add", {{"type", "effect"}, {"name", "Delay"}});
	run(client, "channel.set",
		{{"channel", idOf(audio, "channel")},
			{"sends",
				{{{"send", 1}, {"destination", idOf(reverb, "channel")}, {"on", true}, {"level", -6.0}},
					{{"send", 9}, {"destination", idOf(delay, "channel")}, {"on", true}, {"level", -9.0}},
					{{"send", 16}, {"destination", idOf(reverb, "channel")}, {"preFader", true}, {"level", -12.0}}}}});
	const Json before = run(client, "project.get");
	REQUIRE(before.at("channels")[0].at("sends").size() == 16);
	const std::string file = utf8(dir.path() / "sixteen.dawproject");
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == before);

	// From project.xml alone the three sends with a destination come one after the other.
	std::map<std::string, std::string> entries = readZip(file);
	const std::string extension = entries.at("gnubase.json");
	REQUIRE(entries.erase("gnubase.json") == 1);
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	const Json fromXml = run(client, "project.get").at("channels")[0].at("sends");
	CHECK(fromXml.size() == 16);
	CHECK(fromXml[2].at("preFader") == true);
	CHECK(fromXml[3].at("destination") == 0);

	// A file from before the sends went from 8 to 16 has 8 in its entry: they load as they were, the rest are empty.
	Json old = Json::parse(extension);
	for (Json& channel : old.at("project").at("channels"))
		if (channel.contains("sends") && channel.at("sends").size() == 16)
			channel["sends"].erase(channel.at("sends").begin() + 8, channel.at("sends").end());
	entries["gnubase.json"] = old.dump();
	writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get").at("channels")[0].at("sends");
	REQUIRE(loaded.size() == 16);
	CHECK(loaded[0] == before.at("channels")[0].at("sends")[0]);
	for (size_t s = 8; s < 16; ++s)
		CHECK(loaded[s].at("destination") == 0);

	// With all 8 panners linked to the channel's, the 8 new ones are too, so the Link button stays lit; one panner of
	// its own keeps the new ones of their own.
	for (const bool allLinked : {true, false})
	{
		for (Json& channel : old.at("project").at("channels"))
			if (channel.contains("sends") && channel.at("sends").size() == 8)
				for (size_t s = 0; s < 8; ++s)
					channel["sends"][s]["linkPan"] = allLinked || s != 3;
		entries["gnubase.json"] = old.dump();
		writeZip(file, entries);
		run(client, "project.load", {{"path", file}});
		const Json sends = run(client, "project.get").at("channels")[0].at("sends");
		for (size_t s = 0; s < 16; ++s)
			CHECK(sends[s].at("linkPan") == (s < 8 ? allLinked || s != 3 : allLinked));
	}
}

TEST_CASE("a project with automation lanes their tracks lack loads without them and keeps the rest", "[integration]")
{
	// What Write Automation wrote before #2954: a VCA track's mute, and a hosted instrument's parameter as a plugin
	// lane, whose slot is the channel's id.
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "lanes.dawproject");
	Engine engine;
	Client client(engine);
	const Json vca = run(client, "track.add", {{"type", "vca"}});
	const Json instrument = run(client, "track.add", {{"type", "instrument"}});
	run(client, "track.set", {{"track", idOf(vca, "track")}, {"writeAutomation", true}}); // only GNUbase's entry has it
	run(client, "automationLane.add", {{"track", idOf(vca, "track")}, {"target", {{"type", "volume"}}}});
	const Json expected = run(client, "project.get");
	run(client, "project.save", {{"path", file}});
	auto entries = readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& lanes = extension.at("project").at("automation");
	REQUIRE(lanes.size() == 1);
	Json mute = lanes.at(0);
	mute["id"] = 9001;
	mute["target"] = {{"type", "mute"}};
	Json plugin = lanes.at(0);
	plugin["id"] = 9002;
	plugin["track"] = idOf(instrument, "track");
	plugin["target"] = {{"type", "plugin"}, {"slot", idOf(instrument, "channel")}, {"parameter", 1}};
	lanes.push_back(mute);
	lanes.push_back(plugin);
	entries["gnubase.json"] = extension.dump();
	writeZip(file, entries);

	const Json warnings = run(client, "project.load", {{"path", file}}).at("warnings");
	REQUIRE(warnings.size() == 2);
	CHECK_THAT(warnings.at(0).get<std::string>(), ContainsSubstring("automation lane 9001 was dropped"));
	CHECK_THAT(warnings.at(1).get<std::string>(), ContainsSubstring("automation lane 9002 was dropped"));
	CHECK(run(client, "project.get") == expected);
}

TEST_CASE("a project file keeps no head-locked source that is gone, has no audio or makes a loop", "[integration]")
{
	// A load takes the decoder's side-chain source only where it can play it (#190, pp. 861, 865): a file from
	// another project or one written by hand may name a channel that isn't there, a MIDI channel, or one whose
	// audio comes back from the channel that decodes.
	const test::TempDir dir;
	const std::string file = utf8(dir.path() / "headlocked.dawproject");
	Engine engine;
	Client client(engine);
	const ObjectId room =
		idOf(run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}}), "bus");
	const ObjectId group =
		idOf(run(client, "track.add", {{"type", "group"}, {"name", "Ambi"}, {"format", "1OA"}}), "channel");
	const ObjectId inner =
		idOf(run(client, "track.add", {{"type", "group"}, {"name", "Inner"}, {"format", "1OA"}}), "channel");
	const ObjectId music = idOf(run(client, "track.add", {{"type", "audio"}, {"name", "Music"}}), "channel");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "channel");
	// Inner receives the channel that decodes, so sending Inner into its decoder's side-chain would make a loop.
	run(client, "channel.set", {{"channel", inner}, {"output", room}});
	run(client, "channel.set", {{"channel", group}, {"output", inner}});
	run(client, "channel.set", {{"channel", group}, {"decoderSideChain", music}});
	run(client, "project.save", {{"path", file}});
	auto entries = readZip(file);

	// The source the file names plays, so it stays: the project it went into can make nothing of it, but this one
	// still has the channel.
	run(client, "project.load", {{"path", file}});
	CHECK(decoderSideChainOf(run(client, "project.get"), group) == music);

	for (const ObjectId source : {ObjectId{999999}, midi, inner})
	{
		INFO("source " << source);
		Json extension = Json::parse(entries.at("gnubase.json"));
		for (Json& channel : extension.at("project").at("channels"))
			if (channel.at("id") == group)
				channel["decoderSideChain"] = source;
		entries["gnubase.json"] = extension.dump();
		writeZip(file, entries);
		run(client, "project.load", {{"path", file}});
		const Json loaded = run(client, "project.get");
		CHECK(decoderSideChainOf(loaded, group) == 0);
	}
}
