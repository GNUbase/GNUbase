// SPDX-License-Identifier: GPL-3.0-or-later
// The metronome and count-in (#101): settings and their persistence, the click across tempo and signature changes
// (golden file), click patterns, count-ins, the MIDI click, click outputs and sample sounds.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/metronome/clicks.h"
#include "engine/metronome/metronome.h"
#include "engine/midifile/smf.h"
#include "scripting/runtime.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
namespace test = gnubase::test;

namespace
{
	constexpr double g_rate = 16000.0;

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
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId channelOf(Client& client, ObjectId track)
	{
		ObjectId channel = 0;
		const Json project = run(client, "project.get");
		for (const Json& t : project.at("tracks"))
			if (t.at("id").get<ObjectId>() == track)
				channel = t.at("channel").get<ObjectId>();
		REQUIRE(channel != 0);
		return channel;
	}

	std::vector<float> capture(Client& client, int channel, int64_t frames)
	{
		return run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	// A tempo track at 480 ticks per quarter: tempo changes (tick, BPM) and signature changes (tick, numerator,
	// denominator), imported into the project with midiFile.import.
	struct Signature
	{
		int64_t tick = 0;
		int numerator = 4;
		int denominator = 4;
	};

	void importTempo(Client& client, const test::TempDir& dir, const std::vector<std::pair<int64_t, double>>& tempo,
		const std::vector<Signature>& signatures)
	{
		namespace smf = gnubase::engine::midifile;
		smf::Track track;
		for (const auto& [tick, bpm] : tempo)
		{
			const auto micros = static_cast<uint32_t>(std::lround(60000000.0 / bpm));
			track.events.push_back(smf::metaEvent(tick, smf::g_metaTempo,
				{static_cast<uint8_t>(micros >> 16), static_cast<uint8_t>(micros >> 8), static_cast<uint8_t>(micros)}));
		}
		for (const Signature& signature : signatures)
		{
			uint8_t power = 0;
			while ((1 << power) < signature.denominator)
				++power;
			track.events.push_back(smf::metaEvent(
				signature.tick, smf::g_metaTimeSignature, {static_cast<uint8_t>(signature.numerator), power, 24, 8}));
		}
		std::stable_sort(track.events.begin(), track.events.end(),
			[](const smf::Event& a, const smf::Event& b) { return a.tick < b.tick; });
		track.end = track.events.back().tick;
		smf::File file;
		file.tracks.push_back(std::move(track));
		const std::filesystem::path path = dir.path() / "tempo.mid";
		smf::save(file, path.u8string());
		run(client, "midiFile.import", {{"path", path.u8string()}, {"tempo", true}, {"markers", false}});
	}

	// A project at 16 kHz on the dummy device.
	struct Session
	{
		explicit Session(int blockSize = 128, int outputChannels = 2)
		{
			run(client, "project.set", {{"sampleRate", g_rate}});
			run(client, "audio.setDevice",
				{{"sampleRate", g_rate}, {"blockSize", blockSize}, {"inputChannels", 0},
					{"outputChannels", outputChannels}, {"captureSeconds", 6}});
		}

		Engine engine;
		Client client{engine};
	};

	// A click's frame and its peak.
	struct Onset
	{
		int64_t frame = 0;
		float peak = 0.0f;
	};

	// Where sounds start after silence: a beep's first sample is 0, its second one isn't.
	std::vector<Onset> onsets(const std::vector<float>& audio)
	{
		std::vector<Onset> result;
		size_t quiet = 1000;
		for (size_t i = 0; i + 1 < audio.size(); ++i)
		{
			if (audio[i] != 0.0f)
			{
				if (quiet >= 100)
					result.push_back({static_cast<int64_t>(i) - 1, 0.0f});
				result.back().peak = std::max(result.back().peak, std::abs(audio[i]));
				quiet = 0;
			}
			else
			{
				++quiet;
			}
		}
		return result;
	}

	std::vector<int64_t> framesOf(const std::vector<Onset>& clicks)
	{
		std::vector<int64_t> frames;
		frames.reserve(clicks.size());
		for (const Onset& click : clicks)
			frames.push_back(click.frame);
		return frames;
	}

	// 4/4 at 240 BPM (a beat is 4000 frames at 16 kHz), 3/4 from bar 1, 4/4 again from bar 2 (frame 28000).
	void countInProject(Session& session, const test::TempDir& dir)
	{
		importTempo(session.client, dir, {{0, 240.0}}, {{0, 4, 4}, {1920, 3, 4}, {3360, 4, 4}});
	}
}

TEST_CASE("the click pattern library groups editable presets by signature without editing the project", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json project = run(client, "project.get");
	const Json history = run(client, "history.get");
	const Json transport = run(client, "transport.get");
	const Json initial = run(client, "metronome.patternLibrary");
	CHECK(initial.at("signatures") ==
		Json::array({{{"numerator", 4}, {"denominator", 4}, {"default", "Default"},
			{"patterns", {{{"name", "Default"}, {"accents", {1, 2, 2, 2}}}}}}}));
	run(client, "metronome.addPatternSignature", {{"numerator", 7}, {"denominator", 8}});
	run(client, "metronome.savePatternPreset",
		{{"numerator", 7}, {"denominator", 8}, {"name", "Grouped"}, {"accents", {1, 0, 3, 4, 2, 0, 2}}});
	// Names are local to a signature, and saving an existing name replaces just that pattern.
	run(client, "metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Grouped"}, {"accents", {1, 3, 3}}});
	run(client, "metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Grouped"}, {"accents", {1, 4, 0}}});
	run(client, "metronome.renamePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Grouped"}, {"newName", "Triplet"}});
	const Json before = run(client, "metronome.patternLibrary");
	CHECK(before.at("signatures")[0].at("patterns")[1].at("accents") == Json::array({1, 4, 0}));
	CHECK(before.at("signatures")[1].at("patterns")[1].at("name") == "Grouped");
	for (const Json& bad : {Json{{"numerator", 0}, {"denominator", 4}}, Json{{"numerator", 4}, {"denominator", 3}}})
		reject(client, "metronome.addPatternSignature", bad);
	for (const Json& accents :
		{Json::array(), Json::array({5}), Json::array({-1}), Json::array({1.5}), Json(std::vector<int>(65, 2))})
		reject(client, "metronome.savePatternPreset",
			{{"numerator", 4}, {"denominator", 4}, {"name", "Bad"}, {"accents", accents}});
	reject(client, "metronome.renamePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Default"}, {"newName", "Triplet"}});
	CHECK(run(client, "metronome.patternLibrary") == before);
	CHECK(run(client, "project.get") == project);
	CHECK(run(client, "history.get") == history);
	CHECK(run(client, "transport.get") == transport);
	// Factory patterns can be renamed and removed too (reference manual pp. 320, 329).
	run(client, "metronome.renamePatternPreset",
		{{"numerator", 7}, {"denominator", 8}, {"name", "Default"}, {"newName", "Straight"}});
	run(client, "metronome.removePatternPreset", {{"numerator", 4}, {"denominator", 4}, {"name", "Default"}});
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("patterns").size() == 1);
}

TEST_CASE(
	"the click pattern library preserves concurrent saves and removed factory patterns across restart", "[integration]")
{
	const test::TempDir dir;
	{
		Engine first(gnubase::audio::makeBackends(), dir.path());
		Client a(first);
		Engine second(gnubase::audio::makeBackends(), dir.path());
		Client b(second);
		run(a, "metronome.removePatternPreset", {{"numerator", 4}, {"denominator", 4}, {"name", "Default"}});
		run(b, "metronome.savePatternPreset",
			{{"numerator", 7}, {"denominator", 8}, {"name", "Seven"}, {"accents", {1, 2, 3}}});
		run(a, "metronome.savePatternPreset",
			{{"numerator", 3}, {"denominator", 4}, {"name", "Three"}, {"accents", {1, 4, 0}}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json library = run(client, "metronome.patternLibrary");
	REQUIRE(library.at("signatures").size() == 3);
	CHECK(library.at("signatures")[0].at("numerator") == 3);
	CHECK(library.at("signatures")[1].at("patterns").empty());
	CHECK(library.at("signatures")[2].at("patterns")[1].at("name") == "Seven");
	CHECK(library.at("file") == (dir.path() / "metronome-patterns.json").u8string());
	run(client, "project.new");
	CHECK(run(client, "metronome.patternLibrary") == library);
}

TEST_CASE("the click pattern library retains unreadable entries when saving readable patterns", "[integration]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "metronome-patterns.json";
	const Json future = {{"name", "Future"}, {"accents", {1, 5}}, {"extension", true}};
	{
		std::ofstream stream(file);
		stream << Json{{"version", 1}, {"values", {{"metronome.patternLibrary", {{"4/4", {future}}}}}}};
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json library = run(client, "metronome.patternLibrary");
	CHECK(library.at("problems").size() == 1);
	CHECK(library.at("signatures")[0].at("patterns").empty());
	reject(client, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", "Future"}});
	CHECK(run(client, "metronome.patternLibrary") == library);
	run(client, "metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Valid"}, {"accents", {1, 4}}});
	CHECK(Json::parse(test::readText(file)).at("values").at("metronome.patternLibrary").at("4/4")[0] == future);
	reject(client, "metronome.renamePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Future"}, {"newName", "Renamed"}});
	run(client, "metronome.removePatternPreset", {{"numerator", 4}, {"denominator", 4}, {"name", "Future"}});
	CHECK(run(client, "metronome.patternLibrary").at("problems").empty());
}

TEST_CASE("new projects copy the chosen click pattern defaults without changing existing projects", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Three"}, {"accents", {1, 4, 0}}});
	run(client, "metronome.savePatternPreset",
		{{"numerator", 7}, {"denominator", 8}, {"name", "Seven"}, {"accents", {1, 3}}});
	const Json project = run(client, "project.get");
	const Json history = run(client, "history.get");
	const Json transport = run(client, "transport.get");
	for (const Json& parameters : {Json{{"numerator", 4}, {"denominator", 4}, {"name", "Three"}},
			 Json{{"numerator", 7}, {"denominator", 8}, {"name", "Seven"}}})
		run(client, "metronome.setDefaultPattern", parameters);
	CHECK(run(client, "project.get") == project);
	CHECK(run(client, "history.get") == history);
	CHECK(run(client, "transport.get") == transport);
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("default") == "Three");
	run(client, "project.new");
	const Json patterns = Json::array({{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 4, 0}}},
		{{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3}}}});
	CHECK(run(client, "metronome.get").at("patterns") == patterns);
	// A later signature change uses the defaults copied at creation, not the current library.
	run(client, "metronome.savePatternPreset",
		{{"numerator", 7}, {"denominator", 8}, {"name", "Seven"}, {"accents", {1, 0, 4}}});
	run(client, "project.set", {{"signature", {{"numerator", 7}, {"denominator", 8}}}});
	CHECK(run(client, "metronome.get").at("patterns") == patterns);
	const test::TempDir dir;
	const std::string file = (dir.path() / "existing.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("patterns")[1].at("accents") == Json::array({1, 0, 4}));
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "metronome.get").at("patterns") == patterns);
}

