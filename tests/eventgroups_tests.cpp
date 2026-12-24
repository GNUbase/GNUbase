// SPDX-License-Identifier: GPL-3.0-or-later
// Groups of events (#2908, reference manual p. 274): event.group and event.ungroup, and the event commands with
// wholeGroups. tests/eventediting_tests.cpp edits groups with the mouse.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;

	// An audio event from second 1 to 3 on one linear audio track, an audio part from second 2 to 3 on another one and a
	// MIDI part from second 1 to 3 on a MIDI track.
	struct Fixture
	{
		Fixture()
		{
			const auto idOf = [](const Json& result, const char* kind) { return result.at(kind).at("id").get<int64_t>(); };
			for (int64_t& track : audioTracks)
				track = idOf(call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
			midiTrack = idOf(call("track.add", {{"type", "midi"}}), "track");
			const Json media =
				call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
					.at("media");
			clip = idOf(call("clip.add", {{"media", media.at("id")}}), "clip");
			event = add(audioTracks[0], 48000, 96000);
			audioPart = call("event.toPart", {{"events", {add(audioTracks[1], 96000, 48000)}}})
							.at("events")
							.at(0)
							.get<int64_t>();
			midiPart = idOf(
				call("midiPart.add", {{"track", midiTrack}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}}),
				"part");
			all = {event, audioPart, midiPart};
		}

		int64_t add(int64_t track, int64_t position, int64_t length)
		{
			return call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", position}, {"offset", 48000}, {"length", length}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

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

		// The command on the audio event alone, with its whole group.
		Json edit(const std::string& command, Json parameters)
		{
			parameters["events"] = {event};
			parameters["wholeGroups"] = true;
			return call(command, parameters);
		}

		int64_t group() { return call("event.group", {{"events", all}}).at("group").get<int64_t>(); }

		Json info(int64_t id) { return call("event.get", {{"events", {id}}}).at("events").at(0); }
		int64_t groupOf(int64_t id) { return info(id).at("group").get<int64_t>(); }

		// Where an event starts and ends, in seconds.
		std::pair<double, double> span(int64_t id)
		{
			const Json at = info(id);
			return {at.at("start").get<double>() / 48000.0, at.at("end").get<double>() / 48000.0};
		}

		size_t steps() { return call("history.get").at("steps").size(); }

		gnubase::engine::Engine engine;
		gnubase::engine::Client client{engine};
		std::vector<int64_t> audioTracks = {0, 0};
		int64_t midiTrack = 0;
		int64_t clip = 0;
		int64_t event = 0;
		int64_t audioPart = 0;
		int64_t midiPart = 0;
		std::vector<int64_t> all;
	};

	using Span = std::pair<double, double>;
}

TEST_CASE("event.group groups events and parts of several tracks, saved and undone, and event.ungroup dissolves it",
	"[integration]")
{
	Fixture f;
	CHECK(f.groupOf(f.event) == 0);
	const int64_t group = f.group();
	CHECK(group != 0);
	for (const int64_t id : f.all)
		CHECK(f.groupOf(id) == group);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Group");
	f.call("history.undo");
	CHECK(f.groupOf(f.midiPart) == 0);
	f.call("history.redo");
	CHECK(f.groupOf(f.midiPart) == group);

	// Grouping one of them with another event takes the whole group along.
	const int64_t other = f.add(f.audioTracks[0], 240000, 48000);
	const Json larger = f.call("event.group", {{"events", {other, f.event}}});
	CHECK(larger.at("events").size() == 4);
	CHECK(f.groupOf(f.midiPart) == f.groupOf(other));

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "groups.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.call("project.open", {{"path", path}});
	for (const int64_t id : f.all)
		CHECK(f.groupOf(id) == f.groupOf(other));

	// Ungrouping one ungroups all.
	CHECK(f.call("event.ungroup", {{"events", {f.audioPart}}}).at("events").size() == 4);
	CHECK(f.groupOf(f.event) == 0);
	CHECK(f.groupOf(other) == 0);

	CHECK_THAT(f.fails("event.ungroup", {{"events", {f.event}}}), ContainsSubstring("aren't grouped"));
	CHECK_THAT(f.fails("event.group", {{"events", {f.event}}}), ContainsSubstring("at least two"));
	const Json inPart = f.call("project.get").at("audioEvents");
	for (const Json& each : inPart)
		if (each.at("part") == f.audioPart)
			CHECK_THAT(f.fails("event.group", {{"events", {f.event, each.at("id")}}}), ContainsSubstring("audio part"));
}

