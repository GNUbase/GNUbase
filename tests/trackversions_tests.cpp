// SPDX-License-Identifier: GPL-3.0-or-later
// Track versions (#165, reference manual pp. 230-237): trackVersion.add, .duplicate, .set, .remove, .activate and
// .assignCommonId switch a track between sets of events and parts. docs/features/track-versions.md describes them.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <variant>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;

	// Frame f of the ramp file is (f + 1) / 65536: exact in float, so each event is told apart sample by sample.
	float ramp(int64_t frame)
	{
		return static_cast<float>(frame + 1) / 65536.0f;
	}

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		int64_t track(const char* type, const char* timeBase = "linear")
		{
			return call("track.add", {{"type", type}, {"timeBase", timeBase}}).at("track").at("id").get<int64_t>();
		}

		// A clip of a ramp file, 5000 frames at 48 kHz.
		int64_t clip()
		{
			gnubase::test::Audio audio;
			audio.sampleRate = 48000;
			for (int64_t frame = 0; frame < 5000; ++frame)
				audio.samples.push_back(ramp(frame));
			const std::filesystem::path file = dir.path() / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			const Json media = call("media.add", {{"path", file.u8string()}}).at("media");
			return call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
		}

		int64_t event(int64_t onTrack, int64_t ofClip, int64_t position, int64_t offset, int64_t length)
		{
			return call("audioEvent.add",
				{{"track", onTrack}, {"clip", ofClip}, {"position", position}, {"offset", offset}, {"length", length}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		Json trackJson(int64_t id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at("tracks"))
				if (item.at("id") == id)
					return item;
			FAIL("no track " << id);
		}

		// The ids of the project's objects of a kind on a track.
		std::vector<int64_t> on(const char* kind, int64_t onTrack)
		{
			std::vector<int64_t> ids;
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("track") == onTrack)
					ids.push_back(item.at("id").get<int64_t>());
			return ids;
		}

		std::vector<std::string> names(int64_t id)
		{
			std::vector<std::string> result;
			const Json track = trackJson(id);
			for (const Json& version : track.at("versions"))
				result.push_back(version.at("name").get<std::string>());
			return result;
		}

		// The ids of the parts of the midiPart.changed events since the last call, in order.
		std::vector<int64_t> changedParts()
		{
			std::vector<int64_t> ids;
			while (const auto message = client.poll())
				if (const auto* event = std::get_if<gnubase::engine::Event>(&*message);
					event != nullptr && event->name == "midiPart.changed")
					ids.push_back(event->data.at("part").at("id").get<int64_t>());
			return ids;
		}

		Json part(int64_t id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at("midiParts"))
				if (item.at("id") == id)
					return item;
			FAIL("no MIDI part " << id);
		}

		// A MIDI part with one note in it.
		int64_t midiPart(int64_t onTrack, int64_t position)
		{
			const Json added =
				call("midiPart.add", {{"track", onTrack}, {"position", position}, {"length", 4 * g_quarter}})
					.at("part");
			call("note.add",
				{{"part", added.at("id")},
					{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
			return added.at("id").get<int64_t>();
		}

		// The ids of the tracks the rules find: those with more than one version.
		std::vector<int64_t> withVersions()
		{
			const Json rules = {{"filters",
									Json::array({{{"target", "property"}, {"condition", "propertyIsSet"},
										{"parameter1", "hasTrackVersion"}, {"parameter2", 0.0}}})},
				{"function", "select"}, {"actions", Json::array()}};
			return call("project.findByRules", {{"rules", rules}}).at("tracks").get<std::vector<int64_t>>();
		}

		size_t steps() { return call("history.get").at("steps").size(); }

		int active(int64_t id) { return trackJson(id).at("activeVersion").get<int>(); }

		// Plays from the project start and returns the left output channel's first frames.
		std::vector<float> render(int64_t frames)
		{
			call("transport.locate", {{"position", 0}});
			call("transport.play");
			call("audio.render", {{"frames", frames}});
			std::vector<float> output =
				call("audio.capture", {{"channel", 0}, {"start", m_rendered}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			call("transport.stop");
			call("audio.render", {{"frames", 256}});
			m_rendered += frames + 256;
			return output;
		}

		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};

	private:
		int64_t m_rendered = 0;
	};
}

TEST_CASE("a new track version hides the events of the active one until that is activated again", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const int64_t clip = f.clip();
	const int64_t vocals = f.track("audio");
	const int64_t guitar = f.track("audio");
	const int64_t take = f.event(vocals, clip, 0, 0, 1000);
	f.event(guitar, clip, 2000, 0, 1000);

	// Every audio, instrument and MIDI track has its first version.
	CHECK(f.names(vocals) == std::vector<std::string>{"v1"});
	CHECK(f.active(vocals) == 1);
	CHECK(f.trackJson(vocals).at("versions").at(0).at("id") == 1);
	CHECK(f.render(1000).at(10) == ramp(10));

	// New Version on both tracks: one new ID, empty and active, so nothing plays.
	const Json added = f.call("trackVersion.add", {{"tracks", {vocals, guitar}}});
	REQUIRE(added.at("tracks").size() == 2);
	const int id = f.active(vocals);
	CHECK(id > 1);
	CHECK(f.active(guitar) == id);
	CHECK(f.names(vocals) == std::vector<std::string>{"v1", "v2"});
	CHECK(f.call("project.get").at("audioEvents").empty());
	CHECK(f.render(1000).at(10) == 0.0f);
	CHECK(f.call("history.get").at("steps").back().at("action") == "New Version");

	// What is added now belongs to the new version.
	const int64_t second = f.event(vocals, clip, 0, 3000, 1000);
	CHECK(f.render(1000).at(10) == ramp(3010));

	// Activating the first version on both brings their events back, and keeps the second version's.
	f.call("trackVersion.activate", {{"tracks", {vocals, guitar}}, {"version", 1}});
	CHECK(f.on("audioEvents", vocals) == std::vector<int64_t>{take});
	CHECK(f.on("audioEvents", guitar).size() == 1);
	CHECK(f.render(1000).at(10) == ramp(10));
	f.call("trackVersion.activate", {{"tracks", {vocals}}, {"version", id}});
	CHECK(f.on("audioEvents", vocals) == std::vector<int64_t>{second});
	CHECK(f.on("audioEvents", guitar).size() == 1); // its first version is still active

	// Undo takes the steps back one by one.
	f.call("history.undo");
	CHECK(f.on("audioEvents", vocals) == std::vector<int64_t>{take});
	f.call("history.undo");
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.names(vocals) == std::vector<std::string>{"v1"});
	CHECK(f.on("audioEvents", vocals) == std::vector<int64_t>{take});
	f.call("history.redo");
	CHECK(f.active(guitar) == id);
	CHECK(f.call("project.get").at("audioEvents").empty());

	CHECK_THAT(f.fails("trackVersion.activate", {{"tracks", {vocals}}, {"version", 99}}),
		ContainsSubstring("none of the tracks"));
	const auto folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<int64_t>();
	CHECK_THAT(f.fails("trackVersion.add", {{"tracks", {folder}}}), ContainsSubstring("has no versions"));
	CHECK(!f.call("project.get").at("tracks").back().contains("versions"));
	CHECK_THAT(f.fails("trackVersion.add", {{"tracks", {12345}}}), ContainsSubstring("no track"));
}

TEST_CASE("Duplicate Version copies the active version's events and parts with new ids", "[unit]")
{
	Fixture f;
	const int64_t clip = f.clip();
	const int64_t audio = f.track("audio");
	const int64_t first = f.event(audio, clip, 0, 0, 1000);
	const int64_t second = f.event(audio, clip, 500, 1000, 1000);
	f.call("crossfade.set", {{"from", first}, {"to", second}});
	const int64_t midi = f.track("midi", "musical");
	const auto part = f.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 4 * g_quarter}})
						  .at("part")
						  .at("id")
						  .get<int64_t>();
	f.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1}}}}});

	f.call("trackVersion.duplicate", {{"tracks", {audio, midi}}});
	CHECK(f.call("history.get").at("steps").back().at("action") == "Duplicate Version");
	const std::vector<int64_t> copies = f.on("audioEvents", audio);
	REQUIRE(copies.size() == 2);
	CHECK(copies.at(0) > second);
	const Json project = f.call("project.get");
	for (const Json& event : project.at("audioEvents"))
		if (event.at("id") == copies.at(1))
		{
			CHECK(event.at("position") == 500);
			CHECK(event.at("crossfade").at("from") == copies.at(0)); // joins the copy
		}
	const std::vector<int64_t> parts = f.on("midiParts", midi);
	REQUIRE(parts.size() == 1);
	CHECK(parts.at(0) != part);
	for (const Json& item : project.at("midiParts"))
		CHECK(item.at("notes").size() == 1);

	// Editing the copy leaves the original as it was.
	f.call("event.remove", {{"events", {copies.at(0), parts.at(0)}}});
	f.call("trackVersion.activate", {{"tracks", {audio, midi}}, {"version", 1}});
	CHECK(f.on("audioEvents", audio) == std::vector<int64_t>{first, second});
	CHECK(f.on("midiParts", midi) == std::vector<int64_t>{part});
}