TEST_CASE("click pattern defaults follow renaming and replacement and fall back safely after removal", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("default") == "Default");
	run(client, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", "Default"}});
	run(client, "metronome.renamePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Default"}, {"newName", "Renamed"}});
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("default") == "Renamed");
	run(client, "metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Renamed"}, {"accents", {1, 0}}});
	const Json before = run(client, "metronome.patternLibrary");
	reject(client, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", "Missing"}});
	reject(client, "metronome.setDefaultPattern", {{"numerator", 0}, {"denominator", 4}, {"name", "Renamed"}});
	CHECK(run(client, "metronome.patternLibrary") == before);
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("patterns")[0].at("accents") == Json::array({1, 0}));
	run(client, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", nullptr}});
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("default").is_null());
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("patterns").empty());
	run(client, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", "Renamed"}});
	run(client, "metronome.removePatternPreset", {{"numerator", 4}, {"denominator", 4}, {"name", "Renamed"}});
	CHECK(run(client, "metronome.patternLibrary").at("signatures")[0].at("default").is_null());
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("patterns").empty());
}

TEST_CASE("click pattern defaults survive restart and concurrent library changes", "[integration]")
{
	const test::TempDir dir;
	{
		Engine first(gnubase::audio::makeBackends(), dir.path());
		Client a(first);
		Engine second(gnubase::audio::makeBackends(), dir.path());
		Client b(second);
		run(a, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 3, 0, 4}}});
		run(a, "project.saveTemplate", {{"name", "Own Click"}});
		run(a, "metronome.savePatternPreset",
			{{"numerator", 4}, {"denominator", 4}, {"name", "Three"}, {"accents", {1, 0, 4}}});
		run(b, "metronome.savePatternPreset",
			{{"numerator", 7}, {"denominator", 8}, {"name", "Two"}, {"accents", {1, 3}}});
		run(a, "metronome.setDefaultPattern", {{"numerator", 4}, {"denominator", 4}, {"name", "Three"}});
		run(b, "metronome.setDefaultPattern", {{"numerator", 7}, {"denominator", 8}, {"name", "Two"}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json patterns = Json::array({{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 4}}},
		{{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3}}}});
	CHECK(run(client, "metronome.get").at("patterns") == patterns);
	run(client, "project.new", {{"template", "Own Click"}});
	CHECK(run(client, "metronome.get").at("patterns") ==
		Json::array({{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 3, 0, 4}}}}));
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("patterns") == patterns);
}

TEST_CASE("metronome sound presets store four audio accents without editing the project", "[integration]")
{
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(100, 0.1f);
	const auto path = dir.path() / "click.wav";
	test::writeWav(path, audio);
	Engine engine;
	Client client(engine);
	const Json project = run(client, "project.get");
	const Json transport = run(client, "transport.get");
	const Json history = run(client, "history.get");
	const Json factory = run(client, "metronome.soundPresets").at("presets");
	const auto lastEvent = [&client]()
	{
		Json names;
		for (;;)
		{
			const auto message = client.poll();
			if (!message.has_value())
				break;
			if (const auto* event = std::get_if<Event>(&message.value());
				event != nullptr && event->name == "metronome.soundPresetsChanged")
				names = event->data;
		}
		return names;
	};
	REQUIRE(factory.size() == 1);
	CHECK(factory[0].at("name") == "Default Sounds");
	CHECK(factory[0].at("factory") == true);
	CHECK(!factory[0].at("settings").contains("enabled"));
	CHECK(!factory[0].at("settings").contains("outputs"));
	const Json saved = run(client, "metronome.saveSoundPreset",
		{{"name", "Soft & bright"},
			{"settings",
				{{"sounds", "samples"}, {"level", -9}, {"beeps", {{{"frequency", 789.123456789}, {"level", -3}}}},
					{"samples", {{{"path", path.u8string()}, {"level", -4.5}}}}}}})
						   .at("preset");
	const Json& sounds = saved.at("settings");
	CHECK(lastEvent() == Json{{"presets", {"Soft & bright"}}});
	CHECK(sounds.at("beeps").size() == 4);
	CHECK(sounds.at("samples").size() == 4);
	CHECK(sounds.at("beeps")[0].at("frequency") == 789.123456789);
	CHECK(sounds.at("samples")[0].at("path") == path.u8string());
	CHECK(sounds.at("samples")[1].at("path").is_null());
	CHECK(run(client, "project.get") == project);
	CHECK(run(client, "transport.get") == transport);
	CHECK(run(client, "history.get") == history);
	for (const Json& invalid :
		{Json{{"level", 7}}, Json{{"enabled", false}}, Json{{"outputs", {1}}}, Json{{"beeps", {{{"frequency", 0}}}}}})
	{
		reject(client, "metronome.saveSoundPreset", {{"name", "Soft & bright"}, {"settings", invalid}});
	}
	CHECK_THAT(
		reject(client, "metronome.saveSoundPreset",
			{{"name", "Missing"}, {"settings", {{"samples", {{{"path", (dir.path() / "missing.wav").u8string()}}}}}}}),
		ContainsSubstring("can't open"));
	CHECK_THAT(
		reject(client, "metronome.saveSoundPreset", {{"name", ""}, {"settings", sounds}}), ContainsSubstring("name"));
	CHECK_THAT(reject(client, "metronome.saveSoundPreset", {{"name", "Default Sounds"}, {"settings", sounds}}),
		ContainsSubstring("factory"));
	CHECK_THAT(
		reject(client, "metronome.removeSoundPreset", {{"name", "Default Sounds"}}), ContainsSubstring("factory"));
	CHECK(lastEvent().is_null());
	CHECK(run(client, "metronome.soundPresets").at("presets") == Json::array({factory[0], saved}));
	// Loading through the existing settings command changes sounds, keeping destinations and other options.
	run(client, "metronome.set", {{"audio", sounds}});
	CHECK(run(client, "metronome.get").at("audio").at("enabled") == true);
	CHECK(run(client, "metronome.get").at("midi") == project.at("metronome").at("midi"));
	run(client, "metronome.saveSoundPreset", {{"name", "Soft & bright"}, {"settings", {{"level", -6}}}});
	CHECK(run(client, "metronome.soundPresets").at("presets").size() == 2);
	run(client, "metronome.removeSoundPreset", {{"name", "Soft & bright"}});
	CHECK(run(client, "metronome.soundPresets").at("presets") == factory);
	CHECK(lastEvent() == Json{{"presets", Json::array()}});
	CHECK_THAT(reject(client, "metronome.removeSoundPreset", {{"name", "Soft & bright"}}),
		ContainsSubstring("no click sound preset"));
}

TEST_CASE("metronome sound presets survive restart and preserve concurrent and unreadable entries", "[integration]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "metronome-sound-presets.json";
	const Json future = {{"name", "Future"}, {"settings", {{"future", true}}}};
	{
		std::ofstream stream(file);
		stream << Json{{"version", 1}, {"values", {{"metronome.soundPresets", Json::array({future})}}}};
	}
	{
		Engine first(gnubase::audio::makeBackends(), dir.path());
		Client a(first);
		Engine second(gnubase::audio::makeBackends(), dir.path());
		Client b(second);
		const Json listed = run(a, "metronome.soundPresets");
		CHECK(listed.at("file") == file.u8string());
		CHECK(listed.at("readOnly") == false);
		CHECK(listed.at("problems").size() == 1);
		run(a, "metronome.saveSoundPreset", {{"name", "One"}, {"settings", {{"level", -3}}}});
		run(b, "metronome.saveSoundPreset", {{"name", "Two"}, {"settings", {{"level", -6}}}});
		run(a, "metronome.saveSoundPreset", {{"name", "Three"}, {"settings", {{"level", -9}}}});
		CHECK(run(a, "metronome.soundPresets").at("presets").size() == 4);
		run(a, "project.new");
		CHECK(run(a, "metronome.soundPresets").at("presets").size() == 4);
	}
	Engine restarted(gnubase::audio::makeBackends(), dir.path());
	Client client(restarted);
	CHECK(run(client, "metronome.soundPresets").at("presets").size() == 4);
	const Json disk = Json::parse(test::readText(file));
	CHECK(disk.at("values").at("metronome.soundPresets")[0] == future);
	run(client, "metronome.removeSoundPreset", {{"name", "Future"}});
	CHECK(Json::parse(test::readText(file)).at("values").at("metronome.soundPresets").size() == 3);
}

