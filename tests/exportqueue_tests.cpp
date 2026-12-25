// SPDX-License-Identifier: GPL-3.0-or-later
// Project-saved mixdown queue definitions (#115, reference manual pp. 1490-1494).
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <utility>
#include <variant>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	struct Fixture
	{
		Fixture()
		{
			const Json project = call("project.get");
			for (const Json& bus : project.at("busses"))
				if (bus.at("mainMix") == true)
					output = bus.at("id");
			REQUIRE(!output.is_null());
		}

		Json call(const std::string& command, Json parameters = Json::object())
		{
			const auto result = client.call(command, std::move(parameters), std::chrono::seconds(60));
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const auto result = client.call(command, std::move(parameters));
			REQUIRE(!result.ok());
			return result.error;
		}

		Json settings(const std::string& name = "Mix") const
		{
			return {{"folder", (folder.path() / "exports").u8string()}, {"name", name}, {"channels", {output}},
				{"start", 1000}, {"end", 3001}};
		}

		Json entries() { return call("mixdown.queueGet").at("entries"); }
		void add(const Json& settings) { call("mixdown.queueAdd", {{"settings", settings}}); }

		test::TempDir folder;
		engine::Engine engine{audio::makeBackends(), folder.path() / "settings"};
		engine::Client client{engine};
		Json output;
	};
}

TEST_CASE("the export queue captures settings without a device or file writes", "[integration]")
{
	Fixture f;
	CHECK(f.entries().empty());
	const Json added = f.call("mixdown.queueAdd", {{"settings", f.settings()}});
	REQUIRE(added.at("entries").size() == 1);
	const Json entry = added.at("entries")[0];
	CHECK(entry.at("projectSampleRate") == 48000);
	const Json& settings = entry.at("settings");
	CHECK(settings.at("channels") == Json::array({f.output}));
	CHECK(settings.at("start") == 1000);
	CHECK(settings.at("end") == 3001);
	CHECK(settings.at("sampleRate") == 48000);
	CHECK(settings.at("format") == "wav");
	CHECK(settings.at("waveExtensible") == true);
	CHECK(settings.at("rf64") == true);
	CHECK(settings.at("sampleFormat") == "int24");
	CHECK(settings.at("channelMode") == "interleaved");
	CHECK(settings.at("conflicts") == "unique");
	CHECK(settings.at("dither") == false);
	CHECK(settings.at("tail") == 0);
	CHECK(settings.at("point") == "output");
	CHECK(f.entries() == added.at("entries"));
	CHECK(f.call("job.list").at("jobs").empty());
	CHECK(!std::filesystem::exists(f.folder.path() / "exports"));
	f.call("project.set", {{"sampleRate", 44100}});
	CHECK(f.entries()[0] == entry); // The range's original rate remains known after a project rate change.
	f.add(f.settings("Second"));
	CHECK(f.entries()[1].at("projectSampleRate") == 44100);
	CHECK(f.entries()[1].at("settings").at("sampleRate") == 44100);
}

TEST_CASE("the export queue updates and removes jobs in order with a limit of twenty", "[integration]")
{
	Fixture f;
	for (int i = 0; i < 20; ++i)
		f.add(f.settings("Job " + std::to_string(i)));
	const Json full = f.entries();
	REQUIRE(full.size() == 20);
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", f.settings("Extra")}}), ContainsSubstring("20"));
	CHECK(f.entries() == full);
	Json replacement = f.settings("Changed");
	replacement["format"] = "flac";
	replacement["sampleFormat"] = "int16";
	replacement["channelMode"] = "split";
	replacement["normalize"] = -6.0;
	replacement["dither"] = true;
	f.call("mixdown.queueUpdate", {{"index", 7}, {"settings", replacement}});
	Json updated = f.entries();
	CHECK(updated[7].at("settings").at("name") == "Changed");
	CHECK(updated[7].at("settings").at("format") == "flac");
	CHECK(updated[7].at("settings").at("normalize") == -6.0);
	CHECK(updated[7].at("settings").at("dither") == true);
	for (size_t i = 0; i < full.size(); ++i)
		if (i != 7)
			CHECK(updated[i] == full[i]);
	f.call("mixdown.queueRemove", {{"index", 3}});
	updated.erase(3);
	CHECK(f.entries() == updated);
	CHECK_THAT(f.fails("mixdown.queueRemove", {{"index", 19}}), ContainsSubstring("index"));
	CHECK_THAT(f.fails("mixdown.queueUpdate", {{"index", 19}, {"settings", replacement}}), ContainsSubstring("index"));
	f.call("mixdown.queueClear");
	CHECK(f.entries().empty());
	const Json revision = f.call("project.revision");
	f.call("mixdown.queueClear");
	CHECK(f.call("project.revision") == revision);
}