TEST_CASE("with wholeGroups, edits of one event reach its group, in one undo step", "[unit]")
{
	Fixture f;
	f.group();
	const size_t steps = f.steps();

	SECTION("only with wholeGroups")
	{
		f.call("event.move", {{"events", {f.event}}, {"delta", 24000}});
		CHECK(f.span(f.event) == Span{1.5, 3.5});
		CHECK(f.span(f.midiPart) == Span{1.0, 3.0});
	}
	SECTION("moving, the named one onto another track")
	{
		f.edit("event.move", {{"delta", 24000}, {"track", f.audioTracks[1]}});
		CHECK(f.steps() == steps + 1);
		CHECK(f.span(f.event) == Span{1.5, 3.5});
		CHECK(f.span(f.audioPart) == Span{2.5, 3.5});
		CHECK(f.span(f.midiPart) == Span{1.5, 3.5});
		CHECK(f.info(f.event).at("track") == f.audioTracks[1]);
		CHECK(f.info(f.midiPart).at("track") == f.midiTrack);
	}
	SECTION("resizing")
	{
		f.edit("event.resize", {{"edge", "end"}, {"delta", -24000}});
		CHECK(f.steps() == steps + 1);
		CHECK(f.span(f.event) == Span{1.0, 2.5});
		CHECK(f.span(f.audioPart) == Span{2.0, 2.5});
		CHECK(f.span(f.midiPart) == Span{1.0, 2.5});
		const Json preview = f.call("event.previewResize",
			{{"events", {f.event}}, {"edge", "end"}, {"delta", 24000}, {"wholeGroups", true}});
		CHECK(preview.at("midiParts").size() == 1);
		CHECK(preview.at("audioParts").size() == 1);
	}
	SECTION("splitting, where the pieces after the split form a group of their own")
	{
		const Json pieces = f.edit("event.split", {{"positions", {120000}}}).at("events");
		CHECK(f.steps() == steps + 1);
		REQUIRE(pieces.size() == 3);
		const int64_t right = f.groupOf(pieces.at(0).get<int64_t>());
		CHECK(right != 0);
		CHECK(right != f.groupOf(f.event));
		for (const Json& piece : pieces)
		{
			CHECK(f.groupOf(piece.get<int64_t>()) == right);
			CHECK(f.span(piece.get<int64_t>()).first == 2.5);
		}
		CHECK(f.groupOf(f.midiPart) == f.groupOf(f.event));
	}
	SECTION("splitting where only one is cut, which keeps both pieces in the group")
	{
		f.call("event.move", {{"events", {f.midiPart}}, {"ticks", 8 * g_quarter}});
		const Json pieces = f.edit("event.split", {{"positions", {72000}}}).at("events");
		REQUIRE(pieces.size() == 1);
		CHECK(f.groupOf(pieces.at(0).get<int64_t>()) == f.groupOf(f.event));
	}
	SECTION("muting and locking")
	{
		f.edit("event.set", {{"mute", true}, {"lock", true}});
		CHECK(f.steps() == steps + 1);
		for (const int64_t id : f.all)
		{
			CHECK(f.info(id).at("mute") == true);
			CHECK(f.info(id).at("lock") == true);
		}
		// A locked one keeps the others where they are.
		f.call("event.set", {{"events", {f.event, f.audioPart}}, {"lock", false}});
		CHECK_THAT(f.fails("event.move", {{"events", {f.event}}, {"delta", 100}, {"wholeGroups", true}}),
			ContainsSubstring("is locked"));
		CHECK(f.span(f.event) == Span{1.0, 3.0});
	}
	SECTION("deleting")
	{
		f.edit("event.remove", Json::object());
		CHECK(f.steps() == steps + 1);
		const Json project = f.call("project.get");
		CHECK(project.at("audioEvents").empty());
		CHECK(project.at("audioParts").empty());
		CHECK(project.at("midiParts").empty());
		f.call("history.undo");
		CHECK(f.groupOf(f.midiPart) == f.groupOf(f.event));
	}
	SECTION("fades, as long in seconds as far as they fit")
	{
		const Json media =
			f.call("media.add", {{"path", "low.wav"}, {"sampleRate", 24000}, {"channels", 1}, {"length", 240000}})
				.at("media");
		f.clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
		const int64_t low = f.add(f.audioTracks[0], 240000, 48000);
		const int64_t brief = f.add(f.audioTracks[0], 384000, 6000);
		f.call("event.group", {{"events", {f.event, low, brief}}});
		f.call("audioEvent.setFades",
			{{"event", f.event}, {"fadeIn", {{"length", 24000}, {"shape", "sCurve"}}}, {"wholeGroups", true}});
		std::map<int64_t, Json> fades;
		const Json project = f.call("project.get");
		for (const Json& each : project.at("audioEvents"))
			fades[each.at("id").get<int64_t>()] = each.at("fadeIn");
		CHECK(fades.at(f.event).at("length") == 24000);
		CHECK(fades.at(low).at("length") == 12000);
		CHECK(fades.at(low).at("shape") == "sCurve");
		CHECK(fades.at(brief).at("length") == 6000);
	}
}