TEST_CASE("newer metronome sound preset libraries stay read only", "[integration]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "metronome-sound-presets.json";
	const Json future = {{"version", 99}, {"values", {{"metronome.soundPresets", Json::array()}}}};
	{
		std::ofstream stream(file);
		stream << future;
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(run(client, "metronome.soundPresets").at("readOnly") == true);
	run(client, "metronome.saveSoundPreset", {{"name", "Memory"}, {"settings", Json::object()}});
	CHECK(run(client, "metronome.soundPresets").at("presets").size() == 2);
	CHECK(Json::parse(test::readText(file)) == future);
}

TEST_CASE("click audition plays a draft without editing the project or transport", "[integration]")
{
	Session session(GENERATE(64, 257));
	Client& client = session.client;
	const Json project = run(client, "project.get");
	const Json history = run(client, "history.get");
	const Json transport = run(client, "transport.get");
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == false);
	run(client, "metronome.audition", {{"enabled", true}, {"settings", {{"audio", {{"level", -12.0}}}}}});
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == true);
	run(client, "audio.render", {{"frames", 16000}});
	const auto clicks = onsets(capture(client, 0, 16000));
	CHECK(framesOf(clicks) == std::vector<int64_t>{0, 8000});
	REQUIRE(clicks.size() == 2);
	CHECK(clicks[0].peak < 0.26f);
	CHECK(clicks[0].peak > 0.01f);
	CHECK(run(client, "project.get") == project);
	CHECK(run(client, "history.get") == history);
	CHECK(run(client, "transport.get") == transport);
	CHECK_THAT(reject(client, "metronome.audition", {{"enabled", true}, {"settings", {{"audio", {{"level", 7.0}}}}}}),
		ContainsSubstring("level"));
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == true);
	run(client, "metronome.audition", {{"enabled", false}});
	run(client, "audio.render", {{"frames", 8000}});
	CHECK(onsets(capture(client, 0, 24000)).size() == 2);
	run(client, "metronome.audition", {{"enabled", true}});
	const test::TempDir dir;
	const Json job = run(client, "mixdown.export",
		{{"folder", dir.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 8000}, {"sampleFormat", "float32"}})
						 .at("job");
	const Json finished = test::waitForJob(client, job.at("id").get<uint64_t>());
	REQUIRE(finished.at("state") == "done");
	const auto exported = test::readWav(dir.path() / "mix.wav");
	CHECK(std::all_of(exported.samples.begin(), exported.samples.end(), [](float s) { return s == 0.0f; }));
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == true);
	run(client, "project.new");
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == false);
	run(client, "metronome.audition", {{"enabled", true}});
	run(client, "audio.reset");
	CHECK(run(client, "metronome.auditionStatus").at("enabled") == false);
}

TEST_CASE("click audition plays draft samples through draft audio outputs", "[integration]")
{
	const test::TempDir dir;
	Session session(128, 4);
	Client& client = session.client;
	const auto bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Click"}}).at("bus").at("id");
	test::Audio audio;
	audio.channels = 1;
	audio.sampleRate = static_cast<int>(g_rate);
	audio.samples.assign(100, 0.25f);
	const auto path = dir.path() / "click.wav";
	test::writeWav(path, audio);
	Json draft = {{"audio", {{"outputs", {bus}}, {"sounds", "samples"}, {"samples", {{{"path", path.u8string()}}}}}}};
	run(client, "metronome.audition", {{"enabled", true}, {"settings", draft}});
	run(client, "audio.render", {{"frames", 128}});
	const float level = 0.25f * static_cast<float>(std::pow(10.0, -3.0 / 20.0)); // mono pan law
	CHECK(std::abs(capture(client, 2, 128)[0] - level) < 0.000001f);
	CHECK(capture(client, 0, 128)[0] == 0.0f);
	// An empty output list resolves to the main mix, including when the project chooses a different bus.
	run(client, "metronome.audition", {{"enabled", false}});
	run(client, "metronome.set", {{"audio", {{"outputs", {bus}}}}});
	draft["audio"]["outputs"] = Json::array();
	run(client, "metronome.audition", {{"enabled", true}, {"settings", draft}});
	run(client, "audio.render", {{"frames", 128}});
	CHECK(std::abs(capture(client, 0, 256)[128] - level) < 0.000001f);
	CHECK(capture(client, 2, 256)[128] == 0.0f);
}

TEST_CASE("click audition replaces the normal click and stopping restores it", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 1, 1, 1}}});
	run(client, "transport.set", {{"metronome", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8000}});
	const auto normal = onsets(capture(client, 0, 8000));
	REQUIRE(normal.size() == 1);
	const Json settings = run(client, "metronome.get");
	run(client, "metronome.audition", {{"enabled", true}, {"settings", {{"audio", {{"level", -12.0}}}}}});
	run(client, "audio.render", {{"frames", 4000}});
	// An update keeps the audition's clock, rather than adding a click at the update's boundary.
	run(client, "metronome.audition", {{"enabled", true}, {"settings", {{"audio", {{"level", -6.0}}}}}});
	run(client, "audio.render", {{"frames", 8000}});
	run(client, "metronome.audition", {{"enabled", false}});
	run(client, "audio.render", {{"frames", 12000}});
	const auto clicks = onsets(capture(client, 0, 32000));
	CHECK(framesOf(clicks) == std::vector<int64_t>{0, 8000, 16000, 24000});
	REQUIRE(clicks.size() == 4);
	CHECK(std::abs((clicks[1].peak / normal[0].peak) - std::pow(10.0, -12.0 / 20.0)) < 0.001);
	CHECK(std::abs((clicks[2].peak / normal[0].peak) - std::pow(10.0, -6.0 / 20.0)) < 0.001);
	CHECK(clicks[3].peak > clicks[2].peak);
	CHECK(run(client, "metronome.get") == settings);
	CHECK(run(client, "transport.get").at("playing") == true);
	CHECK(run(client, "transport.get").at("position") == 32000);
}

TEST_CASE("click audition uses the cursor's tempo and signature in place of count-in clicks", "[integration]")
{
	const test::TempDir dir;
	Session session;
	Client& client = session.client;
	importTempo(client, dir, {{0, 120.0}, {1680, 240.0}, {1920, 60.0}}, {{0, 7, 8}, {1680, 3, 4}});
	run(client, "transport.locate", {{"position", 28000}});
	run(client, "metronome.set",
		{{"countIn",
			{{"enabled", true}, {"bars", 4}, {"signature", "custom"},
				{"customSignature", {{"numerator", 7}, {"denominator", 8}}}}}});
	run(client, "transport.record");
	const Json transport = run(client, "transport.get");
	REQUIRE(transport.at("countingIn") == true);
	run(client, "metronome.audition", {{"enabled", true}, {"settings", {{"audio", {{"level", -12.0}}}}}});
	CHECK(run(client, "transport.get") == transport);
	run(client, "audio.render", {{"frames", 20000}});
	const auto clicks = onsets(capture(client, 0, 20000));
	CHECK(framesOf(clicks) == std::vector<int64_t>{0, 4000, 8000, 12000, 16000});
	REQUIRE(clicks.size() == 5);
	CHECK(clicks[0].peak == clicks[3].peak); // 3/4: a new bar after three quarters
	CHECK(clicks[0].peak > clicks[1].peak);
	run(client, "metronome.audition", {{"enabled", false}});
	CHECK(run(client, "transport.get").at("countingIn") == true);
	run(client, "audio.render", {{"frames", 4000}});
	const auto restored = onsets(capture(client, 0, 24000));
	CHECK(framesOf(restored) == std::vector<int64_t>{0, 4000, 8000, 12000, 16000, 20000, 22000});
}

TEST_CASE("click audition keeps musical time at the device rate when it differs from the project", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"externallyClocked", true}, {"blockSize", 257}, {"inputChannels", 0},
			{"captureSeconds", 2}});
	run(client, "metronome.audition", {{"enabled", true}});
	run(client, "audio.render", {{"frames", 48000}});
	CHECK(framesOf(onsets(capture(client, 0, 48000))) == std::vector<int64_t>{0, 24000});
	CHECK(run(client, "transport.get").at("position") == 0);
}

TEST_CASE("click audition routes draft MIDI and releases its notes when stopped", "[integration]")
{
	Session session;
	Client& client = session.client;
	std::vector<ObjectId> instruments;
	for (int i = 0; i < 2; ++i)
	{
		const auto track = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
		instruments.push_back(channelOf(client, track));
		run(client, "channel.set", {{"channel", instruments.back()}, {"instrument", "noteProbe"}});
	}
	const Json draft = {{"audio", {{"enabled", false}}},
		{"midi", {{"enabled", true}, {"destination", instruments[0]}, {"notes", {{{"note", 60}}}}}}};
	run(client, "metronome.audition", {{"enabled", true}, {"settings", draft}});
	run(client, "audio.render", {{"frames", 128}});
	Json rerouted = draft;
	rerouted["midi"]["destination"] = instruments[1];
	run(client, "metronome.audition", {{"enabled", true}, {"settings", rerouted}});
	run(client, "audio.render", {{"frames", 8000}});
	run(client, "metronome.audition", {{"enabled", false}});
	run(client, "audio.render", {{"frames", 128}});
	const auto count = capture(client, 0, 8256);
	CHECK(count[127] == 1.0f);
	CHECK(count[128] == 0.0f); // the old instrument releases the note on rerouting
	CHECK(count[8000] == 1.0f);
	CHECK(count[8127] == 1.0f);
	CHECK(count[8128] == 0.0f); // Stop releases the draft's instrument too
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(run(client, "metronome.get").at("midi").at("enabled") == false);
}

