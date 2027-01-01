// SPDX-License-Identifier: GPL-3.0-or-later
// The list editor's side of the engine (#130, docs/features/list-editor.md): the editor views' content, key or list,
// and the selected controller events. tests/listeditor_ui_tests.cpp drives the list editor in the app.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	struct Fixture
	{
		Fixture()
		{
			track = call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1920}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			other = call("midiPart.add", {{"track", track}, {"position", 1920}, {"length", 1920}})
						.at("part")
						.at("id")
						.get<uint64_t>();
			const Json added = call("controller.add",
				{{"part", part},
					{"controllers",
						Json::array({{{"position", 0}, {"number", 7}, {"value", 0.5}},
							{{"position", 480}, {"type", "sysEx"}, {"data", {0xF0, 0x41, 0xF7}}}})}});
			volume = added.at("controllers").at(0).at("id").get<uint64_t>();
			sysEx = added.at("controllers").at(1).at("id").get<uint64_t>();
		}

		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const engine::Result result = client.call(command, std::move(parameters));
			REQUIRE(!result.ok());
			return result.error;
		}

		Json selected(uint64_t controller) const { return {{"part", part}, {"controller", controller}}; }

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
		uint64_t other = 0;
		uint64_t volume = 0;
		uint64_t sysEx = 0;
	};
}

TEST_CASE("an editor shows its parts in the key editor or the list editor", "[unit]")
{
	Fixture f;
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("content") == "key");
	// Open List Editor (reference manual p. 1243).
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "list"}}).at("content") ==
		"list");
	// Opening other parts, as following the project window's selection does, keeps the content.
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.other}}}).at("content") == "list");
	CHECK(f.call("editor.get", {{"editor", "lower"}}).at("content") == "key"); // each editor has its own
	CHECK(f.call("editor.set", {{"editor", "window"}, {"content", "key"}}).at("content") == "key");
	f.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	// A closed editor opens with the key editor again.
	CHECK(f.call("editor.close", {{"editor", "window"}}).at("content") == "key");
	// Also when editor.set gave the closed editor a content.
	CHECK(f.call("editor.set", {{"editor", "window"}, {"content", "list"}}).at("content") == "list");
	CHECK(f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}}).at("content") == "key");
	CHECK_THAT(f.fails("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "score"}}),
		ContainsSubstring("content"));
}

TEST_CASE("the list editor's selected controller events are view state of the editable parts", "[unit]")
{
	Fixture f;
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part, f.other}}, {"content", "list"}});
	const Json revision = f.call("project.revision");
	const Json history = f.call("history.get");
	const Json shown = f.call("editor.set",
		{{"editor", "window"},
			{"controllerSelection", {f.selected(f.sysEx), f.selected(f.volume), f.selected(f.sysEx)}}});
	CHECK(shown.at("controllerSelection") == Json::array({f.selected(f.sysEx), f.selected(f.volume)}));
	CHECK(f.call("project.revision") == revision);
	CHECK(f.call("history.get") == history);

	CHECK_THAT(f.fails("editor.set",
				   {{"editor", "window"}, {"controllerSelection", {{{"part", f.other}, {"controller", f.volume}}}}}),
		ContainsSubstring("has no controller"));
	f.call("editor.set", {{"editor", "window"}, {"editingMode", "activePart"}, {"activePart", f.other}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("controllerSelection").empty()); // no longer editable
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"controllerSelection", {f.selected(f.volume)}}}),
		ContainsSubstring("isn't editable"));

	// Removed controller events leave the selection, and so does everything when the editor closes.
	f.call("editor.set", {{"editor", "window"}, {"editingMode", "allParts"}});
	f.call("editor.set", {{"editor", "window"}, {"controllerSelection", {f.selected(f.sysEx), f.selected(f.volume)}}});
	f.call("controller.remove", {{"part", f.part}, {"controllers", {f.sysEx}}});
	CHECK(
		f.call("editor.get", {{"editor", "window"}}).at("controllerSelection") == Json::array({f.selected(f.volume)}));
	CHECK(f.call("editor.close", {{"editor", "window"}}).at("controllerSelection").empty());
}

