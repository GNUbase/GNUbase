// SPDX-License-Identifier: GPL-3.0-or-later
// What the transport keeps (#2881, docs/features/playback.md): the cursor, locators, cycle, punch points and roll in
// the project file, their musical positions through tempo changes, and its modes over restarts.
#include "engine/audio/transport.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace graph = gnubase::engine::graph;
namespace timing = gnubase::time;

namespace
{
	constexpr timing::Ticks g_bar = 4 * timing::g_ticksPerQuarter;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	int64_t samplesAt(timing::Ticks ticks, double bpm, double rate = 48000.0)
	{
		return timing::TempoMap(bpm).toSamples(ticks, rate);
	}

	Json changedState()
	{
		return {{"left", 96000}, {"right", 192000}, {"cycle", true}, {"lockPunchToLocators", false},
			{"punchInPosition", 120000}, {"punchOutPosition", 144000}, {"punchIn", true}, {"punchOut", true},
			{"preRoll", true}, {"preRollAmount", 24000}, {"postRoll", true}, {"postRollAmount", 12000}};
	}

	// The parts of the transport's status that a project keeps.
	Json kept(Client& client)
	{
		const Json status = run(client, "transport.get");
		Json state = {{"position", status.at("position")}};
		const Json changed = changedState();
		for (const auto& [key, value] : changed.items())
			state[key] = status.at(key);
		return state;
	}

	void setTempo(Client& client, double bpm)
	{
		run(client, "tempo.add", {{"position", 0}, {"bpm", bpm}});
	}

	struct Session
	{
		explicit Session(const std::filesystem::path& settings) : engine(gnubase::audio::makeBackends(), settings) {}

		Engine engine;
		Client client{engine};
	};
}

TEST_CASE("a project keeps its locators, cycle, cursor and punch settings, and others don't get them", "[integration]")
{
	const test::TempDir dir;
	const std::string song = (dir.path() / "Song.dawproject").u8string();
	const std::string plain = (dir.path() / "Plain.dawproject").u8string();
	Json state = changedState();
	state["position"] = 100001; // on no grid
	Json defaults;
	{
		Session session(dir.path() / "settings");
		Client& client = session.client;
		const bool device = GENERATE_COPY(false, true);
		if (device)
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		defaults = kept(client);
		run(client, "project.save", {{"path", plain}});
		run(client, "transport.set", changedState());
		run(client, "transport.locate", {{"position", 100001}});
		CHECK(run(client, "history.get").at("steps").empty()); // no undo step
		CHECK(run(client, "project.revision").at("modified") == false);
		run(client, "project.save", {{"path", song}});

		run(client, "project.new");
		CHECK(kept(client) == defaults);
		run(client, "project.load", {{"path", song}});
		CHECK(kept(client) == state);
		const auto announced = test::waitForEvent(client, "transport.changed");
		REQUIRE(announced);
		run(client, "project.load", {{"path", plain}});
		CHECK(kept(client) == defaults);
	}
	Session session(dir.path() / "settings");
	run(session.client, "project.load", {{"path", song}});
	CHECK(kept(session.client) == state);
}

TEST_CASE("a project file without the transport's state starts at the defaults", "[integration]")
{
	const test::TempDir dir;
	Session session(dir.path() / "settings");
	Client& client = session.client;
	const Json defaults = kept(client);
	const std::string file = (dir.path() / "Song.dawproject").u8string();
	const auto change = [&client]
	{
		run(client, "transport.set", changedState());
		run(client, "transport.locate", {{"position", 4800}});
	};
	change();
	run(client, "project.save", {{"path", file}});
	auto entries = test::readZip(file);
	if (GENERATE(false, true))
	{
		// As another application writes it: the project comes from project.xml.
		REQUIRE(entries.erase("gnubase.json") == 1);
	}
	else
	{
		// As GNUbase wrote it before it kept the transport.
		Json extension = Json::parse(entries.at("gnubase.json"));
		REQUIRE(extension.at("project").erase("transport") == 1);
		entries["gnubase.json"] = extension.dump();
	}
	test::writeZip(file, entries);
	REQUIRE(kept(client) != defaults);
	run(client, "project.load", {{"path", file}});
	CHECK(kept(client) == defaults);
}

TEST_CASE("a project template keeps the transport's state", "[integration]")
{
	const test::TempDir dir;
	Session session(dir.path() / "settings");
	Client& client = session.client;
	run(client, "transport.set", changedState());
	run(client, "project.saveTemplate", {{"name", "With"}});
	run(client, "project.new");
	run(client, "project.new", {{"template", "With"}});
	CHECK(kept(client).at("right") == 192000);
}