TEST_CASE("metronome.set changes the given settings, checks them and is no undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json defaults = run(client, "metronome.get");
	CHECK(!defaults.contains("click")); // the switch is transport.set metronome
	CHECK(defaults.at("audio").at("outputs") == Json::array());
	CHECK(defaults.at("countIn").at("bars") == 1);
	CHECK(defaults.at("patterns") == Json::array());

	const auto output =
		run(client, "bus.add", {{"direction", "output"}, {"name", "Click"}}).at("bus").at("id").get<ObjectId>();
	const auto track = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	const ObjectId instrument = channelOf(client, track);
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json set = run(client, "metronome.set",
		{{"whilePlaying", false},
			{"audio",
				{{"outputs", {output}}, {"level", -3.0}, {"sounds", "samples"},
					{"beeps", {Json::object(), {{"frequency", 440.0}}}}}},
			{"midi", {{"enabled", true}, {"destination", instrument}, {"channel", 10}, {"notes", {{{"note", 37}}}}}},
			{"countIn",
				{{"enabled", true}, {"bars", 2}, {"signature", "custom"},
					{"customSignature", {{"numerator", 7}, {"denominator", 8}}}}},
			{"patterns", {{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3, 4}}}}}});
	CHECK(set == run(client, "metronome.get"));
	CHECK(test::waitForEvent(client, "metronome.changed", [&set](const Json& data) { return data == set; }));
	CHECK(set.at("whilePlaying") == false);
	CHECK(set.at("whileRecording") == true);
	CHECK(set.at("audio").at("outputs") == Json::array({output}));
	CHECK(set.at("audio").at("level") == -3.0);
	CHECK(set.at("audio").at("sounds") == "samples");
	CHECK(set.at("audio").at("beeps")[0] == defaults.at("audio").at("beeps")[0]);
	CHECK(set.at("audio").at("beeps")[1].at("frequency") == 440.0);
	CHECK(set.at("audio").at("beeps")[1].at("level") == defaults.at("audio").at("beeps")[1].at("level"));
	CHECK(set.at("midi").at("destination") == instrument);
	CHECK(set.at("midi").at("channel") == 10);
	CHECK(set.at("midi").at("notes")[0].at("note") == 37);
	CHECK(set.at("midi").at("notes")[0].at("velocity") == 1.0);
	CHECK(set.at("countIn").at("signature") == "custom");
	CHECK(set.at("countIn").at("customSignature").at("numerator") == 7);
	CHECK(set.at("patterns").size() == 1);
	CHECK(run(client, "history.get").at("steps").size() == steps);

	// Patterns per signature, kept sorted; no accents go back to the default.
	run(client, "metronome.setPattern", {{"numerator", 6}, {"denominator", 8}, {"accents", {1, 0, 0, 2, 0, 0}}});
	run(client, "metronome.setPattern", {{"numerator", 3}, {"denominator", 4}, {"accents", {1, 2, 2}}});
	Json patterns = run(client, "metronome.get").at("patterns");
	CHECK(test::waitForEvent(
		client, "metronome.changed", [&patterns](const Json& data) { return data.at("patterns") == patterns; }));
	REQUIRE(patterns.size() == 3);
	CHECK(patterns[0].at("numerator") == 3);
	CHECK(patterns[1].at("numerator") == 4);
	CHECK(patterns[2].at("accents") == Json::array({1, 0, 0, 2, 0, 0}));
	run(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}});
	patterns = run(client, "metronome.get").at("patterns");
	CHECK(patterns.size() == 2);

	// Invalid settings fail and change nothing.
	const Json before = run(client, "metronome.get");
	const auto input = run(client, "project.get").at("busses")[0].at("id").get<ObjectId>();
	const auto audioTrack = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "metronome.set", {{"whilePlaying", true}, {"audio", {{"outputs", {input}}}}}),
		ContainsSubstring("no output bus"));
	CHECK_THAT(reject(client, "metronome.set", {{"midi", {{"destination", channelOf(client, audioTrack)}}}}),
		ContainsSubstring("not an instrument channel"));
	CHECK_THAT(reject(client, "metronome.set", {{"audio", {{"level", 7.0}}}}), ContainsSubstring("level"));
	CHECK_THAT(reject(client, "metronome.set", {{"audio", {{"beeps", {{{"frequency", 5.0}}}}}}}),
		ContainsSubstring("frequency"));
	CHECK_THAT(
		reject(client, "metronome.set",
			{{"audio",
				{{"beeps",
					Json::array({Json::object(), Json::object(), Json::object(), Json::object(), Json::object()})}}}}),
		ContainsSubstring("up to 4"));
	CHECK_THAT(reject(client, "metronome.set", {{"midi", {{"channel", 17}}}}), ContainsSubstring("channel"));
	CHECK_THAT(
		reject(client, "metronome.set", {{"midi", {{"notes", {{{"velocity", 1.5}}}}}}}), ContainsSubstring("velocity"));
	CHECK_THAT(reject(client, "metronome.set", {{"countIn", {{"bars", 0}}}}), ContainsSubstring("bars"));
	CHECK_THAT(reject(client, "metronome.set", {{"countIn", {{"bars", 17}}}}), ContainsSubstring("bars"));
	CHECK_THAT(
		reject(client, "metronome.set", {{"countIn", {{"customSignature", {{"numerator", 4}, {"denominator", 3}}}}}}),
		ContainsSubstring("denominator"));
	CHECK_THAT(
		reject(client, "metronome.set", {{"patterns", {{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 5}}}}}}),
		ContainsSubstring("accents"));
	CHECK_THAT(reject(client, "metronome.set", {{"audio", {{"samples", {{{"path", "no such file.wav"}}}}}}}),
		ContainsSubstring("accent 1"));
	CHECK_THAT(reject(client, "metronome.setPattern",
				   {{"numerator", 4}, {"denominator", 4}, {"accents", std::vector<int>(65, 1)}}),
		ContainsSubstring("64"));
	CHECK_THAT(reject(client, "metronome.setPattern", {{"numerator", 0}, {"denominator", 4}, {"accents", {1}}}),
		ContainsSubstring("numerator"));
	CHECK_THAT(
		reject(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4294967300LL}, {"accents", {1}}}),
		ContainsSubstring("denominator"));
	CHECK_THAT(
		reject(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 4294967297LL}}}),
		ContainsSubstring("accents"));
	CHECK(run(client, "metronome.get") == before);
}

// #1258: a set that gives the project the metronome settings it has changes nothing: no event, no revision, no history.
TEST_CASE("metronome.set with the settings the project has changes nothing", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::mutex mutex;
	int changes = 0;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "metronome.changed")
				++changes;
		});
	const Json settings = run(client, "metronome.get");
	const auto revision = [&client] { return run(client, "project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();
	const Json history = run(client, "history.get");

	CHECK(run(client, "metronome.set", settings) == settings);
	CHECK(run(client, "metronome.set", Json::object()) == settings);
	CHECK(run(client, "metronome.set", {{"whilePlaying", true}, {"countIn", {{"bars", 1}}}}) == settings);
	CHECK(revision() == first);
	CHECK(run(client, "project.revision").at("modified") == false);
	CHECK(run(client, "history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 0);
	}

	// A change still advances the revision and announces it.
	run(client, "metronome.set", {{"whilePlaying", false}});
	CHECK(revision() == first + 1);
	CHECK(run(client, "project.revision").at("modified") == true);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 1);
	}
}

// #1258: a pattern set that gives the project the pattern it has changes nothing: no event, no revision, no history.
TEST_CASE("metronome.setPattern with the pattern the project has changes nothing", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::mutex mutex;
	int changes = 0;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "metronome.changed")
				++changes;
		});
	const auto revision = [&client] { return run(client, "project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();

	// Clearing a pattern that isn't there changes nothing.
	CHECK(run(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}}).at("patterns") == Json::array());
	CHECK(revision() == first);
	CHECK(run(client, "project.revision").at("modified") == false);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 0);
	}

	// Setting a pattern changes the project; setting it again changes nothing.
	const Json parameters = {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3, 3, 2, 3, 2, 3}}};
	const Json result = run(client, "metronome.setPattern", parameters);
	CHECK(revision() == first + 1);
	const Json history = run(client, "history.get");
	CHECK(run(client, "metronome.setPattern", parameters) == result);
	CHECK(revision() == first + 1);
	CHECK(run(client, "history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 1);
	}
}

TEST_CASE("the MIDI click accepts zero to clear its instrument destination from Lua", "[unit]")
{
	Engine engine;
	Client client(engine);
	const auto track = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	run(client, "metronome.set", {{"midi", {{"destination", channelOf(client, track)}}}});
	const Json cleared = run(client, "metronome.set", {{"midi", {{"destination", 0}, {"port", ""}}}});
	CHECK(cleared.at("midi").at("destination").is_null());
	CHECK(cleared.at("midi").at("port").get<std::string>().empty());
	run(client, "metronome.set", {{"midi", {{"destination", channelOf(client, track)}}}});
	std::ostringstream output;
	gnubase::scripting::Runtime lua(engine, gnubase::scripting::Trust::Untrusted, output);
	const auto error = lua.run("gnubase.metronome.set{midi = {destination = 0, port = ''}}", "clear-click");
	INFO(error.value_or(""));
	REQUIRE(!error.has_value());
	CHECK(run(client, "metronome.get").at("midi").at("destination").is_null());
	CHECK_THAT(reject(client, "metronome.set", {{"midi", {{"destination", -1}}}}), ContainsSubstring("destination"));
}