TEST_CASE(
	"the list editor's window layout shows or hides the filters bar, the status line and the value display", "[unit]")
{
	Fixture f;
	// Set up Window Layout and Show/Hide Value Display (reference manual pp. 1244, 1249-1250): the filters bar and the
	// value display show at first, the status line doesn't.
	const Json view = f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "list"}});
	CHECK(view.at("showFilters") == true);
	CHECK(view.at("showValueDisplay") == true);
	CHECK(view.at("showStatusLine") == false);
	CHECK(f.call("editor.set", {{"editor", "window"}, {"showStatusLine", true}}).at("showStatusLine") == true);
	const Json history = f.call("history.get");
	const Json hidden =
		f.call("editor.set", {{"editor", "window"}, {"showFilters", false}, {"showValueDisplay", false}});
	CHECK(hidden.at("showFilters") == false);
	CHECK(hidden.at("showValueDisplay") == false);
	CHECK(f.call("history.get") == history); // view state
	// Each editor has its own (p. 1250), and closing it keeps them.
	CHECK(f.call("editor.get", {{"editor", "lower"}}).at("showFilters") == true);
	CHECK(f.call("editor.close", {{"editor", "window"}}).at("showValueDisplay") == false);
	CHECK(f.call("editor.set", {{"editor", "window"}, {"showFilters", true}}).at("showFilters") == true);
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showValueDisplay", "on"}}),
		ContainsSubstring("showValueDisplay"));
}

TEST_CASE("Show Part Borders is on in the key and drum editors at first and off in the list editor", "[unit]")
{
	// #2900, reference manual p. 1143: view state of each editor, one for the key and drum editors, one for the list's.
	Fixture f;
	const auto shows = [&](const char* content)
	{ return f.call("editor.set", {{"editor", "window"}, {"content", content}}).at("showPartBorders").get<bool>(); };
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	const Json history = f.call("history.get");
	CHECK(shows("key"));
	CHECK_FALSE(shows("list"));
	CHECK(f.call("editor.set", {{"editor", "window"}, {"showPartBorders", true}}).at("showPartBorders") == true);
	CHECK(shows("drum"));
	CHECK(f.call("editor.set", {{"editor", "window"}, {"showPartBorders", false}}).at("showPartBorders") == false);
	CHECK_FALSE(shows("key"));
	CHECK(shows("list"));
	CHECK(f.call("editor.get", {{"editor", "lower"}}).at("showPartBorders") == true);
	CHECK(f.call("history.get") == history);
}

TEST_CASE("controller events of every type can be muted, and a muted one plays nothing", "[unit]")
{
	// The list editor's mute tool mutes any event (reference manual p. 1255), not only notes and directions.
	Fixture f;
	const auto played = [&f]
	{
		const engine::RenderSnapshot& snapshot = f.engine.renderSnapshots().acquire();
		size_t count = 0;
		for (const engine::RenderChannel& channel : snapshot.channels)
			count += channel.controllers.size();
		return count;
	};
	REQUIRE(played() == 2); // the volume and the SysEx message
	const Json muted =
		f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", f.volume}, {"muted", true}}}}});
	CHECK(muted.at("controllers").at(0).at("muted") == true);
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", f.sysEx}, {"muted", true}}}}});
	CHECK(played() == 0);
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 960}, {"type", "pitchBend"}, {"value", 0.75}, {"muted", true}}}}});
	CHECK(added.at("controllers").at(0).at("muted") == true);
	CHECK(played() == 0);

	// Another type keeps the mute; unmuted, the event plays again and saves without it.
	const Json pitchBend =
		f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", f.volume}, {"type", "pitchBend"}}}}});
	CHECK(pitchBend.at("controllers").at(0).at("muted") == true);
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", f.volume}, {"muted", false}}}}});
	CHECK(played() == 1);
	const Json project = f.call("project.get");
	CHECK_FALSE(project.at("midiParts").at(0).at("controllers").at(0).contains("muted"));
	CHECK(project.at("midiParts").at(0).at("controllers").at(1).at("muted") == true);

	// Saved and loaded, the muted SysEx message and pitch bend stay muted.
	const test::TempDir dir;
	const std::string file = (dir.path() / "muted.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.call("project.get").at("midiParts") == project.at("midiParts"));

	// Merge MIDI in Loop takes what plays: the muted events stay behind, as muted notes do. A MIDI track is heard
	// through its MIDI output port (reference manual p. 1119), so give the track one.
	const Json track = f.call("project.get").at("tracks").at(0);
	f.call("channel.set", {{"channel", track.at("channel")}, {"midiPort", "dummy/out/Synth"}});
	const Json merged = f.call("midi.merge", {{"start", 0}, {"end", 48000}});
	const Json after = f.call("project.get");
	for (const Json& part : after.at("midiParts"))
		if (part.at("id") == merged.at("parts").at(0))
			CHECK(part.at("controllers").size() == 1);
}