TEST_CASE("a tempo change keeps the cursor, locators and punch points at their bars", "[integration]")
{
	const test::TempDir dir;
	Session session(dir.path() / "settings");
	Client& client = session.client;
	if (GENERATE(false, true))
		run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "transport.set",
		{{"left", samplesAt(4 * g_bar, 120.0)}, {"right", samplesAt(8 * g_bar, 120.0)}, {"lockPunchToLocators", false},
			{"punchInPosition", samplesAt(5 * g_bar, 120.0)}, {"punchOutPosition", samplesAt(6 * g_bar, 120.0)}});
	run(client, "transport.locate", {{"position", samplesAt(2 * g_bar, 120.0)}});
	run(client, "project.set", {{"tempoTrackActive", true}});
	for (const double bpm : {133.7, 61.3, 97.1, 250.0, 120.0})
	{
		INFO(bpm);
		setTempo(client, bpm);
		const Json status = run(client, "transport.get");
		CHECK(status.at("position") == samplesAt(2 * g_bar, bpm));
		CHECK(status.at("left") == samplesAt(4 * g_bar, bpm));
		CHECK(status.at("right") == samplesAt(8 * g_bar, bpm));
		CHECK(status.at("punchInPosition") == samplesAt(5 * g_bar, bpm));
		CHECK(status.at("punchOutPosition") == samplesAt(6 * g_bar, bpm));
	}
	// A tempo event after them moves none of them, and a new time signature neither.
	const Json before = run(client, "transport.get");
	run(client, "tempo.add", {{"position", 20 * g_bar}, {"bpm", 90}});
	run(client, "signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	CHECK(run(client, "transport.get").at("left") == before.at("left"));
	CHECK(run(client, "transport.get").at("position") == before.at("position"));
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "history.undo"); // to 250 BPM
	CHECK(run(client, "transport.get").at("right") == samplesAt(8 * g_bar, 250.0));
}

TEST_CASE("a tempo change while cycling keeps the loop points sample-exact", "[integration]")
{
	const test::TempDir dir;
	Session session(dir.path() / "settings");
	Client& client = session.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "transport.set",
		{{"left", samplesAt(g_bar / 4, 120.0)}, {"right", samplesAt(g_bar / 2, 120.0)}, {"cycle", true}});
	run(client, "transport.locate", {{"target", "leftLocator"}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 6400}});
	setTempo(client, 150.0);
	const int64_t left = samplesAt(g_bar / 4, 150.0);
	const int64_t right = samplesAt(g_bar / 2, 150.0);
	// The cursor is as far into the beat as before: 6400 samples at 120 BPM are 5120 at 150.
	CHECK(run(client, "transport.get").at("position") == left + 5120);
	const int64_t laps = run(client, "transport.get").at("laps").get<int64_t>();
	run(client, "audio.render", {{"frames", (right - left - 5120) + (3 * (right - left)) + 100}});
	const Json status = run(client, "transport.get");
	CHECK(status.at("laps") == laps + 4);
	CHECK(status.at("position") == left + 100);
}

TEST_CASE("the audio thread takes a new tempo with the program that brings it", "[unit]")
{
	Transport transport(64);
	TransportSettings settings;
	settings.left = 24000;
	settings.right = 48000;
	settings.cycle = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(24000));
	REQUIRE(transport.play());
	transport.advance(64, nullptr, 1);
	REQUIRE(transport.retime(std::make_shared<const Retiming>(
		Retiming{timing::TempoMap(120.0), 48000.0, timing::TempoMap(60.0), 48000.0, 2})));
	CHECK(transport.settings().left == 48000);
	CHECK(transport.position() == 48128); // where it goes, before the audio thread took it

	const graph::TransportBlock& before = transport.advance(64, nullptr, 1); // the old program still plays
	REQUIRE(before.segmentCount == 1);
	CHECK(before.segments[0].position == 24064);
	const graph::TransportBlock& after = transport.advance(64, nullptr, 2);
	REQUIRE(after.segmentCount == 1);
	CHECK(after.segments[0].position == 48256); // 24128 at 120 BPM
	CHECK(transport.position() == 48320);
}

TEST_CASE(
	"a count-in to a recording from a position of its own ends at the same musical position in a new tempo", "[unit]")
{
	Transport transport(64);
	graph::CountIn countIn;
	countIn.length = 128;
	REQUIRE(transport.record(true, countIn, 24000)); // as from the left locator
	transport.advance(64, nullptr, 1);
	REQUIRE(transport.countingIn());
	REQUIRE(transport.retime(std::make_shared<const Retiming>(
		Retiming{timing::TempoMap(120.0), 48000.0, timing::TempoMap(60.0), 48000.0, 2})));
	CHECK(transport.playStart() == 48000);
	transport.advance(64, nullptr, 2);
	const graph::TransportBlock& block = transport.advance(64, nullptr, 2);
	REQUIRE(block.segmentCount == 1);
	CHECK(block.segments[0].position == 48000);
	CHECK(transport.recordingNow());
	CHECK(transport.recordedFrom() == 48000);
}

TEST_CASE("the start mode, return to start and the record modes are kept over a restart", "[integration]")
{
	const test::TempDir dir;
	const Json modes = {{"startMode", "cycleStart"}, {"returnToStart", true}, {"audioRecordMode", "replace"},
		{"midiRecordMode", "merge"}, {"midiCycleRecordMode", "stacked"}};
	{
		Session session(dir.path() / "settings");
		run(session.client, "transport.set", modes);
		run(session.client, "project.new"); // they are the user's, not the project's
	}
	Session session(dir.path() / "settings");
	const Json status = run(session.client, "transport.get");
	for (const auto& [key, value] : modes.items())
		CHECK(status.at(key) == value);
	// A change of the setting reaches the transport too.
	run(session.client, "settings.set", {{"key", "transport.startMode"}, {"value", "cursor"}});
	CHECK(run(session.client, "transport.get").at("startMode") == "cursor");
	// Return to Start Position on Stop in the Transport menu toggles it.
	run(session.client, "transport.toggle", {{"setting", "returnToStart"}});
	CHECK(run(session.client, "settings.get", {{"key", "transport.returnToStart"}}).at("value") == false);
	CHECK(test::waitForEvent(session.client, "transport.changed").has_value());
}