TEST_CASE("the metronome settings are saved with the project, and files without them get the defaults", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "metronome.set",
		{{"whileRecording", false}, {"audio", {{"level", -6.0}, {"beeps", {{{"frequency", 2000.0}}}}}},
			{"midi", {{"port", "dummy/out/Synth"}}},
			{"countIn", {{"enabled", true}, {"bars", 3}, {"signature", "project"}}}});
	run(client, "metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3, 3, 2, 3, 2, 3}}});
	const Json saved = run(client, "metronome.get");
	CHECK(saved.at("midi").at("port") == "dummy/out/Synth");
	const std::string path = (dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	CHECK(run(client, "metronome.get").at("whileRecording") == true);
	run(client, "project.load", {{"path", path}});
	CHECK(run(client, "metronome.get") == saved);

	// Files from before the metronome, and values in a file that aren't valid.
	Json project = toJson(newProject());
	project.erase("metronome");
	CHECK(toJson(projectFromJson(project).metronome) == toJson(metronome::MetronomeSettings{}));
	project["metronome"] = {{"click", true}, {"audio", {{"level", "loud"}, {"outputs", "all"}}},
		{"countIn", {{"bars", 99}, {"signature", "never"}}}, {"midi", {{"channel", 3}}},
		{"patterns",
			{{{"numerator", 3}, {"denominator", 4}, {"accents", {1, 9}}},
				{{"numerator", 5}, {"denominator", 4}, {"accents", {1, 2, 2, 2, 2}}}}}};
	const metronome::MetronomeSettings loaded = projectFromJson(project).metronome;
	CHECK(loaded.level == 0.0);
	CHECK(loaded.outputs.empty());
	CHECK(loaded.countInBars == 1);
	CHECK(loaded.countInSignature == metronome::CountInSignature::Start);
	CHECK(loaded.channel == 3);
	REQUIRE(loaded.patterns.size() == 1);
	CHECK(loaded.patterns[0].signature.numerator == 5);
}

TEST_CASE("the click follows tempo and signature changes and the click patterns: golden file", "[integration]")
{
	// 4/4 and 3/4 at 240 BPM, 6/8, then 5/4 and 7/8 at 300 BPM.
	const test::TempDir dir;
	Session session;
	Client& client = session.client;
	importTempo(
		client, dir, {{0, 240.0}, {4800, 300.0}}, {{0, 4, 4}, {1920, 3, 4}, {3360, 6, 8}, {4800, 5, 4}, {7200, 7, 8}});
	run(client, "transport.set", {{"metronome", true}});
	run(client, "metronome.set", {{"audio", {{"level", -3.0}}}});
	run(client, "metronome.setPattern", {{"numerator", 6}, {"denominator", 8}, {"accents", {1, 0, 0, 2, 0, 0}}});
	run(client, "metronome.setPattern", {{"numerator", 5}, {"denominator", 4}, {"accents", {1, 2, 2, 4, 2}}});
	run(client, "metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3, 3, 2, 3, 2, 3}}});
	run(client, "transport.play");
	constexpr int64_t frames = 67200;
	run(client, "audio.render", {{"frames", frames}});

	const std::vector<float> left = capture(client, 0, frames);
	const std::vector<float> right = capture(client, 1, frames);
	CHECK(left == right);
	CHECK(framesOf(onsets(left)) ==
		std::vector<int64_t>{0, 4000, 8000, 12000, 16000, 20000, 24000, 28000, 34000, 40000, 43200, 46400, 49600, 52800,
			56000, 57600, 59200, 60800, 62400, 64000, 65600});

	test::Audio audio;
	audio.sampleRate = static_cast<int>(g_rate);
	audio.samples = left;
	const test::AudioDiff diff = test::compareWithGolden("metronome-signatures", audio, 1e-5f); // sin() by platform
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("the click is the same for every block size and number of threads", "[integration]")
{
	const auto render = [](int blockSize, int threads)
	{
		const test::TempDir dir;
		Session session(blockSize);
		Client& client = session.client;
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(client, "track.add", {{"type", "audio"}});
		importTempo(client, dir, {{0, 240.0}, {2400, 251.0}}, {{0, 4, 4}, {1920, 5, 8}});
		run(client, "transport.set", {{"metronome", true}});
		run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"signature", "project"}}}});
		run(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 3, 2, 3, 2, 3}}});
		run(client, "transport.set", {{"left", 9000}, {"right", 25000}, {"cycle", true}});
		run(client, "transport.locate", {{"position", 5000}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 60000}});
		return capture(client, 0, 60000);
	};
	const std::vector<float> reference = render(128, 1);
	CHECK(onsets(reference).size() > 20);
	const int blockSize = GENERATE(1, 17, 4096);
	CHECK(render(blockSize, 1) == reference);
	CHECK(render(blockSize, 4) == reference);
}

TEST_CASE("a count-in clicks its bars, then playback starts at the exact sample where it ends", "[integration]")
{
	const test::TempDir dir;
	const int blockSize = GENERATE(17, 256, 4096);
	Session session(blockSize);
	Client& client = session.client;
	countInProject(session, dir);
	run(client, "transport.locate", {{"position", 28000}}); // bar 2
	const auto countIn = [&client, blockSize](const Json& settings, int64_t frames, bool click = false)
	{
		run(client, "audio.setDevice",
			{{"sampleRate", g_rate}, {"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 6}});
		run(client, "metronome.set", settings);
		run(client, "transport.set", {{"metronome", click}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", frames}});
		const std::vector<Onset> clicks = onsets(capture(client, 0, frames));
		const auto position = run(client, "transport.get").at("position").get<int64_t>();
		run(client, "transport.stop");
		run(client, "transport.locate", {{"position", 28000}});
		return std::make_pair(clicks, position);
	};

	SECTION("in the signature and tempo at the start")
	{
		const auto [clicks, position] = countIn({{"countIn", {{"enabled", true}}}}, 20000);
		REQUIRE(framesOf(clicks) == std::vector<int64_t>{0, 4000, 8000, 12000});
		CHECK(clicks[0].peak > 1.5f * clicks[1].peak); // accent 1, then accent 2 at -6 dB
		CHECK(position == 28000 + 4000);
	}
	SECTION("the click plays on after the count-in if it is on")
	{
		const auto [clicks, position] = countIn({{"countIn", {{"enabled", true}, {"bars", 2}}}}, 36000, true);
		CHECK(framesOf(clicks) == std::vector<int64_t>{0, 4000, 8000, 12000, 16000, 20000, 24000, 28000, 32000});
		CHECK(position == 28000 + 4000);
	}
	SECTION("over the bars before the start as the project has them")
	{
		const auto [clicks, position] = countIn({{"countIn", {{"enabled", true}, {"signature", "project"}}}}, 13000);
		CHECK(framesOf(clicks) == std::vector<int64_t>{0, 4000, 8000}); // bar 1 in 3/4
		CHECK(position == 28000 + 1000);
	}
	SECTION("from the start of a bar before a start within a bar")
	{
		run(client, "transport.locate", {{"position", 30000}});
		const auto [clicks, position] =
			countIn({{"countIn", {{"enabled", true}, {"signature", "project"}}}}, 20000, true);
		CHECK(framesOf(clicks) == std::vector<int64_t>{0, 4000, 8000, 12000, 16000});
		CHECK(position == 30000 + 6000);
	}
	SECTION("in a custom signature")
	{
		const auto [clicks, position] = countIn({{"countIn",
													{{"enabled", true}, {"bars", 2}, {"signature", "custom"},
														{"customSignature", {{"numerator", 3}, {"denominator", 8}}}}}},
			13000);
		// Eighths at 240 BPM, three to a bar.
		REQUIRE(framesOf(clicks) == std::vector<int64_t>{0, 2000, 4000, 6000, 8000, 10000});
		CHECK(clicks[3].peak > 1.5f * clicks[4].peak);
		CHECK(position == 28000 + 1000);
	}
	SECTION("only if the count-in is on")
	{
		const auto [clicks, position] = countIn({{"countIn", {{"enabled", false}}}}, 4000);
		CHECK(clicks.empty());
		CHECK(position == 28000 + 4000);
	}
	SECTION("stop ends it, and the cursor stays")
	{
		run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 5000}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 20000}});
		CHECK(framesOf(onsets(capture(client, 0, 25000))) == std::vector<int64_t>{0, 4000});
		const Json transport = run(client, "transport.get");
		CHECK(transport.at("playing") == false);
		CHECK(transport.at("position") == 28000);
	}
}

TEST_CASE("the click follows event-owned patterns across equal signatures and block boundaries", "[integration]")
{
	Session session(GENERATE(128, 257));
	Client& client = session.client;
	run(client, "metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0}}});
	run(client, "signature.add", {{"bar", 1}, {"numerator", 4}, {"denominator", 4}, {"clickPattern", {1, 4, 0}}});
	run(client, "signature.add", {{"bar", 2}, {"numerator", 4}, {"denominator", 4}});
	run(client, "signature.set", {{"events", {{{"bar", 0}, {"clickPattern", {1, 0, 2, 0}}}}}});
	run(client, "transport.set", {{"metronome", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 96000}});
	CHECK(framesOf(onsets(capture(client, 0, 96000))) == std::vector<int64_t>{0, 16000, 32000, 42667, 64000});
}

TEST_CASE("count-ins use event-owned patterns at record start or on the project timeline", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "signature.set", {{"events", {{{"bar", 0}, {"clickPattern", {1, 0}}}}}});
	run(client, "signature.add", {{"bar", 1}, {"numerator", 4}, {"denominator", 4}, {"clickPattern", {1, 0, 4, 0}}});
	run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 2}}}});
	SECTION("record start repeats its event's pattern even when pre-roll starts in another event")
	{
		run(client, "transport.locate", {{"position", 32000}});
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 16000}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 64000}});
		CHECK(framesOf(onsets(capture(client, 0, 64000))) == std::vector<int64_t>{0, 16000, 32000, 48000});
	}
	SECTION("project time follows each owning event")
	{
		run(client, "transport.locate", {{"position", 64000}});
		run(client, "metronome.set", {{"countIn", {{"signature", "project"}}}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 64000}});
		CHECK(framesOf(onsets(capture(client, 0, 64000))) == std::vector<int64_t>{0, 32000, 48000});
	}
	SECTION("a custom count-in keeps the project-wide pattern")
	{
		run(client, "transport.locate", {{"position", 32000}});
		run(client, "metronome.set", {{"countIn", {{"signature", "custom"}}}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 64000}});
		CHECK(framesOf(onsets(capture(client, 0, 64000))) ==
			std::vector<int64_t>{0, 8000, 16000, 24000, 32000, 40000, 48000, 56000});
	}
}