TEST_CASE("versions get default names, can be renamed and deleted", "[unit]")
{
	Fixture f;
	const int64_t clip = f.clip();
	const int64_t track = f.track("audio");
	const int64_t original = f.event(track, clip, 0, 0, 1000);
	f.call("trackVersion.add", {{"tracks", {track}}});
	f.call("trackVersion.add", {{"tracks", {track}}, {"name", "Chorus"}});
	CHECK(f.names(track) == std::vector<std::string>{"v1", "v2", "Chorus"});
	f.call("trackVersion.set", {{"tracks", {track}}, {"name", "Bridge"}});
	CHECK(f.names(track) == std::vector<std::string>{"v1", "v2", "Bridge"});
	CHECK(f.call("history.get").at("steps").back().at("action") == "Rename Version");
	CHECK(!f.fails("trackVersion.set", {{"tracks", {track}}, {"name", ""}}).empty());

	// Delete Version activates the version before the deleted one, the next one for the first.
	const int bridge = f.active(track);
	f.event(track, clip, 0, 2000, 500);
	f.call("trackVersion.remove", {{"tracks", {track}}});
	CHECK(f.names(track) == std::vector<std::string>{"v1", "v2"});
	CHECK(f.active(track) != bridge);
	CHECK(f.on("audioEvents", track).empty()); // v2 is empty
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	f.call("trackVersion.remove", {{"tracks", {track}}});
	CHECK(f.names(track) == std::vector<std::string>{"v2"});
	CHECK(f.call("project.get").at("audioEvents").empty());
	// A new version counts on from the number of versions.
	f.call("trackVersion.add", {{"tracks", {track}}});
	CHECK(f.names(track) == std::vector<std::string>{"v2", "v3"});
	f.call("trackVersion.remove", {{"tracks", {track}}});
	CHECK_THAT(f.fails("trackVersion.remove", {{"tracks", {track}}}), ContainsSubstring("only one"));

	// Undo brings the deleted versions back with their events.
	f.call("history.undo");
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.names(track) == std::vector<std::string>{"v1", "v2"});
	CHECK(f.on("audioEvents", track) == std::vector<int64_t>{original});
}