TEST_CASE("copies of a group form a group of their own", "[unit]")
{
	Fixture f;
	const int64_t group = f.group();
	std::set<int64_t> groups = {group};
	// The copies' one group, which no others have.
	const auto ownGroup = [&](const Json& copies)
	{
		REQUIRE(copies.size() == 3);
		const int64_t own = f.groupOf(copies.at(0).get<int64_t>());
		CHECK(own != 0);
		CHECK(groups.insert(own).second);
		for (const Json& copy : copies)
			CHECK(f.groupOf(copy.get<int64_t>()) == own);
	};

	ownGroup(f.edit("event.copy", {{"delta", 480000}}).at("events"));
	// Each onto its own track.
	const Json moved = f.call("event.copy",
							 {{"events", f.all}, {"tracks", {f.audioTracks[1], f.audioTracks[0], f.midiTrack}},
								 {"delta", 960000}})
						   .at("events");
	ownGroup(moved);
	CHECK(f.info(moved.at(0).get<int64_t>()).at("track") == f.audioTracks[1]);
	CHECK(f.info(moved.at(1).get<int64_t>()).at("track") == f.audioTracks[0]);
	CHECK_THAT(f.fails("event.copy", {{"events", f.all}, {"tracks", {f.midiTrack}}}), ContainsSubstring("a track for"));

	const Json twice = f.edit("event.duplicate", {{"count", 2}}).at("events");
	REQUIRE(twice.size() == 6);
	ownGroup(Json(std::vector<Json>(twice.begin(), twice.begin() + 3)));
	ownGroup(Json(std::vector<Json>(twice.begin() + 3, twice.end())));
	ownGroup(f.edit("event.fillLoop", {{"start", 1440000}, {"end", 1536000}}).at("events"));

	// Cut, copied and pasted.
	f.call("range.copy", {{"events", f.all}});
	ownGroup(f.call("range.paste", {{"position", 1920000}}).at("events"));

	// A copy of one of them alone is in no group.
	const Json single = f.call("event.copy", {{"events", {f.midiPart}}, {"delta", 2400000}}).at("events");
	CHECK(f.groupOf(single.at(0).get<int64_t>()) == 0);
	for (const int64_t id : f.all)
		CHECK(f.groupOf(id) == group);

	// A duplicated track's events don't join the group of the originals.
	f.call("track.duplicate", {{"track", f.midiTrack}});
	const Json parts = f.call("project.get").at("midiParts");
	int inGroup = 0;
	for (const Json& part : parts)
		inGroup += part.at("group") == group ? 1 : 0;
	CHECK(inGroup == 1);
}

TEST_CASE("Group Editing on a folder overrides the groups of the events in it", "[unit]")
{
	Fixture f;
	f.group();
	const Json folder = f.call("track.add", {{"type", "folder"}, {"tracks", {f.midiTrack}}}).at("track").at("id");
	f.call("track.set", {{"track", folder}, {"groupEditing", true}});
	f.edit("event.move", {{"delta", 24000}});
	CHECK(f.span(f.audioPart) == Span{2.5, 3.5});
	CHECK(f.span(f.midiPart) == Span{1.0, 3.0});
	f.call("event.move", {{"events", {f.midiPart}}, {"delta", 24000}, {"wholeGroups", true}});
	CHECK(f.span(f.midiPart) == Span{1.5, 3.5});
	CHECK(f.span(f.event) == Span{1.5, 3.5});
}