TEST_CASE("a count-in follows the tempo where recording starts, or the bars' own tempo", "[integration]")
{
	// 240 BPM (a beat is 4000 frames), 300 BPM from bar 2 (a beat is 3200 frames); bar 2 starts at 28000, bar 3 at
	// 28000 + 4 * 3200 = 40800.
	const test::TempDir dir;
	Session session(256);
	Client& client = session.client;
	importTempo(client, dir, {{0, 240.0}, {3360, 300.0}}, {{0, 4, 4}, {1920, 3, 4}, {3360, 4, 4}});
	const auto countIn = [&client](const Json& settings, int64_t frames)
	{
		run(client, "metronome.set", settings);
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", frames}});
		const std::vector<int64_t> clicks = framesOf(onsets(capture(client, 0, frames)));
		const auto position = run(client, "transport.get").at("position").get<int64_t>();
		return std::make_pair(clicks, position);
	};

	SECTION("where recording starts, though the pre-roll starts in the other tempo")
	{
		run(client, "transport.locate", {{"position", 28000}});
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}}); // from 24000, at 240 BPM
		const auto [clicks, position] = countIn({{"countIn", {{"enabled", true}}}}, 13000);
		CHECK(clicks == std::vector<int64_t>{0, 3200, 6400, 9600}); // a bar of 4/4 at 300 BPM
		CHECK(position == 24000 + 200);                             // after 12800 frames
	}
	SECTION("a custom signature at the tempo where recording starts")
	{
		run(client, "transport.locate", {{"position", 28000}});
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}});
		const auto [clicks, position] = countIn({{"countIn",
													{{"enabled", true}, {"bars", 2}, {"signature", "custom"},
														{"customSignature", {{"numerator", 3}, {"denominator", 8}}}}}},
			10000);
		// Eighths at 300 BPM are 1600 frames, two bars of 3/8 9600.
		CHECK(clicks == std::vector<int64_t>{0, 1600, 3200, 4800, 6400, 8000});
		CHECK(position == 24000 + 400);
	}
	SECTION("the bars before as the project has them, each in its own tempo")
	{
		run(client, "transport.locate", {{"position", 40800}}); // bar 3
		const auto [clicks, position] =
			countIn({{"countIn", {{"enabled", true}, {"bars", 2}, {"signature", "project"}}}}, 25000);
		// Bar 1 in 3/4 at 240 BPM from 16000, bar 2 in 4/4 at 300 BPM from 28000: 24800 frames.
		CHECK(clicks == std::vector<int64_t>{0, 4000, 8000, 12000, 15200, 18400, 21600});
		CHECK(position == 40800 + 200);
	}
}

TEST_CASE("the transport reports a count-in, and record off, a locate or Lock Record handle it", "[integration]")
{
	const test::TempDir dir;
	Session session(256);
	Client& client = session.client;
	countInProject(session, dir); // a count-in bar at bar 2 is 16000 frames
	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	run(client, "transport.locate", {{"position", 28000}});
	const auto state = [&client]
	{
		const Json transport = run(client, "transport.get");
		return std::vector<bool>{transport.at("countingIn").get<bool>(), transport.at("playing").get<bool>(),
			transport.at("recording").get<bool>()};
	};
	using State = std::vector<bool>; // counting in, playing, recording

	SECTION("as playing, and recording if recording starts where playback starts")
	{
		CHECK(run(client, "transport.record").at("countingIn") == true);
		CHECK(state() == State{true, true, true});
		run(client, "audio.render", {{"frames", 8000}});
		CHECK(state() == State{true, true, true});
		run(client, "audio.render", {{"frames", 9000}});
		CHECK(state() == State{false, true, true});
		CHECK(run(client, "transport.get").at("position") == 28000 + 1000);
	}
	SECTION("and not as recording while a pre-roll follows, so recording doesn't switch on and off")
	{
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}});
		run(client, "transport.record");
		CHECK(state() == State{true, true, false});
		run(client, "audio.render", {{"frames", 17000}});
		CHECK(state() == State{false, true, false});
		run(client, "audio.render", {{"frames", 4000}});
		CHECK(state() == State{false, true, true});
	}
	SECTION("record off ends it at once, and play starts playback")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 5000}});
		CHECK(run(client, "transport.record", {{"record", false}}).at("playing") == false);
		CHECK(state() == State{false, false, false});
		run(client, "audio.render", {{"frames", 1000}});
		CHECK(state() == State{false, false, false});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 1000}});
		CHECK(state() == State{false, true, false});
		CHECK(run(client, "transport.get").at("position") == 28000 + 1000);
	}
	SECTION("toggling record ends it, also before a pre-roll")
	{
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 5000}});
		run(client, "transport.toggle", {{"setting", "record"}});
		run(client, "audio.render", {{"frames", 20000}});
		CHECK(state() == State{false, false, false});
		CHECK(framesOf(onsets(capture(client, 0, 25000))) == std::vector<int64_t>{0, 4000});
	}
	SECTION("record and play change nothing while it counts in")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 5000}});
		CHECK(run(client, "transport.record").at("countingIn") == true);
		CHECK(run(client, "transport.play").at("countingIn") == true);
		CHECK(state() == State{true, true, true});
		run(client, "audio.render", {{"frames", 12000}});
		CHECK(state() == State{false, true, true});
		CHECK(run(client, "transport.get").at("position") == 28000 + 1000); // the count-in still took its bar
		CHECK(framesOf(onsets(capture(client, 0, 16000))) == std::vector<int64_t>{0, 4000, 8000, 12000});
	}
	SECTION("Lock Record doesn't keep it from stopping: nothing is recorded yet")
	{
		run(client, "transport.set", {{"lockRecord", true}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 5000}});
		run(client, "transport.stop");
		CHECK(state() == State{false, false, false});
	}
	SECTION("a locate starts it again from the new position, so it ends on its bar line")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 6000}});
		run(client, "transport.locate", {{"position", 44000}}); // bar 3
		CHECK(state() == State{true, true, true});
		run(client, "audio.render", {{"frames", 17000}});
		CHECK(framesOf(onsets(capture(client, 0, 23000))) == std::vector<int64_t>{0, 4000, 6000, 10000, 14000, 18000});
		CHECK(run(client, "transport.get").at("position") == 44000 + 1000);
	}
	SECTION("a new pre-roll starts it again, so it ends where playback now starts")
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 6000}});
		run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}});
		run(client, "audio.render", {{"frames", 17000}});
		CHECK(framesOf(onsets(capture(client, 0, 23000))) == std::vector<int64_t>{0, 4000, 6000, 10000, 14000, 18000});
		CHECK(run(client, "transport.get").at("position") == 24000 + 1000);
	}
}

TEST_CASE("audio plays from the pre-roll's first sample after a count-in, and a mixdown waits for it", "[integration]")
{
	const test::TempDir dir;
	Session session(256);
	Client& client = session.client;
	countInProject(session, dir);
	// A ramp: every frame has its own value.
	test::Audio audio;
	audio.channels = 1;
	audio.sampleRate = static_cast<int>(g_rate);
	for (int64_t f = 0; f < 60000; ++f)
		audio.samples.push_back(static_cast<float>(f + 1) / 65536.0f);
	const std::filesystem::path file = dir.path() / "ramp.wav";
	test::writeWav(file, audio);
	const auto track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
						   .at("track")
						   .at("id")
						   .get<ObjectId>();
	const auto media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>();
	const auto clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 60000}});
	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4000}});
	run(client, "transport.locate", {{"position", 28000}});
	run(client, "transport.record");
	// A mixdown waits for the count-in, too, though recording only starts after the pre-roll.
	CHECK_THAT(reject(client, "mixdown.quickExport", {{"path", (dir.path() / "mix.wav").u8string()}}),
		Catch::Matchers::ContainsSubstring("stop recording first"));
	run(client, "audio.render", {{"frames", 22000}});
	const std::vector<float> out = capture(client, 0, 22000);
	for (int64_t i = 16000; i < 22000; ++i) // the pre-roll from 24000, then recording from 28000
	{
		INFO("frame " << i);
		REQUIRE(out[static_cast<size_t>(i)] == static_cast<float>(24000 - 16000 + i + 1) / 65536.0f);
	}
}