TEST_CASE("the export queue captures Broadcast Wave preference defaults", "[integration]")
{
	Fixture f;
	f.call("settings.set",
		{{"values",
			{{"audio.broadcastDescription", "Session"}, {"audio.broadcastAuthor", "Author"},
				{"audio.broadcastReference", "Reference"}}}});
	Json settings = f.settings();
	settings["broadcastWave"] = {{"author", "Explicit"}};
	f.add(settings);
	const Json expected = {{"description", "Session"}, {"author", "Explicit"}, {"reference", "Reference"}};
	CHECK(f.entries()[0].at("settings").at("broadcastWave") == expected);
	f.call("settings.set", {{"values", {{"audio.broadcastDescription", "Later"}}}});
	CHECK(f.entries()[0].at("settings").at("broadcastWave") == expected);
}

TEST_CASE("the export queue refuses invalid settings atomically", "[integration]")
{
	Fixture f;
	f.add(f.settings());
	const Json before = f.entries();
	Json settings = f.settings("Bad");
	const int invalid = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9);
	CAPTURE(invalid);
	switch (invalid)
	{
	case 0:
		settings["end"] = settings["start"];
		break;
	case 1:
		settings["channels"] = Json::array();
		break;
	case 2:
		settings["channels"] = Json::array({f.output, f.output});
		break;
	case 3:
		settings["channels"] = Json::array({999999});
		break;
	case 4:
		settings["name"] = "";
		break;
	case 5:
		settings["sampleRate"] = 1;
		break;
	case 6:
		settings["format"] = "flac";
		settings["sampleFormat"] = "float32";
		break;
	case 7:
		settings["normalize"] = 3;
		break;
	case 8:
		settings["format"] = "aiff";
		settings["broadcastWave"] = Json::object();
		break;
	case 9:
		settings["unexpected"] = true;
		break;
	default:
		FAIL("unknown case");
	}
	CHECK(!f.fails("mixdown.queueAdd", {{"settings", settings}}).empty());
	CHECK(!f.fails("mixdown.queueUpdate", {{"index", 0}, {"settings", settings}}).empty());
	CHECK(f.entries() == before);
	CHECK(!std::filesystem::exists(f.folder.path() / "exports"));
}

TEST_CASE("the export queue validates audio channels and render points", "[integration]")
{
	Fixture f;
	Json settings = f.settings();
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("channel").at("id");
	settings["channels"] = Json::array({midi});
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", settings}}), ContainsSubstring("audio"));
	settings = f.settings();
	settings["point"] = "source";
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", settings}}), ContainsSubstring("bus"));
	const Json mono = f.call("bus.add", {{"direction", "output"}, {"format", "mono"}}).at("bus").at("id");
	settings = f.settings();
	settings["channels"] = Json::array({mono});
	settings["channelMode"] = "leftRight";
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", settings}}), ContainsSubstring("left and right"));
	// Dry is a render point too, and a mono channel's complete signal path has its output bus's format.
	settings = f.settings();
	settings["processing"] = "dry";
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", settings}}), ContainsSubstring("bus"));
	settings["channels"] =
		Json::array({f.call("track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id")});
	settings["channelMode"] = "leftRight";
	CHECK_THAT(f.fails("mixdown.queueAdd", {{"settings", settings}}), ContainsSubstring("left and right"));
	CHECK(f.entries().empty());
	settings["processing"] = "completeSignalPath";
	f.add(settings);
	CHECK(f.entries().size() == 1);
}