TEST_CASE("Assign Common Version ID lets versions made apart be activated together", "[unit]")
{
	Fixture f;
	const int64_t a = f.track("audio");
	const int64_t b = f.track("instrument", "musical");
	f.call("trackVersion.add", {{"tracks", {a}}});
	f.call("trackVersion.add", {{"tracks", {b}}});
	CHECK(f.active(a) != f.active(b));
	f.call("trackVersion.assignCommonId", {{"tracks", {a, b}}});
	const int common = f.active(a);
	CHECK(f.active(b) == common);
	CHECK(common > 3);
	f.call("trackVersion.activate", {{"tracks", {a, b}}, {"version", 1}});
	CHECK(f.active(b) == 1);
	f.call("trackVersion.activate", {{"tracks", {a, b}}, {"version", common}});
	CHECK(f.active(a) == common);
	CHECK(f.active(b) == common);
}

TEST_CASE("the project file, track.duplicate, time bases and the pool keep inactive versions", "[integration]")
{
	Fixture f;
	const int64_t clip = f.clip();
	const int64_t track = f.track("audio", "musical");
	const int64_t original = f.event(track, clip, g_quarter, 0, 1000);
	const int64_t midi = f.track("midi", "musical");
	f.call("midiPart.add", {{"track", midi}, {"position", g_quarter}, {"length", 4 * g_quarter}});
	f.call("trackVersion.add", {{"tracks", {track, midi}}});
	const int second = f.active(track);

	// The pool counts the inactive version's event: its clip stays.
	CHECK(f.call("pool.removeUnused").at("clips").empty());
	CHECK_THAT(f.fails("clip.remove", {{"clip", clip}}), ContainsSubstring("used by audio event"));
	// track.removeEmpty keeps a track with versions.
	CHECK(f.call("track.removeEmpty").at("tracks").empty());

	// A new time base moves the inactive version's events too: at 120 BPM a quarter is 24000 samples.
	f.call("track.set", {{"track", track}, {"timeBase", "linear"}});

	const std::string path = (f.dir.path() / "versions.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.call("project.load", {{"path", path}});
	CHECK(f.names(track) == std::vector<std::string>{"v1", "v2"});
	CHECK(f.active(track) == second);
	CHECK(f.call("project.get").at("audioEvents").empty());
	f.call("trackVersion.activate", {{"tracks", {track, midi}}, {"version", 1}});
	const Json project = f.call("project.get");
	REQUIRE(project.at("audioEvents").size() == 1);
	CHECK(project.at("audioEvents").at(0).at("id") == original);
	CHECK(project.at("audioEvents").at(0).at("position") == 24000);
	REQUIRE(project.at("midiParts").size() == 1);
	CHECK(project.at("midiParts").at(0).at("position") == g_quarter);
	// New ids come after those of the inactive versions.
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", second}});
	CHECK(f.event(track, clip, 0, 0, 100) > original);

	// A copy of the track has copies of every version, with ids of their own.
	const auto copy = f.call("track.duplicate", {{"track", track}}).at("track").at("id").get<int64_t>();
	CHECK(f.names(copy) == std::vector<std::string>{"v1", "v2"});
	f.call("trackVersion.activate", {{"tracks", {copy}}, {"version", 1}});
	const std::vector<int64_t> copied = f.on("audioEvents", copy);
	REQUIRE(copied.size() == 1);
	CHECK(copied.at(0) != original);
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	CHECK(f.on("audioEvents", track) == std::vector<int64_t>{original});
}

TEST_CASE("media.relinkResampled rescales the events of inactive versions too", "[integration]")
{
	Fixture f;
	const int64_t clip = f.clip();
	const int64_t track = f.track("audio");
	const int64_t first = f.event(track, clip, 0, 100, 1000);
	const int64_t second = f.event(track, clip, 900, 1200, 1000);
	f.call("crossfade.set", {{"from", first}, {"to", second}, {"length", 50}, {"outLength", 80}});
	const Json before = f.call("project.get").at("audioEvents");
	REQUIRE(before.size() == 2);
	f.call("trackVersion.add", {{"tracks", {track}}});

	// The ramp file's 96 kHz copy, twice the frames.
	gnubase::test::Audio audio;
	audio.sampleRate = 96000;
	audio.samples.assign(10000, 0.0f);
	const std::filesystem::path file = f.dir.path() / "ramp96.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("project.get").at("media").at(0).at("id");
	f.call("media.relinkResampled", {{"files", {{{"media", media}, {"path", file.u8string()}}}}});

	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	const Json events = f.call("project.get").at("audioEvents");
	REQUIRE(events.size() == 2);
	CHECK(events.at(0).at("offset") == 200);
	CHECK(events.at(0).at("length") == 2000);
	CHECK(events.at(1).at("offset") == 2 * before.at(1).at("offset").get<int64_t>());
	const auto outLength = before.at(1).at("crossfade").at("outLength").get<int64_t>();
	CHECK(outLength == 80);
	CHECK(events.at(1).at("crossfade").at("outLength") == 2 * outLength);
}

TEST_CASE("a tempo change retimes the linear MIDI parts of inactive versions too", "[unit]")
{
	Fixture f;
	constexpr int64_t quarterSamples = 24000; // at 48 kHz and 120 BPM
	const auto addPart = [&f](int64_t track)
	{
		const Json part =
			f.call("midiPart.add", {{"track", track}, {"position", 8 * quarterSamples}, {"length", 4 * quarterSamples}})
				.at("part");
		f.call("note.add",
			{{"part", part.at("id")},
				{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
	};
	const int64_t versioned = f.track("midi");
	const int64_t plain = f.track("midi");
	addPart(versioned);
	addPart(plain);
	f.call("trackVersion.add", {{"tracks", {versioned}}});
	f.call("project.set", {{"tempo", 60.0}});
	f.call("trackVersion.activate", {{"tracks", {versioned}}, {"version", 1}});

	const auto note = [&f](int64_t track) -> std::vector<int64_t>
	{
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("track") == track)
			{
				const Json& found = part.at("notes").at(0);
				return std::vector<int64_t>{found.at("position").get<int64_t>(), found.at("length").get<int64_t>()};
			}
		FAIL("no part on track " << track);
	};
	CHECK(note(plain) == std::vector<int64_t>{g_quarter / 2, g_quarter / 2});
	CHECK(note(versioned) == note(plain));
}

TEST_CASE("a version keeps the shared copies that all go into it", "[integration]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	const int64_t other = f.track("midi", "musical");
	// Two shared copies on the track, and a pair of copies split over both tracks.
	const int64_t together = f.midiPart(track, 0);
	const int64_t copy = f.call("event.copy", {{"events", {together}}, {"ticks", 4 * g_quarter}, {"shared", true}})
							 .at("events")
							 .at(0)
							 .get<int64_t>();
	const int64_t split = f.midiPart(track, 8 * g_quarter);
	const int64_t elsewhere = f.call("event.copy", {{"events", {split}}, {"track", other}, {"shared", true}})
								  .at("events")
								  .at(0)
								  .get<int64_t>();
	const auto group = [&f](int64_t id) { return f.part(id).at("shared").get<int64_t>(); };
	REQUIRE(group(together) != 0);
	CHECK(group(copy) == group(together));
	REQUIRE(group(split) != 0);
	CHECK(group(elsewhere) == group(split));
	const int64_t note = f.part(together).at("notes").at(0).at("id").get<int64_t>();

	f.call("trackVersion.add", {{"tracks", {track}}});
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});

	// The pair that went into the version whole is still one: the same group, the same notes, edited together. The
	// copy whose partner kept playing is a part of its own, and so is the partner, the last of its copies.
	CHECK(group(together) != 0);
	CHECK(group(copy) == group(together));
	CHECK(f.part(copy).at("notes").at(0).at("id") == note);
	f.call("note.set", {{"part", together}, {"notes", {{{"id", note}, {"pitch", 72}}}}});
	CHECK(f.part(copy).at("notes").at(0).at("pitch") == 72);
	CHECK(group(split) == 0);
	CHECK(group(elsewhere) == 0);
	CHECK(f.part(elsewhere).at("notes").at(0).at("id") != f.part(split).at("notes").at(0).at("id"));
}

TEST_CASE("Duplicate Version gives the duplicate's shared copies a group of their own", "[integration]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	const int64_t first = f.midiPart(track, 0);
	const int64_t second = f.call("event.copy", {{"events", {first}}, {"ticks", 4 * g_quarter}, {"shared", true}})
							   .at("events")
							   .at(0)
							   .get<int64_t>();
	const auto group = [&f](int64_t id) { return f.part(id).at("shared").get<int64_t>(); };
	const auto note = [&f](int64_t id) { return f.part(id).at("notes").at(0).at("id").get<int64_t>(); };
	REQUIRE(group(first) != 0);
	CHECK(group(second) == group(first));
	const int64_t original = group(first);
	const int64_t originalNote = note(first);

	f.call("trackVersion.duplicate", {{"tracks", {track}}});
	const int duplicated = f.active(track);
	REQUIRE(duplicated > 1);
	// The duplicate's copies are copies of each other and of nothing else: a group of their own, with note ids of
	// their own that they share.
	const std::vector<int64_t> copies = f.on("midiParts", track);
	REQUIRE(copies.size() == 2);
	CHECK(group(copies.at(0)) != 0);
	CHECK(group(copies.at(0)) != original);
	CHECK(group(copies.at(1)) == group(copies.at(0)));
	CHECK(note(copies.at(0)) != originalNote);
	CHECK(note(copies.at(1)) == note(copies.at(0)));

	// Switching away and back keeps both versions' groups whole: neither is "elsewhere" for the other.
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	CHECK(f.on("midiParts", track) == std::vector<int64_t>{first, second});
	CHECK(group(first) == original);
	CHECK(group(second) == original);
	CHECK(note(first) == originalNote);
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", duplicated}});
	REQUIRE(f.on("midiParts", track) == copies);
	CHECK(group(copies.at(0)) != 0);
	CHECK(group(copies.at(1)) == group(copies.at(0)));
	CHECK(note(copies.at(1)) == note(copies.at(0)));
	// And an edit of one still reaches the other.
	const int64_t copied = note(copies.at(0));
	f.call("note.set", {{"part", copies.at(0)}, {"notes", {{{"id", copied}, {"pitch", 72}}}}});
	CHECK(f.part(copies.at(1)).at("notes").at(0).at("pitch") == 72);
}

TEST_CASE("a version command that skips a track leaves it without a version of its own", "[integration]")
{
	Fixture f;
	const int64_t plain = f.track("audio");
	const int64_t versioned = f.track("audio");
	CHECK(f.withVersions().empty());

	// The plain track has v1, so activating it there is allowed, but nothing changes: no undo step, and the track
	// keeps storing no version of its own.
	const size_t steps = f.steps();
	f.call("trackVersion.activate", {{"tracks", {plain}}, {"version", 1}});
	CHECK(f.steps() == steps);
	CHECK(f.withVersions().empty());

	// Delete Version skips the plain track too.
	f.call("trackVersion.add", {{"tracks", {versioned}}});
	f.call("trackVersion.remove", {{"tracks", {plain, versioned}}});
	CHECK(f.names(versioned) == std::vector<std::string>{"v1"});
	CHECK(f.withVersions().empty());
	f.call("history.undo");
	CHECK(f.active(versioned) > 1);
	CHECK(f.withVersions() == std::vector<int64_t>{versioned});
	f.call("history.redo");
	CHECK(f.withVersions().empty());
	CHECK_THAT(f.fails("trackVersion.remove", {{"tracks", {plain}}}), ContainsSubstring("only one"));
}

TEST_CASE("a tempo change separates the shared copies of an inactive version that it retimes differently", "[unit]")
{
	Fixture f;
	constexpr int64_t quarterSamples = 24000; // at 48 kHz and 120 BPM
	f.call("project.set", {{"tempoTrackActive", true}});
	const int64_t track = f.track("midi");
	const int64_t first = f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * quarterSamples}})
							  .at("part")
							  .at("id")
							  .get<int64_t>();
	f.call("note.add",
		{{"part", first},
			{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
	const int64_t later = f.call("event.copy", {{"events", {first}}, {"delta", 8 * quarterSamples}, {"shared", true}})
							  .at("events")
							  .at(0)
							  .get<int64_t>();
	const auto group = [&f](int64_t id) { return f.part(id).at("shared").get<int64_t>(); };
	REQUIRE(group(first) != 0);
	REQUIRE(group(later) == group(first));
	f.call("trackVersion.add", {{"tracks", {track}}});

	// Half the tempo from the sixth quarter, while both copies lie in the inactive version: the copy after the tempo
	// event retimes its note, the first one doesn't, so they can't share their notes any more.
	f.call("tempo.add", {{"position", 6 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	CHECK(group(first) == 0);
	CHECK(group(later) == 0);
	const Json firstNote = f.part(first).at("notes").at(0);
	const Json laterNote = f.part(later).at("notes").at(0);
	CHECK(firstNote.at("id") != laterNote.at("id"));
	CHECK(firstNote.at("position") == g_quarter);
	CHECK(laterNote.at("position") == g_quarter / 2);
	CHECK(laterNote.at("length") == g_quarter / 2);
	// They are edited apart now.
	f.call("note.set", {{"part", first}, {"notes", {{{"id", firstNote.at("id")}, {"pitch", 72}}}}});
	CHECK(f.part(later).at("notes").at(0).at("pitch") == 60);
}

TEST_CASE("the largest set of an inactive version's shared copies that still match keeps their group", "[unit]")
{
	Fixture f;
	constexpr int64_t quarterSamples = 24000; // at 48 kHz and 120 BPM
	f.call("project.set", {{"tempoTrackActive", true}});
	const int64_t track = f.track("midi");
	const int64_t first = f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 2 * quarterSamples}})
							  .at("part")
							  .at("id")
							  .get<int64_t>();
	f.call("note.add",
		{{"part", first},
			{"notes", {{{"position", g_quarter / 2}, {"length", g_quarter / 2}, {"pitch", 60}, {"velocity", 1.0}}}}});
	const auto copy = [&f, first](int64_t quarters)
	{
		return f.call("event.copy", {{"events", {first}}, {"delta", quarters * quarterSamples}, {"shared", true}})
			.at("events")
			.at(0)
			.get<int64_t>();
	};
	// Three copies before the eighth quarter, two after it.
	const std::vector<int64_t> before{first, copy(2), copy(4)};
	const std::vector<int64_t> after{copy(8), copy(12)};
	const auto group = [&f](int64_t id) { return f.part(id).at("shared").get<int64_t>(); };
	const int64_t shared = group(first);
	const Json notes = f.part(first).at("notes");
	REQUIRE(shared != 0);
	f.call("trackVersion.add", {{"tracks", {track}}});

	// Half the tempo from the eighth quarter, while all five lie in the inactive version: the three before it still
	// match and keep the group and their notes' ids, the two after it match each other and share new ids in a new
	// group.
	f.call("tempo.add", {{"position", 8 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	f.call("trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	for (const int64_t id : before)
	{
		CHECK(group(id) == shared);
		CHECK(f.part(id).at("notes") == notes);
	}
	const int64_t split = group(after.front());
	CHECK(split != 0);
	CHECK(split != shared);
	CHECK(group(after.back()) == split);
	const Json moved = f.part(after.front()).at("notes");
	CHECK(f.part(after.back()).at("notes") == moved);
	CHECK(moved.at(0).at("id") != notes.at(0).at("id"));
	CHECK(moved.at(0).at("position") == g_quarter / 4);
	CHECK(moved.at(0).at("length") == g_quarter / 4);
	// An edit of a copy after it reaches the other one, not the copies before it.
	f.call("note.set", {{"part", after.front()}, {"notes", {{{"id", moved.at(0).at("id")}, {"pitch", 72}}}}});
	CHECK(f.part(after.back()).at("notes").at(0).at("pitch") == 72);
	CHECK(f.part(first).at("notes").at(0).at("pitch") == 60);
}

TEST_CASE("a tempo change that splits a playing group and an inactive one reports the playing copies only", "[unit]")
{
	Fixture f;
	constexpr int64_t quarterSamples = 24000; // at 48 kHz and 120 BPM
	f.call("project.set", {{"tempoTrackActive", true}});
	// A part with a note and a shared copy of it eight quarters later.
	const auto copies = [&f](int64_t track)
	{
		const int64_t first =
			f.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * quarterSamples}})
				.at("part")
				.at("id")
				.get<int64_t>();
		f.call("note.add",
			{{"part", first},
				{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
		const int64_t later =
			f.call("event.copy", {{"events", {first}}, {"delta", 8 * quarterSamples}, {"shared", true}})
				.at("events")
				.at(0)
				.get<int64_t>();
		return std::vector<int64_t>{first, later};
	};
	const int64_t versioned = f.track("midi");
	const int64_t plain = f.track("midi");
	const std::vector<int64_t> stashed = copies(versioned);
	const std::vector<int64_t> playing = copies(plain);
	f.call("trackVersion.add", {{"tracks", {versioned}}});
	f.changedParts();

	// The tempo event splits both groups; only the copies that play are announced.
	f.call("tempo.add", {{"position", 6 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	CHECK(f.changedParts() == playing);
	f.call("trackVersion.activate", {{"tracks", {versioned}}, {"version", 1}});
	for (const int64_t id : {stashed.front(), stashed.back(), playing.front(), playing.back()})
		CHECK(f.part(id).at("shared") == 0);
	CHECK(f.part(stashed.back()).at("notes").at(0).at("position") == g_quarter / 2);
}

TEST_CASE("an inactive version's shared audio copies stay alike on a new time base or sample rate", "[integration]")
{
	Fixture f;
	constexpr int64_t quarterSamples = 24000; // at 48 kHz and 120 BPM
	f.call("project.set", {{"tempoTrackActive", true}});
	const int64_t clip = f.clip();
	// An audio part with two events and a shared copy of it a little over eight quarters later, so that each position
	// rounds by itself.
	const auto copies = [&f, clip](int64_t track)
	{
		const int64_t first = f.event(track, clip, 1001, 0, 1000);
		const int64_t second = f.event(track, clip, 30001, 1000, 1000);
		const int64_t part = f.call("event.toPart", {{"events", {first, second}}}).at("events").at(0).get<int64_t>();
		const int64_t copy =
			f.call("event.copy", {{"events", {part}}, {"delta", (8 * quarterSamples) + 7}, {"shared", true}})
				.at("events")
				.at(0)
				.get<int64_t>();
		return std::vector<int64_t>{part, copy};
	};
	const int64_t versioned = f.track("audio");
	const int64_t plain = f.track("audio");
	const std::vector<int64_t> stashed = copies(versioned);
	const std::vector<int64_t> playing = copies(plain);
	f.call("trackVersion.add", {{"tracks", {versioned}}});

	// Where each copy's events are from its start, and its group.
	const auto contents = [&f](int64_t part)
	{
		const Json project = f.call("project.get");
		std::vector<int64_t> found;
		for (const Json& item : project.at("audioParts"))
			if (item.at("id") == part)
			{
				found.push_back(item.at("shared") != 0 ? 1 : 0);
				for (const Json& event : project.at("audioEvents"))
					if (event.at("part") == part)
						found.push_back(event.at("position").get<int64_t>() - item.at("position").get<int64_t>());
			}
		return found;
	};
	SECTION("a new sample rate")
	{
		f.call("project.set", {{"sampleRate", 44100}});
	}
	SECTION("a new time base across a tempo change")
	{
		f.call("tempo.add", {{"position", 6 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
		for (const int64_t track : {versioned, plain})
			f.call("track.set", {{"track", track}, {"timeBase", "musical"}});
	}
	// The copies that play are alike again after the command; those of the inactive version are too, the same way.
	f.call("trackVersion.activate", {{"tracks", {versioned}}, {"version", 1}});
	const std::vector<int64_t> alike = contents(playing.front());
	REQUIRE(alike.size() == 3);
	CHECK(alike.at(0) == 1);
	CHECK(contents(playing.back()) == alike);
	CHECK(contents(stashed.front()) == alike);
	CHECK(contents(stashed.back()) == alike);
}

TEST_CASE("Create Lanes from Versions puts a copy of every version on lanes of a new one (#3371)", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const int64_t clip = f.clip();
	const int64_t audio = f.track("audio");
	const int64_t midi = f.track("midi", "musical");
	const int64_t single = f.track("audio");
	const int64_t first = f.event(audio, clip, 0, 0, 1000);
	f.midiPart(midi, 0);
	CHECK_THAT(f.fails("trackVersion.toLanes", {{"tracks", {audio, midi}}}), ContainsSubstring("only one version"));
	f.call("trackVersion.add", {{"tracks", {audio, midi}}});
	for (const int lane : {0, 2})
	{
		const int64_t event = f.event(audio, clip, 0, 2000 + (lane * 500), 1000);
		f.call("event.set", {{"events", {event}}, {"lane", lane}});
	}
	f.midiPart(midi, 0);
	f.call("trackVersion.add", {{"tracks", {audio}}}); // empty: no lane
	f.call("trackVersion.activate", {{"tracks", {audio}}, {"version", 1}});
	const std::vector<float> before = f.render(1000);

	const Json made = f.call("trackVersion.toLanes", {{"tracks", {audio, midi, single}}}).at("tracks");
	CHECK(made.size() == 2);
	CHECK(f.names(audio) == std::vector<std::string>{"v1", "v2", "v3", "Lanes from Version"});
	CHECK(f.active(audio) == f.active(midi));
	CHECK(f.names(single) == std::vector<std::string>{"v1"});
	// The first version's take on the first lane, in front as it played before; the second's on the two lanes it used
	// and the one between them.
	std::map<int, int64_t> offsets;
	const Json project = f.call("project.get");
	for (const Json& event : project.at("audioEvents"))
	{
		offsets[event.at("lane").get<int>()] = event.at("offset").get<int64_t>();
		CHECK(event.at("id") != first);
	}
	CHECK(offsets == std::map<int, int64_t>{{0, 0}, {1, 2000}, {3, 3000}});
	CHECK(f.render(1000) == before);
	REQUIRE(project.at("midiParts").size() == 2);
	for (const Json& part : project.at("midiParts"))
		CHECK(part.at("mute") == true);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Create Lanes from Versions");

	// The original versions are kept.
	f.call("trackVersion.activate", {{"tracks", {audio}}, {"version", 1}});
	CHECK(f.on("audioEvents", audio) == std::vector<int64_t>{first});
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.names(audio) == std::vector<std::string>{"v1", "v2", "v3"});
	CHECK(f.on("audioEvents", audio) == std::vector<int64_t>{first});
}

TEST_CASE("Create Lanes from Versions moves the soloed lanes along with the active version's (#3371)", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const int64_t clip = f.clip();
	const int64_t audio = f.track("audio");
	f.event(audio, clip, 0, 0, 1000);
	f.call("trackVersion.add", {{"tracks", {audio}}});
	const int second = f.active(audio);
	for (const int lane : {0, 2})
	{
		const int64_t event = f.event(audio, clip, 0, 2000 + (lane * 500), 1000);
		f.call("event.set", {{"events", {event}}, {"lane", lane}});
	}
	f.call("trackVersion.add", {{"tracks", {audio}}});
	f.event(audio, clip, 0, 4000, 1000);
	f.call("trackVersion.activate", {{"tracks", {audio}}, {"version", second}});
	// The second version's last lane is 2, so a Solo on lane 3 doesn't count, nor does it on the third version's lane.
	f.call("track.set", {{"track", audio}, {"soloLanes", {0, 3}}});
	const std::vector<float> before = f.render(1000);
	CHECK(before.at(10) == ramp(2010));

	f.call("trackVersion.toLanes", {{"tracks", {audio}}});
	CHECK(f.trackJson(audio).at("soloLanes") == Json{1});
	CHECK(f.render(1000) == before);
	f.call("history.undo");
	CHECK(f.trackJson(audio).at("soloLanes") == Json{0, 3});
	CHECK(f.render(1000) == before);
}

TEST_CASE("Create Versions from Lanes adds a version for each lane and keeps the lanes (#3371)", "[unit]")
{
	Fixture f;
	const int64_t clip = f.clip();
	const int64_t audio = f.track("audio");
	const int64_t midi = f.track("midi", "musical");
	const int64_t back = f.event(audio, clip, 0, 0, 1000);
	const int64_t front = f.event(audio, clip, 900, 2000, 1000);
	f.call("event.set", {{"events", {front}}, {"lane", 2}});
	f.call("crossfade.set", {{"from", back}, {"to", front}});
	const int64_t muted = f.midiPart(midi, 0);
	const int64_t played = f.midiPart(midi, 0);
	f.call("event.set", {{"events", {played}}, {"lane", 1}});
	f.call("event.set", {{"events", {muted}}, {"mute", true}});
	const auto contents = [&f](int64_t track, int version, const char* kind)
	{
		const Json project = f.call("project.get");
		for (const Json& each : project.at("versionContents"))
			if (each.at("track") == track && each.at("version") == version)
				return each.at(kind);
		return Json::array();
	};

	f.call("trackVersion.fromLanes", {{"tracks", {audio, midi}}});
	CHECK(f.names(audio) == std::vector<std::string>{"v1", "v2", "v3"});
	CHECK(f.names(midi) == std::vector<std::string>{"v1", "v2", "v3"});
	// The active version stays with its lanes, and the new ones share their IDs across the tracks.
	CHECK(f.active(audio) == 1);
	CHECK(f.on("audioEvents", audio) == std::vector<int64_t>{back, front});
	const auto id = [&f](int64_t track, size_t version)
	{ return f.trackJson(track).at("versions").at(version).at("id").get<int>(); };
	CHECK(id(audio, 1) == id(midi, 1));
	CHECK(id(audio, 2) == id(midi, 2));
	const Json second = contents(audio, id(audio, 2), "audioEvents");
	REQUIRE(second.size() == 1);
	CHECK(second.at(0).at("offset") == 2000);
	CHECK(second.at(0).at("lane") == 0);
	CHECK(second.at(0).at("id") != front);
	CHECK(second.at(0).at("crossfade") == nullptr);
	// The take that only another's muted plays in its version.
	const Json lap = contents(midi, id(midi, 1), "midiParts");
	REQUIRE(lap.size() == 1);
	CHECK(lap.at(0).at("mute") == false);
	CHECK(lap.at(0).at("notes").size() == 1);
	CHECK(f.part(muted).at("mute") == true);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Create Versions from Lanes");
	f.call("history.undo");
	CHECK(f.names(audio) == std::vector<std::string>{"v1"});

	// Only some lanes of a track; a track with one lane gets none.
	const int64_t single = f.track("audio");
	f.event(single, clip, 0, 0, 100);
	f.call("trackVersion.fromLanes", {{"tracks", {audio, single}}, {"lanes", {{{"track", audio}, {"lane", 2}}}}});
	CHECK(f.names(audio) == std::vector<std::string>{"v1", "v2"});
	CHECK(contents(audio, id(audio, 1), "audioEvents").at(0).at("offset") == 2000);
	CHECK(f.names(single) == std::vector<std::string>{"v1"});
	CHECK_THAT(f.fails("trackVersion.fromLanes", {{"tracks", {single}}}), ContainsSubstring("one lane at most"));
	CHECK_THAT(f.fails("trackVersion.fromLanes", {{"tracks", {audio}}, {"lanes", {{{"track", audio}, {"lane", 1}}}}}),
		ContainsSubstring("is empty"));
}