TEST_CASE("an editor's ruler time format is view state of its own, following the project's at first", "[unit]")
{
	Fixture f;
	// The ruler starts in the project's time format (reference manual pp. 1132, 69): "project".
	const Json view = f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "list"}});
	CHECK(view.at("timeFormat") == "project");
	const Json history = f.call("history.get");
	// The ruler time format menu (p. 1132) gives the editor its own.
	CHECK(f.call("editor.set", {{"editor", "window"}, {"timeFormat", "seconds"}}).at("timeFormat") == "seconds");
	CHECK(f.call("history.get") == history);                                          // view state: no undo step
	CHECK(f.call("editor.get", {{"editor", "lower"}}).at("timeFormat") == "project"); // each editor its own
	CHECK(f.call("editor.set", {{"editor", "lower"}, {"timeFormat", "userFrames"}}).at("timeFormat") == "userFrames");
	// An in-place editor has its own too.
	const std::string inPlace = "inPlace:" + std::to_string(f.track);
	f.call("editor.inPlace", {{"tracks", {f.track}}, {"open", true}});
	CHECK(f.call("editor.get", {{"editor", inPlace}}).at("timeFormat") == "project");
	CHECK(f.call("editor.set", {{"editor", inPlace}, {"timeFormat", "samples"}}).at("timeFormat") == "samples");
	// Closing the editor keeps it, as the window layout's; "project" follows the project's again.
	CHECK(f.call("editor.close", {{"editor", "window"}}).at("timeFormat") == "seconds");
	CHECK(f.call("editor.set", {{"editor", "window"}, {"timeFormat", "project"}}).at("timeFormat") == "project");
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"timeFormat", "bars"}}), ContainsSubstring("timeFormat"));
}