TEST_CASE("the export queue is saved with the project and survives unrelated undo", "[integration]")
{
	Fixture f;
	const auto file = (f.folder.path() / "saved.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	CHECK(f.call("project.revision").at("modified") == false);
	f.call("audio.setDevice");
	const Json graph = f.call("graph.get");
	f.add(f.settings());
	CHECK(f.call("project.revision").at("modified") == true);
	CHECK(f.call("graph.get") == graph); // Queue settings don't publish or rebuild the audio graph.
	f.call("track.add", {{"type", "audio"}});
	f.call("history.undo");
	const Json saved = f.entries();
	CHECK(saved.size() == 1);
	f.call("project.save", {{"path", file}});
	const Json revision = f.call("project.revision");
	f.call("mixdown.queueUpdate", {{"index", 0}, {"settings", saved[0].at("settings")}});
	CHECK(f.call("project.revision") == revision); // A no-op doesn't mark the saved project modified.
	f.call("project.new");
	CHECK(f.entries().empty());
	f.call("project.load", {{"path", file}});
	CHECK(f.entries() == saved);
	CHECK(f.call("project.revision").at("modified") == false);
	CHECK(!f.fails("history.transaction", {{"commands", {{{"command", "mixdown.queueClear"}}}}}).empty());
	CHECK(f.entries() == saved);
}

TEST_CASE("the export queue announces only its bounded settings", "[integration]")
{
	Fixture f;
	while (f.client.poll())
	{
	}
	f.add(f.settings());
	bool found = false;
	while (const auto message = f.client.poll())
		if (const auto* event = std::get_if<engine::Event>(&*message);
			event != nullptr && event->name == "mixdown.queueChanged")
		{
			CHECK(event->data.at("entries") == f.entries());
			CHECK(!event->data.contains("tracks"));
			found = true;
		}
	CHECK(found);
}

TEST_CASE("the export queue loader tolerates old and malformed queue data", "[unit]")
{
	Fixture f;
	f.add(f.settings());
	Json json = f.call("project.get");
	json["exportQueue"].push_back({{"settings", {{"name", "broken"}}}, {"projectSampleRate", 48000}});
	const Json restored = engine::toJson(engine::projectFromJson(json));
	CHECK(restored.at("exportQueue") == f.entries());
	json.erase("exportQueue");
	CHECK(engine::toJson(engine::projectFromJson(json)).at("exportQueue").empty());
}

TEST_CASE("the saved export queue keeps missing channel references for repair", "[integration]")
{
	Fixture f;
	const Json added = f.call("track.add", {{"type", "audio"}});
	Json settings = f.settings();
	settings["channels"] = Json::array({added.at("channel").at("id")});
	f.add(settings);
	const Json entries = f.entries();
	f.call("track.remove", {{"track", added.at("track").at("id")}});
	CHECK(f.entries() == entries);
	const auto file = (f.folder.path() / "missing.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	CHECK(f.entries() == entries);
	CHECK_THAT(f.fails("mixdown.queueUpdate", {{"index", 0}, {"settings", settings}}), ContainsSubstring("channel"));
	f.call("mixdown.queueUpdate", {{"index", 0}, {"settings", f.settings("Repaired")}});
	CHECK(f.entries()[0].at("settings").at("channels") == Json::array({f.output}));
}

TEST_CASE("the last export's settings stay with the project without its range or an undo step", "[integration]")
{
	Fixture f;
	const auto last = [&f] { return f.call("mixdown.lastExport").at("settings"); };
	CHECK(last().is_null());
	const auto addTrack = [&f](const char* type) { return f.call("track.add", {{"type", type}}); };
	const Json lead = addTrack("audio");
	const Json markers = addTrack("marker");
	const Json folder = f.call("poolFolder.add", {{"name", "Stems"}}).at("folder").at("id");
	const Json undo = f.call("history.get");
	const Json revision = f.call("project.revision").at("revision");
	Json settings = f.settings("Stems");
	settings["channels"].push_back(lead.at("channel").at("id"));
	settings.update({{"markerChunk", {markers.at("track").at("id")}}, {"afterExport", "insertToPool"},
		{"poolFolder", folder}, {"sampleFormat", "int16"}, {"realTime", true}});
	f.call("mixdown.setLastExport", {{"settings", settings}});
	Json expected = settings;
	expected.erase("start");
	expected.erase("end");
	for (const auto& [key, value] : expected.items())
		CHECK(last().at(key) == value);
	CHECK(last().at("sampleRate") == 48000);
	CHECK(!last().contains("start"));
	CHECK(!last().contains("end"));
	CHECK(f.call("history.get") == undo);
	CHECK(f.call("project.revision").at("revision") != revision);

	const auto file = (f.folder.path() / "last.dawproject").u8string();
	const Json stored = last();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(last().is_null());
	f.call("project.load", {{"path", file}});
	CHECK(last() == stored);
	// One from a template doesn't export into the folder of the project that the template was made from.
	f.call("project.saveTemplate", {{"name", "Stems"}});
	f.call("project.new", {{"template", "Stems"}});
	CHECK(last().is_null());
	f.call("project.load", {{"path", file}});

	// Cycle markers are a range too, and what is gone is left out.
	settings.erase("start");
	settings.erase("end");
	settings["cycleMarkers"] = Json::array({12345});
	f.call("mixdown.setLastExport", {{"settings", settings}});
	CHECK(last() == stored);
	for (const Json& track : {lead, markers})
		f.call("track.remove", {{"track", track.at("track").at("id")}});
	f.call("poolFolder.remove", {{"folder", folder}});
	CHECK(last().at("channels") == Json::array({f.output}));
	CHECK(!last().contains("markerChunk"));
	CHECK(!last().contains("poolFolder"));

	settings["format"] = "flac"; // which has no marker chunk
	CHECK(!f.fails("mixdown.setLastExport", {{"settings", settings}}).empty());
	Json json = f.call("project.get");
	json["lastExport"] = "broken";
	CHECK(!engine::toJson(engine::projectFromJson(json)).contains("lastExport"));
}