TEST_CASE("reset silences the clicks that ring", "[unit]")
{
	metronome::SoundLibrary sounds;
	metronome::Metronome metronome;
	metronome.setConfig(metronome::compile(metronome::MetronomeSettings{}, gnubase::time::TempoMap(120.0),
		gnubase::time::SignatureMap{}, g_rate, g_rate, sounds));
	std::vector<float> audio(256);
	float* const channels[] = {audio.data()};
	const graph::EventBuffer in;
	graph::EventBuffer out(16);
	const graph::TransportSegment segment{0, 256, 0, false};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.click = true;
	transport.segments = &segment;
	transport.segmentCount = 1;
	const graph::ProcessContext context{channels, 1, 256, in, out, transport};
	const auto rings = [&audio]
	{ return std::any_of(audio.begin(), audio.end(), [](float sample) { return sample != 0.0f; }); };

	metronome.process(context); // a click at 0
	CHECK(rings());
	transport.playing = false;
	transport.segmentCount = 0;
	metronome.process(context);
	CHECK(rings()); // it rings on after the transport stopped
	metronome.reset();
	metronome.process(context);
	CHECK(!rings());
}

TEST_CASE("the MIDI click's note-ons have its channel and the velocity of their accent", "[unit]")
{
	metronome::MetronomeSettings settings;
	settings.audio = false;
	settings.midi = true;
	settings.channel = 10;
	settings.notes[0] = {76, 1.0};
	settings.notes[1] = {77, 0.5};
	metronome::SoundLibrary sounds;
	metronome::Metronome metronome;
	metronome.setConfig(metronome::compile(
		settings, gnubase::time::TempoMap(120.0), gnubase::time::SignatureMap{}, g_rate, g_rate, sounds));
	// A bar of 4/4 at 120 BPM: a beat is 8000 frames.
	std::vector<float> audio(32000);
	float* const channels[] = {audio.data()};
	const graph::EventBuffer in;
	graph::EventBuffer out(16);
	const graph::TransportSegment segment{0, 32000, 0, false};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.click = true;
	transport.segments = &segment;
	transport.segmentCount = 1;
	metronome.process({channels, 1, 32000, in, out, transport});

	std::vector<std::vector<int>> noteOns; // offset, channel, key, velocity
	for (const graph::ProcessEvent& event : out)
		if (event.type == graph::ProcessEvent::Type::NoteOn)
			noteOns.push_back({static_cast<int>(event.offset), event.channel, event.key, event.velocity});
	CHECK(noteOns ==
		std::vector<std::vector<int>>{
			{0, 9, 76, 65535}, {8000, 9, 77, 32768}, {16000, 9, 77, 32768}, {24000, 9, 77, 32768}});
}

TEST_CASE("the MIDI click plays its notes on the destination instrument", "[integration]")
{
	const test::TempDir dir;
	Session session;
	Client& client = session.client;
	countInProject(session, dir);
	const auto track = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	const ObjectId instrument = channelOf(client, track);
	run(client, "channel.set", {{"channel", instrument}, {"instrument", "noteProbe"}});
	run(client, "transport.set", {{"metronome", true}});
	run(client, "metronome.set",
		{{"audio", {{"enabled", false}}},
			{"midi", {{"enabled", true}, {"destination", instrument}, {"notes", {{{"note", 60}}, {{"note", 62}}}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 20000}});

	// The probe: how many notes are on (channel 0) and the sum of their pitches (channel 1).
	const std::vector<float> count = capture(client, 0, 20000);
	const std::vector<float> pitches = capture(client, 1, 20000);
	for (const int64_t beat : {0, 4000, 8000, 12000, 16000})
	{
		INFO("beat at " << beat);
		const auto at = static_cast<size_t>(beat);
		CHECK(count[at] == 1.0f);
		CHECK(pitches[at] == (beat % 16000 == 0 ? 60.0f : 62.0f));
		CHECK(count[at + 799] == 1.0f); // 50 ms
		CHECK(count[at + 800] == 0.0f);
		CHECK(count[at + 3999] == 0.0f);
	}

	// A destination that is gone plays nothing.
	run(client, "transport.stop");
	run(client, "track.remove", {{"track", track}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4000}});
	const std::vector<float> after = capture(client, 0, 24000);
	CHECK(std::all_of(after.begin() + 20000, after.end(), [](float s) { return s == 0.0f; }));
	run(client, "metronome.set", {{"midi", {{"channel", 2}}}}); // the settings can still change
}

TEST_CASE("a MIDI click's note ends where it plays once the MIDI click goes elsewhere or off", "[integration]")
{
	// Within the 50 ms of the note that beat 1 starts, metronome.set takes the destination's graph edge away: the
	// instrument ends the note when the new graph starts, not at the next stop (#747).
	const test::TempDir dir;
	Session session;
	Client& client = session.client;
	countInProject(session, dir);
	std::vector<ObjectId> instruments;
	for (int i = 0; i < 2; ++i)
	{
		const auto track = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
		instruments.push_back(channelOf(client, track));
		run(client, "channel.set", {{"channel", instruments.back()}, {"instrument", "noteProbe"}});
	}
	run(client, "transport.set", {{"metronome", true}});
	run(client, "metronome.set",
		{{"audio", {{"enabled", false}}}, {"midi", {{"enabled", true}, {"destination", instruments[0]}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 384}});
	const std::string change = GENERATE(as<std::string>{}, "rerouted", "turned off", "rerouted and back");
	INFO(change);
	if (change == "turned off")
		run(client, "metronome.set", {{"midi", {{"enabled", false}}}});
	else
		run(client, "metronome.set", {{"midi", {{"destination", instruments[1]}}}});
	if (change == "rerouted and back") // before the audio thread starts the graph in between
		run(client, "metronome.set", {{"midi", {{"destination", instruments[0]}}}});
	run(client, "audio.render", {{"frames", 4000 - 384 + 1}});

	// The probes: how many notes are on, on both instruments together (channel 0).
	const std::vector<float> count = capture(client, 0, 4001);
	CHECK(count[383] == 1.0f);
	if (change == "rerouted and back")
	{
		CHECK(count[799] == 1.0f); // it ends after its 50 ms, as without the reroute
		CHECK(count[800] == 0.0f);
	}
	else
	{
		CHECK(count[384] == 0.0f); // from the new graph's first block on
	}
	CHECK(count[3999] == 0.0f);
	CHECK(count[4000] == (change == "turned off" ? 0.0f : 1.0f));
}

TEST_CASE("the audio click plays through the chosen output busses", "[integration]")
{
	Session session(128, 4);
	Client& client = session.client;
	const auto click =
		run(client, "bus.add", {{"direction", "output"}, {"name", "Click"}}).at("bus").at("id").get<ObjectId>();
	run(client, "transport.set", {{"metronome", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 16000}});
	CHECK(framesOf(onsets(capture(client, 0, 16000))) == std::vector<int64_t>{0, 8000}); // 120 BPM
	CHECK(onsets(capture(client, 2, 16000)).empty());

	SECTION("another bus")
	{
		run(client, "metronome.set", {{"audio", {{"outputs", {click}}}}});
		run(client, "audio.render", {{"frames", 16000}});
		const std::vector<float> main = capture(client, 0, 32000);
		CHECK(std::all_of(main.begin() + 16000, main.end(), [](float s) { return s == 0.0f; }));
		CHECK(framesOf(onsets(capture(client, 2, 32000))) == std::vector<int64_t>{16000, 24000});
	}
	SECTION("several busses at once, the main mix among them")
	{
		ObjectId main = 0;
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == "output" && bus.at("id").get<ObjectId>() != click && main == 0)
				main = bus.at("id").get<ObjectId>();
		REQUIRE(main != 0);
		run(client, "metronome.set", {{"audio", {{"outputs", {click, main}}}}});
		run(client, "audio.render", {{"frames", 16000}});
		const std::vector<float> first = capture(client, 0, 32000);
		const std::vector<float> second = capture(client, 2, 32000);
		CHECK(framesOf(onsets(first)) == std::vector<int64_t>{0, 8000, 16000, 24000});
		CHECK(framesOf(onsets(second)) == std::vector<int64_t>{16000, 24000});
		CHECK(std::equal(first.begin() + 16000, first.end(), second.begin() + 16000)); // the same click on both
	}
	SECTION("a removed bus: the main mix again, and the settings can still change")
	{
		run(client, "metronome.set", {{"audio", {{"outputs", {click}}}}});
		run(client, "bus.remove", {{"bus", click}});
		run(client, "metronome.set", {{"audio", {{"level", -1.0}}}});
		run(client, "audio.render", {{"frames", 16000}});
		CHECK(framesOf(onsets(capture(client, 0, 32000))) == std::vector<int64_t>{0, 8000, 16000, 24000});
	}
	SECTION("without outputs, the main mix")
	{
		run(client, "bus.set", {{"bus", click}, {"mainMix", true}});
		run(client, "audio.render", {{"frames", 16000}});
		const std::vector<float> first = capture(client, 0, 32000);
		CHECK(std::all_of(first.begin() + 16000, first.end(), [](float s) { return s == 0.0f; }));
		CHECK(framesOf(onsets(capture(client, 2, 32000))) == std::vector<int64_t>{16000, 24000});
	}
	SECTION("audio off")
	{
		run(client, "metronome.set", {{"audio", {{"enabled", false}}}});
		run(client, "audio.render", {{"frames", 16000}});
		CHECK(onsets(capture(client, 0, 32000)).size() == 2);
	}
	SECTION("the metronome switch off")
	{
		run(client, "transport.set", {{"metronome", false}});
		run(client, "audio.render", {{"frames", 16000}});
		CHECK(onsets(capture(client, 0, 32000)).size() == 2);
		run(client, "transport.set", {{"metronome", true}});
		run(client, "audio.render", {{"frames", 16000}});
		CHECK(framesOf(onsets(capture(client, 0, 48000))) == std::vector<int64_t>{0, 8000, 32000, 40000});
	}
	SECTION("not while playing")
	{
		run(client, "metronome.set", {{"whilePlaying", false}});
		run(client, "audio.render", {{"frames", 16000}});
		CHECK(onsets(capture(client, 0, 32000)).size() == 2);
	}
}

TEST_CASE("sample files are click sounds; a missing one plays the beep", "[integration]")
{
	const test::TempDir dir;
	Session session;
	Client& client = session.client;
	test::Audio ramp;
	ramp.sampleRate = static_cast<int>(g_rate);
	for (int i = 1; i <= 100; ++i)
		ramp.samples.push_back(static_cast<float>(i) / 200.0f);
	const std::filesystem::path rampFile = dir.path() / "ramp.wav";
	test::writeWav(rampFile, ramp);
	test::Audio dc; // at twice the rate, in stereo: converted and mixed down
	dc.sampleRate = 32000;
	dc.channels = 2;
	dc.samples.assign(800, 0.25f);
	const std::filesystem::path dcFile = dir.path() / "dc.wav";
	test::writeWav(dcFile, dc);

	run(client, "transport.set", {{"metronome", true}});
	run(client, "metronome.set",
		{{"audio",
			{{"sounds", "samples"},
				{"samples", {{{"path", rampFile.u8string()}, {"level", -6.0}}, {{"path", dcFile.u8string()}}}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 16000}});
	const std::vector<float> out = capture(client, 0, 16000);
	const double gain = 0.70794578438413791 * std::pow(10.0, -6.0 / 20.0); // mono to stereo, -6 dB
	for (size_t i = 0; i < 100; ++i)
		CHECK(std::abs(out[i] - static_cast<float>(ramp.samples[i] * gain)) < 1e-6f);
	CHECK(out[100] == 0.0f);
	CHECK(std::abs(out[8000 + 100] - (0.25f * 0.70794578f)) < 0.02f);
	CHECK(out[8000 + 300] == 0.0f);

	// A file that changes on disk is read again.
	run(client, "transport.stop");
	test::Audio louder = ramp;
	for (float& sample : louder.samples)
		sample *= 2.0f;
	louder.samples.resize(50);
	test::writeWav(rampFile, louder);
	std::filesystem::last_write_time(rampFile, std::filesystem::last_write_time(rampFile) + std::chrono::seconds(2));
	run(client, "metronome.set", {{"whileRecording", false}}); // any change compiles the click again
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8000}});
	const std::vector<float> changed = capture(client, 0, 24000);
	for (size_t i = 0; i < 50; ++i)
		CHECK(std::abs(changed[16000 + i] - static_cast<float>(louder.samples[i] * gain)) < 1e-6f);
	CHECK(changed[16000 + 50] == 0.0f);

	// A sample that is gone when the project loads plays the beep.
	const std::string project = (dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", project}});
	run(client, "transport.stop");
	std::filesystem::remove(rampFile);
	run(client, "project.load", {{"path", project}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 8000}});
	const std::vector<float> again = capture(client, 0, 32000);
	const std::vector<Onset> clicks = onsets(std::vector<float>(again.begin() + 24000, again.end()));
	REQUIRE(clicks.size() == 1);
	CHECK(clicks[0].frame == 0);
	CHECK(std::abs(again[24000 + 400]) > 0.0f); // the beep lasts 50 ms, the ramp 100 frames
}