TEST_CASE("the MIDI SysEx Editor reads the first message of a .syx file and writes one", "[unit]")
{
	Fixture f;
	const test::TempDir folder;
	const auto write = [](const std::filesystem::path& file, const std::vector<unsigned char>& bytes)
	{
		std::ofstream out(file, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	};
	// Only the first dump of the file (reference manual p. 1258), past whatever comes before it.
	const std::filesystem::path dumps = folder.path() / "dumps.syx";
	write(dumps, {0x00, 0xF0, 0x43, 0x10, 0x4C, 0xF7, 0xF0, 0x41, 0xF7});
	CHECK(f.call("midiFile.readSysex", {{"path", dumps.u8string()}}).at("data") ==
		Json::array({0xF0, 0x43, 0x10, 0x4C, 0xF7}));

	// Written as it is, and read back.
	const std::filesystem::path written = folder.path() / "written.syx";
	f.call("midiFile.writeSysex", {{"path", written.u8string()}, {"data", {0xF0, 0x7E, 0x01, 0xF7}}});
	std::ifstream in(written, std::ios::binary);
	const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	CHECK(bytes == std::vector<unsigned char>{0xF0, 0x7E, 0x01, 0xF7});
	CHECK(f.call("midiFile.readSysex", {{"path", written.u8string()}}).at("data") ==
		Json::array({0xF0, 0x7E, 0x01, 0xF7}));

	// A file without a whole message, a message without its F0 and F7 or with a byte over 7F, a file that isn't there.
	const std::filesystem::path broken = folder.path() / "broken.syx";
	write(broken, {0xF0, 0x43, 0x90, 0xF7});
	CHECK_THAT(f.fails("midiFile.readSysex", {{"path", broken.u8string()}}), ContainsSubstring("no SysEx message"));
	write(broken, {0x43, 0x10});
	CHECK_THAT(f.fails("midiFile.readSysex", {{"path", broken.u8string()}}), ContainsSubstring("no SysEx message"));
	CHECK_THAT(f.fails("midiFile.readSysex", {{"path", (folder.path() / "missing.syx").u8string()}}),
		ContainsSubstring("can't read"));
	CHECK_THAT(f.fails("midiFile.writeSysex", {{"path", written.u8string()}, {"data", {0x43, 0xF7}}}),
		ContainsSubstring("F0"));
	CHECK_THAT(f.fails("midiFile.writeSysex", {{"path", written.u8string()}, {"data", {0xF0, 0x80, 0xF7}}}),
		ContainsSubstring("0 to 127"));
}

TEST_CASE("text, lyrics and SMF events hold their text or bytes, have no channel and play nothing", "[unit]")
{
	// #719, reference manual pp. 1251-1253: the list editor's Text, Lyrics and SMF events, whose Attributes are their
	// text or bytes.
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "text"}, {"text", "Intro"}, {"channel", 3}},
					{{"position", 240}, {"type", "lyrics"}, {"text", ""}},
					{{"position", 960}, {"type", "smf"}, {"number", 0x7F}, {"data", {0x00, 0xFF}}}}}});
	const Json& events = added.at("controllers");
	const uint64_t text = events.at(0).at("id").get<uint64_t>();
	const uint64_t smf = events.at(2).at("id").get<uint64_t>();
	CHECK(events.at(0) == Json{{"id", text}, {"position", 0}, {"type", "text"}, {"text", "Intro"}});
	CHECK(events.at(1).at("text") == "");
	CHECK(events.at(2) == Json{{"id", smf}, {"position", 960}, {"type", "smf"}, {"number", 0x7F}, {"data", {0, 255}}});
	const engine::RenderSnapshot& snapshot = f.engine.renderSnapshots().acquire();
	size_t played = 0;
	for (const engine::RenderChannel& channel : snapshot.channels)
		played += channel.controllers.size();
	CHECK(played == 2); // the volume and the SysEx message

	// What controller.add refuses.
	const auto refused = [&f](const Json& controller)
	{ return f.fails("controller.add", {{"part", f.part}, {"controllers", Json::array({controller})}}); };
	CHECK_THAT(refused({{"position", 0}, {"type", "text"}}), ContainsSubstring("text is required"));
	CHECK_THAT(refused({{"position", 0}, {"type", "smf"}}), ContainsSubstring("number is required"));
	CHECK_THAT(refused({{"position", 0}, {"type", "smf"}, {"number", 0x2F}}), ContainsSubstring("end of track"));
	CHECK_THAT(refused({{"position", 0}, {"type", "smf"}, {"number", 128}}), ContainsSubstring("number"));
	CHECK_THAT(
		refused({{"position", 0}, {"type", "smf"}, {"number", 1}, {"data", {256}}}), ContainsSubstring("0 to 255"));

	// controller.set changes the text, the meta type and the bytes, and refuses what the type doesn't have.
	f.call("controller.set",
		{{"part", f.part},
			{"controllers", {{{"id", text}, {"text", "Chorus"}}, {{"id", smf}, {"number", 0x21}, {"data", {1}}}}}});
	const Json project = f.call("project.get");
	const Json& controllers = project.at("midiParts").at(0).at("controllers");
	const auto find = [&controllers](uint64_t id)
	{
		for (const Json& each : controllers)
			if (each.at("id") == id)
				return each;
		return Json();
	};
	CHECK(find(text).at("text") == "Chorus");
	CHECK(find(smf).at("number") == 0x21);
	CHECK(find(smf).at("data") == Json{1});
	CHECK_THAT(f.fails("controller.set", {{"part", f.part}, {"controllers", {{{"id", text}, {"channel", 2}}}}}),
		ContainsSubstring("doesn't apply to text events"));

	// Saved and loaded, they stay.
	const test::TempDir dir;
	const std::string file = (dir.path() / "text.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.call("project.get").at("midiParts") == project.at("midiParts"));
}