TEST_CASE("the sound library keeps only the sample files that the settings play", "[unit]")
{
	const test::TempDir dir;
	test::Audio audio;
	audio.sampleRate = static_cast<int>(g_rate);
	audio.samples.assign(100, 0.5f);
	const std::filesystem::path first = dir.path() / "first.wav";
	const std::filesystem::path second = dir.path() / "second.wav";
	test::writeWav(first, audio);
	test::writeWav(second, audio);
	metronome::SoundLibrary sounds;
	metronome::MetronomeSettings settings;
	settings.sounds = metronome::Sounds::Samples;
	settings.samples[0].path = first.u8string();
	settings.samples[1].path = second.u8string();
	settings.samples[2].path = first.u8string(); // decoded once
	const auto compile = [&settings, &sounds](double deviceRate)
	{
		metronome::compile(
			settings, gnubase::time::TempoMap(120.0), gnubase::time::SignatureMap{}, g_rate, deviceRate, sounds);
	};
	compile(g_rate);
	CHECK(sounds.decodedCount() == 2);
	compile(2 * g_rate); // another device's rate
	CHECK(sounds.decodedCount() == 2);
	settings.samples[1].path.clear();
	compile(2 * g_rate);
	CHECK(sounds.decodedCount() == 1);
	settings.sounds = metronome::Sounds::Beeps;
	compile(2 * g_rate);
	CHECK(sounds.decodedCount() == 0);
}

TEST_CASE("clicks are the same however a range is split", "[unit]")
{
	using namespace gnubase::engine::metronome;
	const gnubase::time::TempoMap tempo({{0, 120.0, false}, {gnubase::time::g_ticksPerQuarter * 6, 97.0, true}});
	const gnubase::time::SignatureMap signatures({{0, {4, 4}}, {1, {7, 8}}, {3, {5, 16}}});
	PatternTable patterns;
	PatternTable::Entry entry;
	entry.signature = {7, 8};
	entry.clicks = 5;
	entry.accents = {1, 0, 2, 3, 4};
	patterns.entries.push_back(entry);
	const ProjectTimeline timeline{tempo, signatures, 44100.0};
	std::vector<std::pair<int64_t, int>> whole;
	clicksIn(timeline, patterns, -50000, 600000, [&whole](int64_t at, int accent) { whole.emplace_back(at, accent); });
	CHECK(whole.size() > 30);
	for (const int64_t step : {1, 997, 22050})
	{
		std::vector<std::pair<int64_t, int>> split;
		for (int64_t at = -50000; at < 600000; at += step)
			clicksIn(timeline, patterns, at, std::min<int64_t>(at + step, 600000),
				[&split](int64_t position, int accent) { split.emplace_back(position, accent); });
		CHECK(split == whole);
	}

	// A constant timeline clicks like the project's at one tempo and signature.
	const gnubase::time::TempoMap steady(133.0);
	const gnubase::time::SignatureMap fiveFour({{0, {5, 4}}});
	std::vector<std::pair<int64_t, int>> project;
	std::vector<std::pair<int64_t, int>> constant;
	clicksIn(ProjectTimeline{steady, fiveFour, 48000.0}, patterns, 0, 480000,
		[&project](int64_t at, int accent) { project.emplace_back(at, accent); });
	clicksIn(ConstantTimeline{133.0, {5, 4}, 48000.0}, patterns, 0, 480000,
		[&constant](int64_t at, int accent) { constant.emplace_back(at, accent); });
	CHECK(constant == project);
}

TEST_CASE("the click sounds while playing or recording, as whilePlaying and whileRecording say", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "transport.set", {{"metronome", true}});
	int64_t rendered = 0;
	const auto clicks = [&client, &rendered](const char* command)
	{
		run(client, "transport.stop");
		run(client, "transport.locate", {{"position", 0}});
		run(client, command);
		run(client, "audio.render", {{"frames", 16000}});
		rendered += 16000;
		const std::vector<float> all = capture(client, 0, rendered);
		return onsets(std::vector<float>(all.end() - 16000, all.end())).size();
	};
	CHECK(clicks("transport.play") == 2);
	CHECK(clicks("transport.record") == 2);
	run(client, "metronome.set", {{"whileRecording", false}});
	CHECK(clicks("transport.play") == 2);
	CHECK(clicks("transport.record") == 0);
	run(client, "metronome.set", {{"whileRecording", true}, {"whilePlaying", false}});
	CHECK(clicks("transport.play") == 0);
	CHECK(clicks("transport.record") == 2);
}

TEST_CASE("whilePlaying and whileRecording switch at the sample where recording punches in and out", "[integration]")
{
	const int blockSize = GENERATE(17, 300, 4096); // neither locator on a block boundary
	Session session(blockSize);
	Client& client = session.client;
	// 120 BPM: beats at 0, 8000, 16000 and 24000; the locators on beats, within blocks.
	run(client, "transport.set",
		{{"metronome", true}, {"left", 8000}, {"right", 16000}, {"punchIn", true}, {"punchOut", true}});
	const auto clicks = [&client](int64_t from)
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 28000}});
		run(client, "transport.stop");
		const std::vector<float> all = capture(client, 0, from + 28000);
		return framesOf(onsets(std::vector<float>(all.begin() + from, all.end())));
	};
	run(client, "metronome.set", {{"whilePlaying", false}});
	CHECK(clicks(0) == std::vector<int64_t>{8000}); // recording ends at 16000
	run(client, "metronome.set", {{"whilePlaying", true}, {"whileRecording", false}});
	CHECK(clicks(28000) == std::vector<int64_t>{0, 16000, 24000});
}

TEST_CASE("only recording from stop counts in", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 16000}});
	CHECK(onsets(capture(client, 0, 16000)).empty());
	CHECK(run(client, "transport.get").at("position") == 16000);

	// Recording while playing punches in at once.
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 8000}});
	CHECK(onsets(capture(client, 0, 24000)).empty());
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("recording") == true);
	CHECK(transport.at("position") == 24000);
}

TEST_CASE("a pickup bar clicks its beats, and the next bar starts with accent 1", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "signature.add", {{"bar", 0}, {"numerator", 1}, {"denominator", 4}});
	run(client, "signature.add", {{"bar", 1}, {"numerator", 4}, {"denominator", 4}});
	run(client, "transport.set", {{"metronome", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 48000}});
	const std::vector<Onset> clicks = onsets(capture(client, 0, 48000));
	REQUIRE(framesOf(clicks) == std::vector<int64_t>{0, 8000, 16000, 24000, 32000, 40000}); // 120 BPM
	CHECK(clicks[1].peak > 1.5f * clicks[2].peak);                                          // bar 1's first beat
	CHECK(clicks[5].peak > 1.5f * clicks[4].peak);                                          // bar 2's
}
