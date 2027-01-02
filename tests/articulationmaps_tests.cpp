// SPDX-License-Identifier: GPL-3.0-or-later
// Articulation maps in the engine (#175, docs/features/articulation-maps.md): articulationMap.add, set, remove,
// export and import, a track's map, directions and attributes in MIDI parts, playback through the sound slots'
// output events and MIDI modifiers, and remote triggers in recordings.
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/midivalues.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	// Strings: Arco and Pizzicato are directions of the group Technique, Staccato an attribute of the group Length.
	// Arco, the default slot, switches with the key C0 (24), Pizzicato with C#0 on channel 3, Staccato with
	// controller 32 at 64 (and back to 0 when it ends), at half the length and more velocity, and Pizzicato Staccato
	// with program 5, an octave up.
	Json stringsSettings()
	{
		return {{"name", "Strings"}, {"groups", {"Technique", "Length"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}}}},
			{"slots",
				{{{"name", "Arco"}, {"trigger", 36},
					 {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 37}, {"channel", 2},
						{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}}, {"trigger", 38}, {"length", 50},
						{"velocity", 150},
						{"outputs",
							{{{"status", "controller"}, {"data1", 32}, {"data2", 64}},
								{{"status", "controller"}, {"data1", 32}, {"data2", 0}, {"off", true}}}}},
					{{"name", "Pizzicato Staccato"}, {"articulations", {"Pizzicato", "Staccato"}}, {"transpose", 12},
						{"outputs", {{{"status", "program"}, {"data1", 5}}}}}}}};
	}

	struct Fixture
	{
		Fixture()
		{
			track = call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			part = call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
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
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		Json maps() { return call("project.get").at("articulationMaps"); }

		uint64_t strings()
		{
			const uint64_t id = call("articulationMap.add", stringsSettings()).at("map").at("id").get<uint64_t>();
			call("track.set", {{"track", track}, {"articulationMap", id}});
			return id;
		}

		Json trackJson()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					return each;
			return nullptr;
		}

		Json partJson(size_t index = 0) { return call("project.get").at("midiParts").at(index); }

		engine::RenderChannel rendered() { return engine.renderSnapshots().acquire().channels.at(0); }

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
	};

	const engine::RenderNote& notePlaying(const engine::RenderChannel& channel, int pitch)
	{
		const auto found = std::find_if(channel.notes.begin(), channel.notes.end(),
			[pitch](const engine::RenderNote& note) { return note.pitch == pitch; });
		REQUIRE(found != channel.notes.end());
		return *found;
	}

	// Orchestral: Arco and Pizzicato are attributes of the group Articulation. Arco's slot sends the orchestral
	// profile's normal sustain (0x10, subclass 0); Pizzicato's sends pizzicato (0x11, subclass 0xA) and the key
	// switch C#0 for MIDI 1.0 outputs.
	Json attributeSettings()
	{
		return {{"name", "Orchestral"}, {"groups", {"Articulation"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "attribute"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"articulations", {"Arco"}},
					 {"outputs", {{{"status", "attribute"}, {"data1", 0x10}, {"data2", 0}}}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}},
						{"outputs",
							{{{"status", "attribute"}, {"data1", 0x11}, {"data2", 0xA000}},
								{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}}}}};
	}

	struct CapturedNote
	{
		std::array<plugin::Event, 64> events{};
		std::atomic<size_t> count{0};
	};

	// A test instrument that keeps the NoteOn events the engine sends it.
	class AttributeCapturePlugin final : public plugin::Plugin, public plugin::AudioPorts
	{
	public:
		explicit AttributeCapturePlugin(std::shared_ptr<CapturedNote> captured) : m_captured(std::move(captured))
		{
			m_descriptor.id = "test:attributeCapture";
			m_descriptor.format = "test";
			m_descriptor.formatId = "org.gnubase.test.attributecapture";
			m_descriptor.name = "Attribute capture";
			m_descriptor.vendor = "GNUbase";
			m_descriptor.version = "1";
			m_descriptor.features = {"instrument"};
		}

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override
		{
			for (const plugin::Event& event : process.eventsIn)
				if (event.type == plugin::EventType::NoteOn)
				{
					const size_t at = m_captured->count.fetch_add(1, std::memory_order_relaxed);
					if (at < m_captured->events.size())
						m_captured->events[at] = event;
				}
			for (uint32_t port = 0; port < process.audioOutputCount; ++port)
				for (uint32_t channel = 0; channel < process.audioOutputs[port].channelCount; ++channel)
					std::fill(process.audioOutputs[port].channels[channel],
						process.audioOutputs[port].channels[channel] + process.frames, 0.0f);
			return plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override { return plugin::provide<plugin::AudioPorts>(this, id); }
		uint32_t audioPortCount(bool input) const override { return input ? 0 : 1; }
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override
		{
			if (input || index != 0)
				return false;
			info = plugin::AudioPortInfo{};
			info.id = 0;
			info.name = "Output";
			info.channelCount = 2;
			info.layout = plugin::ChannelLayout::Stereo;
			info.flags = plugin::AudioPortInfo::Main;
			return true;
		}

	private:
		plugin::Descriptor m_descriptor;
		std::shared_ptr<CapturedNote> m_captured;
	};

	void registerCapturePlugin(engine::Engine& engine)
	{
		plugin::Descriptor descriptor;
		descriptor.id = "test:attributeCapture";
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test.attributecapture";
		descriptor.name = "Attribute capture";
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {"instrument"};
		engine.pluginManager().noteLoaded({"test:attributeCapture", "", "GNUbase"}, descriptor);
	}

	Json waitForEvent(engine::Client& client, const std::string& name)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<engine::Message> next = client.wait(std::chrono::milliseconds(50));
			const auto* event = next ? std::get_if<engine::Event>(&*next) : nullptr;
			if (event != nullptr && event->name == name)
				return event->data;
		}
		return nullptr;
	}
}

TEST_CASE("articulation maps are added, copied, changed and removed", "[unit]")
{
	Fixture f;
	CHECK(f.maps().empty());

	// Add Map (p. 1280): a new map has one group and neither articulations nor sound slots.
	const Json added = f.call("articulationMap.add", {{"name", "Brass"}}).at("map");
	CHECK(added.at("name") == "Brass");
	CHECK(added.at("groups") == Json{"Group 1"});
	CHECK(added.at("articulations").empty());
	CHECK(added.at("slots").empty());
	CHECK(added.at("remoteTrigger") == "keySwitch");
	CHECK(added.at("latch") == true);

	const Json strings = f.call("articulationMap.add", stringsSettings()).at("map");
	REQUIRE(strings.at("slots").size() == 4);
	CHECK(strings.at("slots").at(1) ==
		Json{{"name", "Pizzicato"}, {"color", ""}, {"articulations", {"Pizzicato"}}, {"trigger", 37},
			{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}, {"off", false}}}}, {"channel", 2},
			{"length", 100}, {"velocity", 100}, {"transpose", 0}, {"addOn", false}, {"attack", 0}, {"separation", 0},
			{"minPitch", 0}, {"maxPitch", 127}, {"minVelocity", 1}, {"maxVelocity", 127}});
	CHECK(strings.at("slots").at(3).at("trigger").is_null());
	CHECK(strings.at("slots").at(3).at("channel").is_null());

	// Duplicate Map (p. 1267).
	const Json copy = f.call("articulationMap.add", {{"copy", strings.at("id")}}).at("map");
	CHECK(copy.at("name") == "Strings Copy");
	CHECK(copy.at("slots") == strings.at("slots"));
	CHECK(f.maps().size() == 3);

	const auto id = strings.at("id").get<uint64_t>();
	const Json changed =
		f.call("articulationMap.set", {{"map", id}, {"remoteTrigger", "programChange"}, {"latch", false}}).at("map");
	CHECK(changed.at("remoteTrigger") == "programChange");
	CHECK(changed.at("latch") == false);
	CHECK(changed.at("slots") == strings.at("slots"));
	f.call("history.undo");
	CHECK(f.maps().at(1) == strings);

	// What a map can't have.
	CHECK_THAT(f.fails("articulationMap.set", {{"map", id}, {"groups", Json::array()}}),
		ContainsSubstring("at least one group"));
	CHECK_THAT(
		f.fails("articulationMap.set",
			{{"map", id}, {"articulations", {{{"name", "Arco"}}, {{"name", "Arco"}}}}, {"slots", Json::array()}}),
		ContainsSubstring("Arco"));
	CHECK_THAT(f.fails("articulationMap.set",
				   {{"map", id}, {"articulations", {{{"name", "Arco"}, {"group", 2}}}}, {"slots", Json::array()}}),
		ContainsSubstring("group"));
	CHECK_THAT(f.fails("articulationMap.set", {{"map", id}, {"slots", {{{"name", "X"}, {"articulations", {"Col"}}}}}}),
		ContainsSubstring("Col"));
	// Mutually exclusive: Arco and Pizzicato are both of the group Technique.
	CHECK_THAT(f.fails("articulationMap.set",
				   {{"map", id}, {"slots", {{{"name", "X"}, {"articulations", {"Arco", "Pizzicato"}}}}}}),
		ContainsSubstring("one articulation of each group"));
	CHECK_THAT(f.fails("articulationMap.set", {{"map", id}, {"slots", {{{"name", "X"}, {"trigger", 128}}}}}),
		ContainsSubstring("trigger"));
	CHECK_THAT(f.fails("articulationMap.set",
				   {{"map", id}, {"slots", {{{"name", "X"}, {"outputs", {{{"status", "note"}, {"data1", 200}}}}}}}}),
		ContainsSubstring("data1"));
	CHECK_THAT(f.fails("articulationMap.set", {{"map", 999}}), ContainsSubstring("no articulation map 999"));
	// An articulation the slots use stays.
	CHECK_THAT(f.fails("articulationMap.set", {{"map", id}, {"articulations", {{{"name", "Arco"}}}}}),
		ContainsSubstring("Pizzicato"));

	// A track uses a map; removing the map takes it from the track.
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	CHECK(f.trackJson().at("articulationMap") == id);
	f.call("articulationMap.remove", {{"map", id}});
	CHECK(f.maps().size() == 2);
	CHECK(f.trackJson().at("articulationMap") == 0);
	f.call("history.undo");
	CHECK(f.trackJson().at("articulationMap") == id);

	const auto audio = f.call("track.add", {{"type", "audio"}}).at("track").at("id");
	CHECK_THAT(f.fails("track.set", {{"track", audio}, {"articulationMap", id}}), ContainsSubstring("MIDI"));
	CHECK_THAT(f.fails("track.set", {{"track", f.track}, {"articulationMap", 999}}),
		ContainsSubstring("no articulation map 999"));
}

TEST_CASE("an articulation shows a symbol in place of its name and is sorted into a category", "[unit]")
{
	// #3381, pp. 1269, 1276: Articulations can be displayed as text or as symbols, and each is sorted into a
	// category, which the combinations list shows them by. A map keeps both, exports them and imports them back, and
	// an articulation without them has neither.
	Fixture f;
	const auto id = f.strings();
	const Json articulations = {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"symbol", "!"}},
		{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}, {"category", "Technique"}},
		{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}, {"symbol", "stacc."}, {"category", "Length"}},
		{{"name", "Spiccato"}, {"type", "direction"}, {"group", 0}, {"display", "symbol"}, {"symbol", "staccatissimo"},
			{"category", "Length"}}};
	const Json shown = f.call("articulationMap.set", {{"map", id}, {"articulations", articulations}}).at("map");
	CHECK(shown.at("articulations").at(0) == articulations.at(0));
	CHECK(shown.at("articulations").at(1) == articulations.at(1));
	CHECK(shown.at("articulations").at(2) == articulations.at(2));
	CHECK(shown.at("articulations").at(3) == articulations.at(3));
	// A map that gives neither, as one saved before #3381 does, has neither to show.
	const Json plain = f.call("articulationMap.set",
							{{"map", id},
								{"articulations",
									{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
										{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
										{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}}}}})
						   .at("map");
	CHECK(plain.at("articulations").at(0) == Json{{"name", "Arco"}, {"type", "direction"}, {"group", 0}});
	f.call("history.undo");
	REQUIRE(f.maps().at(0).at("articulations") == articulations);

	// Exported and imported back, the symbol and the category come along.
	const test::TempDir dir;
	const std::string file = (dir.path() / "symbols.articulationmap").u8string();
	f.call("articulationMap.export", {{"map", id}, {"path", file}});
	const Json imported = f.call("articulationMap.import", {{"path", file}}).at("map");
	CHECK(imported.at("articulations") == articulations);

	// A symbol that isn't one of those the artwork draws is refused, as is a display that is neither of the two
	// (#3381, p. 1277). The map has one articulation at a time, so the sound slots that play them go.
	f.call("articulationMap.set", {{"map", id}, {"slots", Json::array()}});
	CHECK_THAT(
		f.fails("articulationMap.set",
			{{"map", id},
				{"articulations", Json::array({{{"name", "Arco"}, {"display", "graphic"}, {"symbol", "staccato"}}})}}),
		ContainsSubstring("display must be one of"));
	CHECK_THAT(
		f.fails("articulationMap.set",
			{{"map", id},
				{"articulations", Json::array({{{"name", "Arco"}, {"display", "symbol"}, {"symbol", "sparkle"}}})}}),
		ContainsSubstring("isn't one of the symbols"));
	// The text it shows may be anything, and a symbol it shows needn't be set yet.
	CHECK(f.call("articulationMap.set",
			   {{"map", id},
				   {"articulations", Json::array({{{"name", "Arco"}, {"display", "text"}, {"symbol", "any text"}}})}})
			  .at("map")
			  .at("articulations")
			  .at(0) == Json{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"symbol", "any text"}});
	CHECK(f.call("articulationMap.set",
			   {{"map", id}, {"articulations", Json::array({{{"name", "Arco"}, {"display", "symbol"}}})}})
			  .at("map")
			  .at("articulations")
			  .at(0) == Json{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"display", "symbol"}});

	// Saved and loaded, the display comes along too.
	f.call("articulationMap.set", {{"map", id}, {"articulations", articulations}});
	const std::string project = (dir.path() / "symbols.dawproject").u8string();
	f.call("project.save", {{"path", project}});
	f.call("project.new");
	f.call("project.load", {{"path", project}});
	CHECK(f.maps().at(0).at("articulations") == articulations);
	// Every symbol the engine takes has the artwork that the setup draws for it.
	for (const std::string& symbol : engine::midi::articulationSymbols())
	{
		INFO(symbol);
		CHECK(std::filesystem::exists(
			std::filesystem::path(GNUBASE_RESOURCES_DIR) / "icons" / ("articulation-" + symbol + ".svg")));
	}
}

TEST_CASE("a custom articulation has a playback technique, an alias and a fallback", "[unit]")
{
	// #3381, pp. 1277-1278: an articulation names the playback technique that says what it means musically, another
	// articulation of its map whose sound mapping applies to it as well (its alias) and the technique that plays it
	// where the map has nothing for its own (its fallback). A map keeps all three, exports and imports them, and
	// saves them.
	Fixture f;
	const Json articulations = {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"playbackTechnique", "arco"}},
		{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}, {"playbackTechnique", "pizzicato"}},
		{{"name", "Tremolo"}, {"type", "direction"}, {"group", 0}, {"alias", "Pizzicato"}},
		{{"name", "Spiccato"}, {"type", "direction"}, {"group", 0}, {"fallback", "arco"}},
		{{"name", "Ricochet"}, {"type", "direction"}, {"group", 0}}};
	const uint64_t id = f.call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Technique"}}, {"articulations", articulations},
								 {"slots",
									 {{{"name", "Plain"}}, {{"name", "Arco"}, {"articulations", {"Arco"}}},
										 {{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}}}}})
							.at("map")
							.at("id")
							.get<uint64_t>();
	CHECK(f.maps().at(0).at("articulations") == articulations);

	// An alias names another articulation of the map, whose sound mapping applies as well; a fallback is a
	// technique, an articulation's own or one of the user's, which plays nothing until a map has it.
	CHECK_THAT(
		f.fails("articulationMap.set",
			{{"map", id}, {"articulations", {{{"name", "Arco"}}, {{"name", "Tremolo"}, {"alias", "pizzicat"}}}}}),
		ContainsSubstring("alias"));
	CHECK_THAT(f.fails("articulationMap.set",
				   {{"map", id}, {"articulations", {{{"name", "Arco"}}, {{"name", "Tremolo"}, {"alias", "Tremolo"}}}}}),
		ContainsSubstring("alias"));
	CHECK(f.call("articulationMap.set",
			   {{"map", id}, {"articulations", {{{"name", "Arco"}}, {{"name", "Spiccato"}, {"fallback", "legato"}}}}})
			  .at("map")
			  .at("articulations")
			  .at(1) == Json{{"name", "Spiccato"}, {"type", "direction"}, {"group", 0}, {"fallback", "legato"}});

	// Exported, imported and saved, the three fields come along.
	const test::TempDir dir;
	const std::string file = (dir.path() / "techniques.articulationmap").u8string();
	f.call("articulationMap.set", {{"map", id}, {"articulations", articulations}});
	f.call("articulationMap.export", {{"map", id}, {"path", file}});
	CHECK(f.call("articulationMap.import", {{"path", file}}).at("map").at("articulations") == articulations);
	const std::string project = (dir.path() / "techniques.dawproject").u8string();
	f.call("project.save", {{"path", project}});
	f.call("project.new");
	f.call("project.load", {{"path", project}});
	CHECK(f.maps().at(0).at("articulations") == articulations);
}

TEST_CASE("a note's articulation plays its alias, then its technique, then its fallback's", "[unit]")
{
	// #3381, pp. 1277-1278: a sound slot is looked up for a note's articulation in this order: a slot with the
	// articulation itself, one with its alias, one with an articulation of the map of its playback technique, then
	// one with its fallback's technique and that one's alias. A loop of aliases ends.
	Fixture f;
	const uint64_t id =
		f.call("articulationMap.add",
			 {{"name", "Strings"}, {"groups", {"Technique"}},
				 {"articulations",
					 {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"playbackTechnique", "arco"}},
						 {{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0},
							 {"playbackTechnique", "pizzicato"}},
						 {{"name", "Tremolo"}, {"type", "direction"}, {"group", 0}, {"alias", "Pizzicato"}},
						 {{"name", "Spiccato"}, {"type", "direction"}, {"group", 0}, {"playbackTechnique", "spiccato"},
							 {"fallback", "arco"}},
						 {{"name", "Ricochet"}, {"type", "direction"}, {"group", 0}}}},
				 {"slots",
					 {{{"name", "Plain"}}, {{"name", "Arco"}, {"articulations", {"Arco"}}},
						 {{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}}}}})
			.at("map")
			.at("id")
			.get<uint64_t>();
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Tremolo"}},
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Spiccato"}},
					{{"position", 2 * g_quarter}, {"type", "articulation"}, {"articulation", "Ricochet"}}}}});
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const auto slotOf = [&f](int note)
	{
		const Json listed = f.call("articulationMap.soundSlots", {{"part", f.part}}).at("notes");
		return listed.at(static_cast<size_t>(note)).at("name").get<std::string>();
	};
	REQUIRE(added.at("notes").size() == 3);
	CHECK(slotOf(0) == "Pizzicato"); // Tremolo's alias
	CHECK(slotOf(1) == "Arco");      // Spiccato's fallback technique
	CHECK(slotOf(2) == "Plain");     // neither: the default slot

	// The articulation itself wins over its alias, and a slot with its own technique wins over its fallback's.
	f.call("articulationMap.set",
		{{"map", id},
			{"slots",
				{{{"name", "Plain"}}, {{"name", "Arco"}, {"articulations", {"Arco"}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}},
					{{"name", "Tremolo"}, {"articulations", {"Tremolo"}}},
					{{"name", "Spiccato"}, {"articulations", {"Spiccato"}}}}}});
	CHECK(slotOf(0) == "Tremolo");
	CHECK(slotOf(1) == "Spiccato");

	// A loop of aliases ends: Tremolo and Spiccato name each other, so each plays the other's slot.
	f.call("articulationMap.set",
		{{"map", id},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Tremolo"}, {"type", "direction"}, {"group", 0}, {"alias", "Spiccato"}},
					{{"name", "Spiccato"}, {"type", "direction"}, {"group", 0}, {"alias", "Tremolo"}},
					{{"name", "Ricochet"}, {"type", "direction"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Plain"}}, {{"name", "Tremolo"}, {"articulations", {"Tremolo"}}},
					{{"name", "Spiccato"}, {"articulations", {"Spiccato"}}}}}});
	CHECK(slotOf(0) == "Spiccato");
}

TEST_CASE("a note's articulation keeps its playback technique when another map plays it", "[integration]")
{
	// #3381, pp. 1277-1278: two maps name the same technique differently, and the notes keep their articulations. A
	// note's articulation that the map doesn't know plays the articulation of its technique, which is saved with
	// the project, also after the map that knew its name is gone.
	Fixture f;
	const uint64_t strings =
		f.call("articulationMap.add",
			 {{"name", "Strings"}, {"groups", {"Articulation"}},
				 {"articulations",
					 {{{"name", "Pizzicato"}, {"type", "attribute"}, {"group", 0},
						 {"playbackTechnique", "pizzicato"}}}},
				 {"slots", {{{"name", "Plain"}}, {{"name", "Pizz"}, {"articulations", {"Pizzicato"}}}}}})
			.at("map")
			.at("id")
			.get<uint64_t>();
	f.call("track.set", {{"track", f.track}, {"articulationMap", strings}});
	const uint64_t note = f.call("note.add",
							   {{"part", f.part},
								   {"notes",
									   {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
										   {"articulations", {"Pizzicato"}}}}}})
							  .at("notes")
							  .at(0)
							  .at("id")
							  .get<uint64_t>();
	const auto slot = [&f]
	{
		const Json listed = f.call("articulationMap.soundSlots", {{"part", f.part}}).at("notes");
		return listed.at(0).at("name").get<std::string>();
	};
	REQUIRE(slot() == "Pizz");
	CHECK(f.partJson().at("notes").at(0).at("articulationTechniques") == Json{{"Pizzicato", "pizzicato"}});

	// The map that named the articulation is gone, and another one names that technique "pizz": the note keeps its
	// articulation and plays that map's slot for the technique.
	f.call("articulationMap.remove", {{"map", strings}});
	f.call("articulationMap.add",
		{{"name", "Keys"}, {"groups", {"Articulation"}},
			{"articulations",
				{{{"name", "pizz"}, {"type", "attribute"}, {"group", 0}, {"playbackTechnique", "pizzicato"}}}},
			{"slots", {{{"name", "Plain"}}, {{"name", "Pizz"}, {"articulations", {"pizz"}}}}}});
	f.call("track.set", {{"track", f.track}, {"articulationMap", f.maps().at(0).at("id").get<uint64_t>()}});
	CHECK(f.partJson().at("notes").at(0).at("articulations") == Json::array({"Pizzicato"}));
	REQUIRE(slot() == "Pizz");
	CHECK(f.call("articulationMap.soundSlots", {{"part", f.part}}).at("notes").at(0).at("note") == note);

	// Saved and loaded, the technique is still with the note, also with the map that knew its name gone.
	const test::TempDir dir;
	const std::string project = (dir.path() / "switched.dawproject").u8string();
	f.call("project.save", {{"path", project}});
	f.call("project.new");
	f.call("project.load", {{"path", project}});
	REQUIRE(slot() == "Pizz");
}

TEST_CASE("articulation maps have MIDI 2.0 attribute outputs and old maps load unchanged", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "orchestral.dawproject").u8string();
	const Json oldMap = f.call("articulationMap.add", stringsSettings()).at("map");
	const Json map = f.call("articulationMap.add", attributeSettings()).at("map");
	const auto id = map.at("id").get<uint64_t>();
	CHECK(map.at("slots").at(1).at("outputs").at(0) ==
		Json{{"status", "attribute"}, {"data1", 17}, {"data2", 40960}, {"off", false}});
	CHECK(map.at("slots").at(1).at("outputs").at(1) ==
		Json{{"status", "note"}, {"data1", 25}, {"data2", 100}, {"off", false}});

	for (const Json& outputs : {Json{{{"status", "attribute"}, {"data1", 15}, {"data2", 0}}},
			 Json{{{"status", "attribute"}, {"data1", 32}, {"data2", 0}}},
			 Json{{{"status", "attribute"}, {"data1", 17}, {"data2", 65536}}},
			 Json{{{"status", "attribute"}, {"data1", 17}, {"data2", 0}, {"off", true}}},
			 Json{{{"status", "attribute"}, {"data1", 17}, {"data2", 0}},
				 {{"status", "attribute"}, {"data1", 18}, {"data2", 0}}}})
		CHECK(!f.client
				.call("articulationMap.set", {{"map", id}, {"slots", {{{"name", "Pizzicato"}, {"outputs", outputs}}}}})
				.ok());

	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json loaded = f.call("project.get");
	CHECK(loaded.at("articulationMaps") == Json::array({oldMap, map}));
	// The old map's outputs have no attribute and load as they were saved.
	CHECK(loaded.at("articulationMaps").at(0) == oldMap);
	CHECK(loaded.at("articulationMaps").at(1) == map);
}

TEST_CASE("a note's articulation sends its slot's MIDI 2.0 attribute to a plugin and key switches to MIDI 1.0",
	"[integration]")
{
	engine::Engine engine(audio::makeBackends());
	engine::Client client(engine);
	auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	auto capture = std::make_shared<CapturedNote>();
	engine.setRenderPluginFactory(
		[capture](
			const std::string& plugin, uint32_t /*channels*/, plugin::Host& /*host*/) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "test:attributeCapture")
				return std::make_unique<AttributeCapturePlugin>(capture);
			return nullptr;
		});
	registerCapturePlugin(engine);
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	run("channel.set", {{"channel", channel}, {"instrument", "test:attributeCapture"}});
	const auto map = run("articulationMap.add", attributeSettings()).at("map").at("id");
	run("track.set", {{"track", track}, {"articulationMap", map}});
	const auto part =
		run("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part").at("id").get<uint64_t>();
	run("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Pizzicato"}}}}}});
	run("audio.updatePlugins");
	engine.pluginHosts().run([] {}).get();
	run("audio.updatePlugins");
	run("transport.play");
	run("audio.render", {{"frames", 256}});
	const size_t count = std::min<size_t>(capture->count.load(), capture->events.size());
	bool note = false;
	bool keySwitch = false;
	for (size_t i = 0; i < count; ++i)
	{
		const plugin::Event& event = capture->events[i];
		if (event.key == 60)
		{
			note = true;
			CHECK(plugin::noteAttributeType(event) == 0x11);
			CHECK(plugin::noteAttributeData(event) == 0xA000);
		}
		if (event.key == 25)
			keySwitch = true;
	}
	CHECK(note);
	CHECK(keySwitch);

	// MIDI 1.0 outputs get the map's key switch instead: the note probe captures it as a note.
	engine::Engine midi1(audio::makeBackends());
	engine::Client midi1Client(midi1);
	auto call1 = [&midi1Client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = midi1Client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	call1("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json midiAdded = call1("track.add", {{"type", "instrument"}});
	const auto midiTrack = midiAdded.at("track").at("id").get<uint64_t>();
	const auto midiChannel = midiAdded.at("channel").at("id").get<uint64_t>();
	call1("channel.set", {{"channel", midiChannel}, {"instrument", "noteProbe"}});
	const auto midiMap = call1("articulationMap.add", attributeSettings()).at("map").at("id");
	call1("track.set", {{"track", midiTrack}, {"articulationMap", midiMap}});
	const auto midiPart = call1("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	call1("note.add",
		{{"part", midiPart},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Pizzicato"}}}}}});
	call1("audio.updatePlugins");
	call1("midi.capture", {{"start", true}});
	call1("transport.play");
	call1("audio.render", {{"frames", 512}});
	std::vector<int> notesPlayed;
	const Json captureJson = call1("midi.capture");
	for (const Json& captured : captureJson.at("captured"))
	{
		const std::vector<int> bytes = captured.at("bytes").get<std::vector<int>>();
		if ((bytes.at(0) & 0xF0) == 0x90)
			notesPlayed.push_back(bytes.at(1));
	}
	CHECK(std::find(notesPlayed.begin(), notesPlayed.end(), 25) != notesPlayed.end());
	CHECK(std::find(notesPlayed.begin(), notesPlayed.end(), 60) != notesPlayed.end());
}

TEST_CASE("recording incoming MIDI 2.0 articulation attributes sets the notes' articulations", "[integration]")
{
	engine::Engine engine(audio::makeBackends());
	engine::Client client(engine);
	auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	auto reject = [&client](const std::string& command, Json parameters)
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"recordEnable", true}});
	const auto map = run("articulationMap.add", attributeSettings()).at("map").at("id");
	run("track.set", {{"track", track}, {"articulationMap", map}});
	// A note-on's attribute is the orchestral profile's classification 16-31 with 16-bit data; only on a note-on.
	CHECK_THAT(
		reject("midi.inject",
			{{"channel", channel},
				{"messages",
					{{{"position", 0}, {"bytes", {0x90, 60, 100}}, {"attribute", {{"type", 15}, {"data", 0}}}}}}}),
		ContainsSubstring("attribute.type"));
	CHECK_THAT(reject("midi.inject",
				   {{"channel", channel},
					   {"messages",
						   {{{"position", 0}, {"bytes", {0x80, 60, 0}}, {"attribute", {{"type", 17}, {"data", 0}}}}}}}),
		ContainsSubstring("note-on"));
	run("transport.record");
	run("midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 1000}, {"bytes", {0x90, 60, 100}}, {"attribute", {{"type", 17}, {"data", 40960}}}},
					{{"position", 3000}, {"bytes", {0x80, 60, 0}}}}}});
	run("audio.render", {{"frames", 4000}});
	run("transport.stop");
	run("audio.render", {{"frames", 640}});
	const Json recorded = waitForEvent(client, "recording.added");
	REQUIRE(recorded.is_object());
	const Json midiParts = run("project.get").at("midiParts");
	REQUIRE(midiParts.size() == 1);
	REQUIRE(midiParts.at(0).at("notes").size() == 1);
	const Json& note = midiParts.at(0).at("notes").at(0);
	CHECK(note.at("articulations") == Json{"Pizzicato"});
	CHECK(!note.contains("midi2Attribute"));
}

TEST_CASE("a MIDI 2.0 input port records a note's articulation attribute and selects its slot", "[integration]")
{
	auto dummy = std::make_unique<midi::DummyBackend>();
	midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys", true);
	std::vector<std::unique_ptr<midi::Backend>> midiBackends;
	midiBackends.push_back(std::move(dummy));
	engine::Engine engine(audio::makeBackends(), {}, std::move(midiBackends));
	engine::Client client(engine);
	auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"recordEnable", true}});
	const auto map = run("articulationMap.add", attributeSettings()).at("map").at("id");
	run("track.set", {{"track", track}, {"articulationMap", map}});
	const Json ports = run("midi.ports").at("ports");
	REQUIRE(!ports.empty());
	CHECK(ports.at(0).at("midi2") == true);
	run("audio.render", {{"frames", 64}}); // the new graph
	const auto keys = backend.openOutput("Keys");
	constexpr HostTime second = 1000000000;
	audio::MidiMessage on;
	on.size = 3;
	on.bytes = {0x90, 60, 100};
	on.attributeType = 0x11; // Pizzicato, subclass 0xA
	on.attributeData = 0xA000;
	audio::MidiMessage off = on;
	off.bytes = {0x80, 60, 0};
	off.attributeType = 0;
	off.attributeData = 0;
	run("transport.record");
	run("audio.render", {{"frames", 64}});
	keys->send(on, gnubase::hostTime() - second); // the next block's first frame
	run("audio.render", {{"frames", 640}});
	keys->send(off, gnubase::hostTime() - second);
	run("audio.render", {{"frames", 640}});
	run("transport.stop");
	run("audio.render", {{"frames", 640}});
	const Json recorded = waitForEvent(client, "recording.added");
	REQUIRE(recorded.is_object());
	const Json midiParts = run("project.get").at("midiParts");
	REQUIRE(midiParts.size() == 1);
	REQUIRE(midiParts.at(0).at("notes").size() == 1);
	const Json& note = midiParts.at(0).at("notes").at(0);
	CHECK(note.at("articulations") == Json{"Pizzicato"});
	CHECK(!note.contains("midi2Attribute"));
}

TEST_CASE("live monitoring selects the sound slot whose attribute a note-on carries", "[integration]")
{
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id");
	const auto channel = added.at("channel").at("id");
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"monitor", true}});
	const Json map = run("articulationMap.add",
		{{"name", "Orchestral"}, {"groups", {"Articulation"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "attribute"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"articulations", {"Arco"}},
					 {"outputs", {{{"status", "attribute"}, {"data1", 0x10}, {"data2", 0}}}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"transpose", 12}, {"channel", 2},
						{"velocity", 50},
						{"outputs", {{{"status", "attribute"}, {"data1", 0x11}, {"data2", 0xA000}}}}}}}})
						 .at("map")
						 .at("id");
	run("track.set", {{"track", track}, {"articulationMap", map}});
	run("audio.render", {{"frames", 64}}); // the new graph
	run("midi.capture", {{"start", true}});
	const auto play = [&](Json messages)
	{
		run("midi.inject", {{"channel", channel}, {"messages", std::move(messages)}});
		run("audio.render", {{"frames", 64}});
		std::vector<std::vector<int>> played;
		const Json capture = run("midi.capture");
		for (const Json& captured : capture.at("captured"))
			played.push_back(captured.at("bytes").get<std::vector<int>>());
		return played;
	};
	// Pizzicato's attribute selects its slot: an octave up, half the velocity and on channel 3.
	CHECK(play({{{"position", 0}, {"bytes", {0x90, 60, 100}}, {"attribute", {{"type", 17}, {"data", 40960}}}},
			  {{"position", 32}, {"bytes", {0x80, 60, 0}}}}) ==
		std::vector<std::vector<int>>{{0x92, 72, 50}, {0x82, 72, 0}});
	// An attribute no slot sends plays as a plain note, as in a recording, and doesn't keep another slot.
	CHECK(play({{{"position", 0}, {"bytes", {0x90, 62, 100}}, {"attribute", {{"type", 18}, {"data", 0}}}},
			  {{"position", 32}, {"bytes", {0x80, 62, 0}}}}) ==
		std::vector<std::vector<int>>{{0x90, 62, 100}, {0x80, 62, 0}});
	CHECK(play({{{"position", 0}, {"bytes", {0x90, 64, 100}}}, {{"position", 32}, {"bytes", {0x80, 64, 0}}}}) ==
		std::vector<std::vector<int>>{{0x90, 64, 100}, {0x80, 64, 0}});
}

TEST_CASE("a live note ends when its key does, and a recorded one keeps the length it was played", "[integration]")
{
	// #3381, p. 1271: a sound slot's Length is a percentage of a length that isn't known while a key is held, so a
	// note played in ends when its key does and keeps that length when it is recorded; playing it back applies the
	// slot's Length once. Velocity, channel and transpose apply to live notes as they do in playback.
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = run("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id");
	const auto channel = added.at("channel").at("id");
	run("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"monitor", true}});
	const Json map = run("articulationMap.add",
		{{"name", "Orchestral"}, {"groups", {"Articulation"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "attribute"}, {"group", 0}},
					{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"articulations", {"Arco"}},
					 {"outputs", {{{"status", "attribute"}, {"data1", 0x10}, {"data2", 0}}}}, {"length", 50}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}}, {"length", 50}, {"transpose", -12},
						{"velocity", 50}, {"channel", 3},
						{"outputs", {{{"status", "attribute"}, {"data1", 0x11}, {"data2", 0}}}}}}}})
						 .at("map")
						 .at("id");
	run("track.set", {{"track", track}, {"articulationMap", map}});
	run("audio.render", {{"frames", 64}}); // the new graph
	run("midi.capture", {{"start", true}});
	run("midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x90, 60, 100}}, {"attribute", {{"type", 17}, {"data", 0}}}},
					{{"position", 32}, {"bytes", {0x80, 60, 0}}}}}});
	run("audio.render", {{"frames", 64}});
	std::vector<std::pair<int, std::vector<int>>> played;
	for (const Json& captured : run("midi.capture").at("captured"))
		played.push_back({captured.at("position").get<int>(), captured.at("bytes").get<std::vector<int>>()});
	// Its slot's transpose, velocity and channel apply, but not its length: the note ends where the key does.
	REQUIRE(played.size() == 2);
	CHECK(played.at(0).second == std::vector<int>{0x93, 48, 50});
	CHECK(played.at(0).first == 0);
	CHECK(played.at(1).second == std::vector<int>{0x83, 48, 0});
	CHECK(played.at(1).first == 32);

	// Played back, the recorded note keeps the length it was played and its slot shortens it once.
	Fixture f;
	const uint64_t id = f.strings();
	const Json note = f.call("note.add",
						   {{"part", f.part},
							   {"notes",
								   {{{"position", 0}, {"length", 2 * g_quarter}, {"pitch", 61}, {"velocity", 0.5},
									   {"articulations", {"Staccato"}}}}}})
						  .at("notes")
						  .at(0);
	REQUIRE(id != 0);
	const engine::RenderNote& staccato = notePlaying(f.rendered(), 61);
	CHECK((staccato.end - staccato.start) * 2 == f.rendered().notes.front().end - f.rendered().notes.front().start);
	CHECK(f.partJson().at("notes").at(0).at("length") == note.at("length"));
}

TEST_CASE("directions are articulation controller events and attributes are the notes' articulations", "[unit]")
{
	Fixture f;
	f.strings();
	const Json direction =
		f.call("controller.add",
			 {{"part", f.part},
				 {"controllers", {{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}})
			.at("controllers")
			.at(0);
	CHECK(direction.at("type") == "articulation");
	CHECK(direction.at("articulation") == "Pizzicato");
	CHECK(direction.at("reset") == false);
	const Json changed =
		f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", direction.at("id")}, {"reset", true}}}}})
			.at("controllers")
			.at(0);
	CHECK(changed.at("reset") == true);
	CHECK_THAT(
		f.fails("controller.add", {{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "articulation"}}}}}),
		ContainsSubstring("articulation"));

	const Json note = f.call("note.add",
						   {{"part", f.part},
							   {"notes",
								   {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
									   {"articulations", {"Staccato"}}}}}})
						  .at("notes")
						  .at(0);
	CHECK(note.at("articulations") == Json{"Staccato"});
	const Json cleared =
		f.call("note.set", {{"part", f.part}, {"notes", {{{"id", note.at("id")}, {"articulations", Json::array()}}}}})
			.at("notes")
			.at(0);
	CHECK(!cleared.contains("articulations"));
	// Directions play nothing themselves.
	CHECK(f.rendered().controllers.empty());
}

TEST_CASE("articulations play the sound slots' output events and MIDI modifiers", "[unit]")
{
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 2 * g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto note = [&f](int64_t position, int pitch, Json articulations)
	{
		f.call("note.add",
			{{"part", f.part},
				{"notes",
					{{{"position", position}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 0.5},
						{"articulations", std::move(articulations)}}}}});
	};
	note(0, 60, Json::array());                                 // Arco, the default slot
	note(g_quarter, 61, {"Staccato"});                          // Staccato
	note(2 * g_quarter, 62, Json::array());                     // Pizzicato from the direction
	note((2 * g_quarter) + (g_quarter / 2), 63, Json::array()); // still Pizzicato: no output events
	note(3 * g_quarter, 64, {"Staccato"});                      // Pizzicato Staccato

	// Without a map the notes play as they are.
	REQUIRE(f.rendered().notes.size() == 5);
	CHECK(f.rendered().controllers.empty());

	f.strings();
	const engine::RenderChannel channel = f.rendered();
	REQUIRE(channel.notes.size() == 7); // and the key switches C0 and C#0
	const engine::RenderNote& arco = notePlaying(channel, 60);
	const engine::RenderNote& c0 = notePlaying(channel, 24);
	CHECK(c0.start == 0);
	CHECK(c0.end == 1);
	CHECK(c0.channel == 0);
	CHECK(c0.keySwitch); // a jump sends it again
	CHECK(arco.start == 0);
	CHECK_FALSE(arco.keySwitch);

	// Staccato: half the length, one and a half times the velocity, controller 32 at 64 where it starts.
	const engine::RenderNote& staccato = notePlaying(channel, 61);
	CHECK((staccato.end - staccato.start) * 2 == (arco.end - arco.start));
	CHECK(staccato.velocity > arco.velocity);
	REQUIRE(channel.controllers.size() == 3);
	CHECK(channel.controllers[0].position == staccato.start);
	CHECK(channel.controllers[0].type == engine::ControllerType::Control);
	CHECK(channel.controllers[0].number == 32);
	CHECK(channel.controllers[0].value == engine::midi::controllerFromMidi1(64));

	// Pizzicato: the key switch C#0 just before the note, both on channel 3; Staccato's off event where it ends.
	const engine::RenderNote& pizzicato = notePlaying(channel, 62);
	const engine::RenderNote& cSharp0 = notePlaying(channel, 25);
	CHECK(cSharp0.start == pizzicato.start - 1);
	CHECK(cSharp0.end == pizzicato.start);
	CHECK(cSharp0.channel == 2);
	CHECK(pizzicato.channel == 2);
	CHECK(notePlaying(channel, 63).channel == 2);
	CHECK(channel.controllers[1].position == pizzicato.start);
	CHECK(channel.controllers[1].number == 32);
	CHECK(channel.controllers[1].value == 0);

	// Pizzicato Staccato: an octave up, after program 5.
	const engine::RenderNote& both = notePlaying(channel, 76);
	CHECK(channel.controllers[2].position == both.start);
	CHECK(channel.controllers[2].type == engine::ControllerType::Program);
	CHECK(channel.controllers[2].number == 5);

	// A reset ends Pizzicato: the last notes play Arco and Staccato again.
	const auto direction = f.partJson().at("controllers").at(0).at("id");
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", direction}, {"reset", true}}}}});
	const engine::RenderChannel reset = f.rendered();
	CHECK(notePlaying(reset, 62).channel == 0);
	CHECK(notePlaying(reset, 64).end - notePlaying(reset, 64).start ==
		notePlaying(reset, 61).end - notePlaying(reset, 61).start);
}

TEST_CASE("the closest sound slot plays notes whose articulations no slot has", "[unit]")
{
	Fixture f;
	Json settings = stringsSettings();
	settings["articulations"].push_back({{"name", "Tremolo"}, {"type", "direction"}, {"group", 0}});
	settings["articulations"].push_back({{"name", "Accent"}, {"type", "attribute"}, {"group", 1}});
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	// Pizzicato with an accent: no slot has both, Pizzicato matches the most important group. Tremolo: no slot
	// matches, the default slot plays.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Tremolo"}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}, {"articulations", {"Accent"}}},
					{{"position", g_quarter}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5}}}}});
	const engine::RenderChannel channel = f.rendered();
	CHECK(notePlaying(channel, 60).channel == 2);
	CHECK(notePlaying(channel, 25).start == 0); // C#0
	CHECK(notePlaying(channel, 61).channel == 0);
	CHECK(notePlaying(channel, 24).start == notePlaying(channel, 61).start - 1); // C0
}

TEST_CASE(
	"the sound slots lane shows the slot each note plays, from the map and part as project.get lists them", "[unit]")
{
	Fixture f;
	f.strings();
	// Pizzicato from the start, reset at the second beat; a staccato note at the third.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"},
						{"reset", true}}}}});
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
						{"articulations", {"Staccato"}}}}}});
	const std::map<uint64_t, size_t> slots = engine::midi::soundSlots(f.maps().at(0), f.partJson());
	REQUIRE(slots.size() == 3);
	CHECK(slots.at(added.at("notes").at(0).at("id").get<uint64_t>()) == 1); // Pizzicato
	CHECK(slots.at(added.at("notes").at(1).at("id").get<uint64_t>()) == 0); // reset: the default slot
	CHECK(slots.at(added.at("notes").at(2).at("id").get<uint64_t>()) == 2); // Staccato

	// articulationMap.soundSlots gives MCP and Lua clients the same, by the part (#1498).
	const Json listed = f.call("articulationMap.soundSlots", {{"part", f.part}});
	CHECK(listed.at("map") == f.maps().at(0).at("id"));
	REQUIRE(listed.at("notes").size() == 3);
	for (const Json& each : listed.at("notes"))
	{
		const auto note = each.at("note").get<uint64_t>();
		CHECK(each.at("slot") == slots.at(note));
		CHECK(each.at("name") == f.maps().at(0).at("slots").at(slots.at(note)).at("name"));
	}
	// A part of a track without a map lists none.
	f.call("track.set", {{"track", f.track}, {"articulationMap", 0}});
	CHECK(f.call("articulationMap.soundSlots", {{"part", f.part}}) == Json{{"map", 0}, {"notes", Json::array()}});
	CHECK_THAT(f.fails("articulationMap.soundSlots", {{"part", 999999}}), ContainsSubstring("999999"));
}

TEST_CASE("an Articulations lane is a lane of the editor views, which controller.line doesn't draw on", "[unit]")
{
	Fixture f;
	f.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	const Json view = f.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "articulations"}}}}});
	CHECK(view.at("lanes") == Json::array({{{"type", "articulations"}, {"number", 0}}}));
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", {{"type", "articulations"}}}, {"mode", "line"},
					   {"from", {{"position", 0}, {"value", 0}}}, {"to", {{"position", g_quarter}, {"value", 1}}}}),
		ContainsSubstring("controller lane type"));
}

TEST_CASE("note.setArticulation sets an attribute in place of its group's, or takes it away", "[unit]")
{
	// #3381, p. 1290: the editors' Articulations menus and the info line's field set an attribute on notes, in
	// place of the attribute of its group, or take it away. The command does it with the map's groups, so that a
	// view whose copy of the project is behind changes nothing but which way the choice goes.
	Fixture f;
	const Json map = f.call("articulationMap.add",
						  {{"name", "Strings"}, {"groups", {"Length", "Technique"}},
							  {"articulations",
								  {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}},
									  {{"name", "Legato"}, {"type", "attribute"}, {"group", 0}},
									  {{"name", "SulTasto"}, {"type", "attribute"}, {"group", 1}}}}})
						 .at("map");
	f.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
	const auto first = added.at("notes").at(0).at("id").get<uint64_t>();
	const auto second = added.at("notes").at(1).at("id").get<uint64_t>();
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", first}, {"articulations", {"Staccato", "SulTasto"}}}}}});
	const auto attributesOf = [&f](uint64_t id)
	{
		const Json part = f.partJson(); // the temporary must outlive the loop over its notes
		for (const Json& note : part.at("notes"))
			if (note.at("id") == id)
				return note.value("articulations", Json::array());
		return Json::array();
	};
	REQUIRE(attributesOf(first) == Json{"Staccato", "SulTasto"});

	// Legato takes Staccato's place in the group Length on each note, and leaves SulTasto of the other group.
	const Json changed =
		f.call("note.setArticulation", {{"part", f.part}, {"articulation", "Legato"}, {"notes", {first, second}}});
	CHECK(changed.at("notes").size() == 2);
	CHECK(attributesOf(first) == Json{"SulTasto", "Legato"});
	CHECK(attributesOf(second) == Json{"Legato"});
	// Twice: nothing changes the second time.
	CHECK(f.call("note.setArticulation", {{"part", f.part}, {"articulation", "Legato"}, {"notes", {first, second}}})
			.at("notes")
			.empty());
	// A name the map doesn't have as an attribute comes alone and goes alone.
	f.call("note.setArticulation", {{"part", f.part}, {"articulation", "Marcato"}, {"notes", {first}}});
	CHECK(attributesOf(first) == Json{"SulTasto", "Legato", "Marcato"});
	// With on false the attribute goes from every note named, as one undo step that history.undo takes back.
	const auto position = f.call("history.get").at("position").get<int64_t>();
	f.call("note.setArticulation",
		{{"part", f.part}, {"articulation", "Legato"}, {"on", false}, {"notes", {first, second}}});
	CHECK(attributesOf(first) == Json{"SulTasto", "Marcato"});
	CHECK(attributesOf(second).empty());
	CHECK(f.call("history.get").at("position").get<int64_t>() == position + 1);
	f.call("history.undo");
	CHECK(attributesOf(first) == Json{"SulTasto", "Legato", "Marcato"});
	CHECK(attributesOf(second) == Json{"Legato"});
	// A note the part doesn't have changes nothing.
	CHECK_THAT(f.fails("note.setArticulation", {{"part", f.part}, {"articulation", "Legato"}, {"notes", {999}}}),
		ContainsSubstring("no note 999"));
}

TEST_CASE("articulation maps export to a file and import from it unchanged", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "strings.articulationmap").u8string();
	const auto id = f.strings();
	Json before;
	for (const Json& map : f.maps())
		if (map.at("id") == id)
			before = map;
	f.call("articulationMap.export", {{"map", id}, {"path", file}});

	const Json imported = f.call("articulationMap.import", {{"path", file}}).at("map");
	CHECK(imported.at("id") != id);
	Json expected = before;
	expected["id"] = imported.at("id");
	CHECK(imported == expected);
	CHECK(f.maps().size() == 2);
	f.call("history.undo"); // one undo step
	CHECK(f.maps().size() == 1);

	CHECK_THAT(f.fails("articulationMap.import", {{"path", (dir.path() / "missing.articulationmap").u8string()}}),
		ContainsSubstring("missing.articulationmap"));
	{
		std::ofstream bad(dir.path() / "bad.articulationmap");
		bad << "{\"something\": 1}";
	}
	CHECK_THAT(f.fails("articulationMap.import", {{"path", (dir.path() / "bad.articulationmap").u8string()}}),
		ContainsSubstring("isn't an articulation map"));
	CHECK_THAT(f.fails("articulationMap.export", {{"map", 999}, {"path", file}}),
		ContainsSubstring("no articulation map 999"));
}

TEST_CASE(
	"Import Key Switches adds a direction and a sound slot for each key switch of the track's instrument", "[unit]")
{
	// The test synth reports the key switches Sustain (C-2, 0) and Staccato (C#-2, 1) through the plugin wrapper.
	Fixture f;
	const auto channel = f.trackJson().at("channel");
	f.call("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	CHECK_THAT(f.fails("articulationMap.add", {{"keySwitches", f.track}}), ContainsSubstring("no key switches"));
	CHECK_THAT(f.fails("articulationMap.add", {{"keySwitches", 999}}), ContainsSubstring("no MIDI or instrument"));
	CHECK(f.maps().empty());

	f.call("channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	const Json map = f.call("articulationMap.add", {{"name", "Synth"}, {"keySwitches", f.track}}).at("map");
	CHECK(map.at("name") == "Synth");
	CHECK(map.at("groups") == Json{"Group 1"});
	CHECK(map.at("articulations") ==
		Json{{{"name", "Sustain"}, {"type", "direction"}, {"group", 0}},
			{{"name", "Staccato"}, {"type", "direction"}, {"group", 0}}});
	REQUIRE(map.at("slots").size() == 2);
	for (size_t i = 0; i < 2; ++i)
	{
		const Json& slot = map.at("slots").at(i);
		const std::string name = i == 0 ? "Sustain" : "Staccato";
		CHECK(slot.at("name") == name);
		CHECK(slot.at("articulations") == Json{name});
		CHECK(slot.at("trigger") == i);
		CHECK(slot.at("outputs") == Json{{{"status", "note"}, {"data1", i}, {"data2", 100}, {"off", false}}});
	}
	f.call("history.undo"); // one undo step
	CHECK(f.maps().empty());

	// A MIDI track's are those of the instrument track it plays; what is given changes the imported map.
	const auto midi = f.call("track.add", {{"type", "midi"}, {"output", channel}}).at("track").at("id").get<uint64_t>();
	const Json fromMidi =
		f.call("articulationMap.add", {{"keySwitches", midi}, {"remoteTrigger", "programChange"}}).at("map");
	CHECK(fromMidi.at("name") == "New Map");
	CHECK(fromMidi.at("slots").size() == 2);
	CHECK(fromMidi.at("remoteTrigger") == "programChange");
	const auto unplayed = f.call("track.add", {{"type", "midi"}}).at("track").at("id");
	CHECK_THAT(f.fails("articulationMap.add", {{"keySwitches", unplayed}}), ContainsSubstring("no key switches"));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("Import Key Switches takes those of the preset a plugin instrument has loaded", "[integration]")
{
	const bool hosted = GENERATE(false, true);
	CAPTURE(hosted);
	Fixture f;
	if (hosted)
		f.engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	else
		f.engine.setRenderPluginFactory(
			[](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
			{ return gnubase::testformat::createTestPlugin(plugin, host); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:synth";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.synth";
	descriptor.name = "GNUbase Test Synth";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"instrument"};
	f.engine.pluginManager().noteLoaded({"test:synth", "", "GNUbase"}, descriptor);
	const Json channel = f.trackJson().at("channel");
	f.call("channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	// No plugin runs without a device.
	CHECK_THAT(f.fails("articulationMap.add", {{"keySwitches", f.track}}), ContainsSubstring("no key switches"));
	f.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	f.engine.pluginHosts().run([] {}).get(); // the plugin is made on the job thread

	const auto imported = [&f](const Json& track)
	{
		const Json map = f.call("articulationMap.add", {{"keySwitches", track}}).at("map");
		std::vector<std::pair<std::string, int>> slots;
		for (const Json& slot : map.at("slots"))
			slots.emplace_back(slot.at("name").get<std::string>(), slot.at("trigger").get<int>());
		return slots;
	};
	using Slots = std::vector<std::pair<std::string, int>>;
	CHECK(imported(f.track) == Slots{{"Legato", 24}, {"Tremolo", 25}});

	// The preset changed after the plugin was made: its key switches count now, also for a MIDI track playing it.
	const Json loading = f.call("plugin.loadPreset", {{"slot", channel}, {"name", "Soft"}, {"key", "soft"}});
	REQUIRE(gnubase::test::waitForJob(f.client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const Slots pizzicato{{"Pizzicato", 26}};
	CHECK(imported(f.track) == pizzicato);
	const Json midi = f.call("track.add", {{"type", "midi"}, {"output", channel}}).at("track").at("id");
	CHECK(imported(midi) == pizzicato);
}
#endif

TEST_CASE("articulation maps, the tracks' maps and the articulations are saved and loaded", "[integration]")
{
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "articulations.dawproject").u8string();
	const auto id = f.strings();
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Arco"}, {"reset", true}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	const Json before = f.call("project.get");
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	const Json after = f.call("project.get");
	CHECK(after.at("articulationMaps") == before.at("articulationMaps"));
	CHECK(after.at("midiParts") == before.at("midiParts"));
	CHECK(f.trackJson().at("articulationMap") == id);
}

TEST_CASE("remote triggers in a recording select sound slots", "[unit]")
{
	Fixture f;
	const auto id = f.strings();
	const auto record = [&f](Json notes, Json controllers)
	{
		f.call("recording.add",
			{{"tracks",
				{{{"track", f.track}, {"takes", {{{"position", 0}, {"length", 48000}}}}, {"notes", std::move(notes)},
					{"controllers", std::move(controllers)}}}}});
		const Json parts = f.call("project.get").at("midiParts");
		REQUIRE(parts.size() == 2);
		return parts.at(1);
	};
	const auto key = [](int64_t position, int64_t length, int pitch)
	{ return Json{{"position", position}, {"length", length}, {"pitch", pitch}, {"velocity", 0.5}}; };
	const auto directions = [](const Json& part)
	{
		std::vector<std::pair<std::string, bool>> found;
		for (const Json& controller : part.at("controllers"))
			if (controller.at("type") == "articulation")
				found.emplace_back(
					controller.at("articulation").get<std::string>(), controller.at("reset").get<bool>());
		return found;
	};
	using Directions = std::vector<std::pair<std::string, bool>>;

	SECTION("key switches with latch: the slot stays until the next key switch")
	{
		// 37 selects Pizzicato, 38 Staccato, 36 Arco, the default slot.
		const Json part = record(Json::array({key(0, 100, 37), key(1000, 500, 60), key(20000, 100, 38),
									 key(24000, 500, 62), key(30000, 100, 36), key(40000, 500, 64)}),
			Json::array());
		const Json& notes = part.at("notes");
		REQUIRE(notes.size() == 3); // the key switches aren't recorded as notes
		CHECK(notes.at(0).at("pitch") == 60);
		CHECK(!notes.at(0).contains("articulations"));
		CHECK(notes.at(1).at("articulations") == Json{"Staccato"});
		CHECK(!notes.at(2).contains("articulations"));
		// Pizzicato, then a reset of its group for Staccato and Arco, which don't have one of its directions.
		CHECK(directions(part) == Directions{{"Pizzicato", false}, {"Arco", true}, {"Arco", true}});
	}
	SECTION("key switches without latch: the default slot is back when the key is released")
	{
		f.call("articulationMap.set", {{"map", id}, {"latch", false}});
		const Json part =
			record(Json::array({key(0, 5000, 37), key(1000, 500, 60), key(6000, 500, 62)}), Json::array());
		CHECK(part.at("notes").size() == 2);
		CHECK(directions(part) == Directions{{"Pizzicato", false}, {"Arco", true}});
		CHECK(part.at("controllers").at(1).at("position").get<int64_t>() > 0);
	}
	SECTION("program changes")
	{
		f.call("articulationMap.set",
			{{"map", id}, {"remoteTrigger", "programChange"},
				{"slots",
					{{{"name", "Arco"}, {"trigger", 0}},
						{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 1}}}}});
		const Json part = record(Json::array({key(1000, 500, 37)}),
			Json::array({{{"position", 0}, {"type", "program"}, {"number", 1}},
				{{"position", 10}, {"type", "program"}, {"number", 9}}}));
		CHECK(part.at("notes").size() == 1); // without key switches, notes stay notes
		CHECK(directions(part) == Directions{{"Pizzicato", false}});
		CHECK(part.at("controllers").size() == 2); // program 9 triggers nothing
	}
	SECTION("add-on slots")
	{
		// E1 turns the add-on Sordino on, the direction Con sordino of the group Mute; F1 the add-on Accent, an
		// attribute of the group Accent.
		Json settings = stringsSettings();
		settings["map"] = id;
		settings["groups"].push_back("Mute");
		settings["groups"].push_back("Accent");
		settings["articulations"].push_back({{"name", "Con sordino"}, {"type", "direction"}, {"group", 2}});
		settings["articulations"].push_back({{"name", "Accent"}, {"type", "attribute"}, {"group", 3}});
		settings["slots"].push_back(
			{{"name", "Sordino"}, {"addOn", true}, {"articulations", {"Con sordino"}}, {"trigger", 40}});
		settings["slots"].push_back(
			{{"name", "Accent"}, {"addOn", true}, {"articulations", {"Accent"}}, {"trigger", 41}});
		// The directions in the order of their positions: position, as recorded, name and reset. The part has
		// ticks, the recording samples: the first note, recorded at sample, gives the scale.
		const auto placed = [](const Json& part, int64_t sample)
		{
			const double scale = part.at("notes").at(0).at("position").get<double>() / static_cast<double>(sample);
			std::vector<std::tuple<int64_t, std::string, bool>> found;
			for (const Json& controller : part.at("controllers"))
				if (controller.at("type") == "articulation")
					found.emplace_back(std::llround(controller.at("position").get<double>() / scale),
						controller.at("articulation").get<std::string>(), controller.at("reset").get<bool>());
			std::sort(found.begin(), found.end());
			return found;
		};
		using Placed = std::vector<std::tuple<int64_t, std::string, bool>>;

		SECTION("with latch, a slot of another group keeps them, and their attributes stay on the notes")
		{
			f.call("articulationMap.set", settings);
			const Json part = record(
				Json::array({key(0, 100, 40), key(0, 100, 41), key(1000, 100, 37), key(2000, 500, 60)}), Json::array());
			REQUIRE(part.at("notes").size() == 1);
			CHECK(part.at("notes").at(0).at("articulations") == Json{"Accent"});
			CHECK(placed(part, 2000) == Placed{{0, "Con sordino", false}, {1000, "Pizzicato", false}});
		}
		SECTION("without latch, one pressed and released while another slot's key is held")
		{
			settings["latch"] = false;
			f.call("articulationMap.set", settings);
			// Pizzicato held, Sordino and Accent pressed and released meanwhile: Arco is back where Pizzicato's key
			// is released.
			const Json part = record(Json::array({key(0, 5000, 37), key(1000, 1000, 40), key(1000, 1000, 41),
										 key(1500, 100, 60), key(3000, 100, 62), key(6000, 100, 64)}),
				Json::array());
			const Json& notes = part.at("notes");
			REQUIRE(notes.size() == 3);
			CHECK(notes.at(0).at("articulations") == Json{"Accent"});
			CHECK(!notes.at(1).contains("articulations"));
			CHECK(!notes.at(2).contains("articulations"));
			CHECK(placed(part, 1500) ==
				Placed{{0, "Con sordino", true}, {0, "Pizzicato", false}, {1000, "Con sordino", false},
					{2000, "Con sordino", true}, {5000, "Arco", true}, {5000, "Con sordino", true}});
		}
		SECTION("without latch, the default slot coming back leaves the groups of one still held alone")
		{
			// Arco, the default slot, plays Senza sordino of Sordino's group Mute. Pizzicato held, Sordino pressed
			// meanwhile and held past Pizzicato's release: Arco is back in the group Technique there, but Sordino
			// keeps the group Mute until its own release, as the track keeps it on while it records (#1718).
			settings["latch"] = false;
			settings["articulations"].push_back({{"name", "Senza sordino"}, {"type", "direction"}, {"group", 2}});
			settings["slots"][0]["articulations"] = {"Senza sordino"};
			f.call("articulationMap.set", settings);
			const Json part =
				record(Json::array({key(0, 5000, 37), key(1000, 8000, 40), key(6000, 100, 60)}), Json::array());
			REQUIRE(part.at("notes").size() == 1);
			CHECK(placed(part, 6000) ==
				Placed{{0, "Con sordino", true}, {0, "Pizzicato", false}, {1000, "Con sordino", false},
					{5000, "Arco", true}, {9000, "Con sordino", true}});
		}
		SECTION("a slot with an articulation of their groups takes their place there")
		{
			// Senza sordino of the group Mute and Tenuto of the group Accent; the slot Open plays both with Pizzicato
			// (#1667, #1669).
			settings["articulations"].push_back({{"name", "Senza sordino"}, {"type", "direction"}, {"group", 2}});
			settings["articulations"].push_back({{"name", "Tenuto"}, {"type", "attribute"}, {"group", 3}});
			settings["slots"].push_back(
				{{"name", "Open"}, {"articulations", {"Pizzicato", "Senza sordino", "Tenuto"}}, {"trigger", 42}});
			f.call("articulationMap.set", settings);
			const Json part = record(
				Json::array({key(0, 100, 40), key(0, 100, 41), key(1000, 100, 42), key(2000, 500, 60)}), Json::array());
			REQUIRE(part.at("notes").size() == 1);
			CHECK(part.at("notes").at(0).at("articulations") == Json{"Tenuto"});
			CHECK(placed(part, 2000) ==
				Placed{{0, "Con sordino", false}, {1000, "Pizzicato", false}, {1000, "Senza sordino", false}});
		}
		SECTION("a second add-on slot of their groups replaces them")
		{
			settings["articulations"].push_back({{"name", "Senza sordino"}, {"type", "direction"}, {"group", 2}});
			settings["articulations"].push_back({{"name", "Tenuto"}, {"type", "attribute"}, {"group", 3}});
			settings["slots"].push_back(
				{{"name", "Open"}, {"addOn", true}, {"articulations", {"Senza sordino"}}, {"trigger", 42}});
			settings["slots"].push_back(
				{{"name", "Tenuto"}, {"addOn", true}, {"articulations", {"Tenuto"}}, {"trigger", 43}});
			f.call("articulationMap.set", settings);
			const Json part = record(Json::array({key(0, 100, 40), key(0, 100, 41), key(500, 100, 60),
										 key(1000, 100, 42), key(1000, 100, 43), key(2000, 100, 62)}),
				Json::array());
			const Json& notes = part.at("notes");
			REQUIRE(notes.size() == 2);
			CHECK(notes.at(0).at("articulations") == Json{"Accent"});
			CHECK(notes.at(1).at("articulations") == Json{"Tenuto"});
			CHECK(placed(part, 500) == Placed{{0, "Con sordino", false}, {1000, "Senza sordino", false}});
		}
		SECTION("program changes")
		{
			settings["remoteTrigger"] = "programChange";
			f.call("articulationMap.set", settings);
			const Json part = record(Json::array({key(2000, 100, 60)}),
				Json::array({{{"position", 0}, {"type", "program"}, {"number", 40}},
					{{"position", 0}, {"type", "program"}, {"number", 41}}}));
			REQUIRE(part.at("notes").size() == 1);
			CHECK(part.at("notes").at(0).at("articulations") == Json{"Accent"});
			CHECK(placed(part, 2000) == Placed{{0, "Con sordino", false}});
			CHECK(part.at("controllers").size() == 1); // the program changes that trigger aren't recorded
		}
	}
}

TEST_CASE("renaming or removing an articulation does so in the parts of the tracks that use the map", "[unit]")
{
	Fixture f;
	const auto id = f.strings();
	// Another track with a part that has the same names, without the map: it keeps them.
	const auto other = f.call("track.add", {{"type", "midi"}}).at("track").at("id");
	const auto otherPart =
		f.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}}).at("part").at("id");
	for (const Json& part : {Json(f.part), otherPart})
	{
		f.call("controller.add",
			{{"part", part},
				{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
		f.call("note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
						{"articulations", {"Staccato"}}}}}});
	}
	const auto partNamed = [&f](const Json& id)
	{
		Json found;
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("id") == id)
				found = part;
		REQUIRE(found.is_object());
		return found;
	};
	const Json before = partNamed(f.part);

	// Renamed where they are in the list, as the setup renames them: Pizzicato to Pizz, Staccato to Stacc.
	Json settings = stringsSettings();
	settings["articulations"][1]["name"] = "Pizz";
	settings["articulations"][2]["name"] = "Stacc";
	settings["slots"][1]["articulations"] = {"Pizz"};
	settings["slots"][2]["articulations"] = {"Stacc"};
	settings["slots"][3]["articulations"] = {"Pizz", "Stacc"};
	settings["map"] = id;
	f.call("articulationMap.set", settings);
	CHECK(partNamed(f.part).at("controllers").at(0).at("articulation") == "Pizz");
	CHECK(partNamed(f.part).at("notes").at(0).at("articulations") == Json{"Stacc"});
	CHECK(partNamed(otherPart).at("controllers").at(0).at("articulation") == "Pizzicato");
	CHECK(partNamed(otherPart).at("notes").at(0).at("articulations") == Json{"Staccato"});
	f.call("history.undo"); // with the map, in one step
	CHECK(partNamed(f.part) == before);

	// Removed: the directions go, and the notes lose the attribute.
	f.call("articulationMap.set",
		{{"map", id}, {"articulations", {stringsSettings().at("articulations").at(0)}},
			{"slots", {stringsSettings().at("slots").at(0)}}});
	CHECK(partNamed(f.part).at("controllers").empty());
	CHECK(!partNamed(f.part).at("notes").at(0).contains("articulations"));
	CHECK(partNamed(otherPart).at("controllers").size() == 1);
	f.call("history.undo");
	CHECK(partNamed(f.part) == before);
}

TEST_CASE("renaming or removing an articulation does so in what a part hides before its start", "[unit]")
{
	// #2958.
	Fixture f;
	const auto id = f.strings();
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	const auto size = [&f](int64_t ticks)
	{ f.call("event.resize", {{"events", {f.part}}, {"edge", "start"}, {"ticks", ticks}}); };
	const auto part = [&f]
	{
		const Json project = f.call("project.get");
		REQUIRE(project.at("midiParts").size() == 1);
		return project.at("midiParts").at(0);
	};
	size(120);
	const Json sized = part();
	REQUIRE(sized.at("hiddenNotes").size() == 1);
	REQUIRE(sized.at("hiddenControllers").size() == 1);

	Json settings = stringsSettings();
	settings["articulations"][1]["name"] = "Pizz";
	settings["articulations"][2]["name"] = "Stacc";
	settings["slots"][1]["articulations"] = {"Pizz"};
	settings["slots"][2]["articulations"] = {"Stacc"};
	settings["slots"][3]["articulations"] = {"Pizz", "Stacc"};
	settings["map"] = id;
	f.call("articulationMap.set", settings);
	size(-120);
	CHECK(part().at("controllers").at(0).at("articulation") == "Pizz");
	CHECK(part().at("notes").at(0).at("articulations") == Json{"Stacc"});
	f.call("history.undo");
	f.call("history.undo"); // with the map, in one step
	CHECK(part() == sized);

	f.call("articulationMap.set",
		{{"map", id}, {"articulations", {stringsSettings().at("articulations").at(0)}},
			{"slots", {stringsSettings().at("slots").at(0)}}});
	size(-120);
	CHECK(part().at("controllers").empty());
	REQUIRE(part().at("notes").size() == 1);
	CHECK(!part().at("notes").at(0).contains("articulations"));
}

TEST_CASE("renaming or removing an articulation does so in shared copies and other track versions", "[unit]")
{
	Fixture f;
	const auto id = f.strings();
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	// Pizzicato renamed to Pizz and Staccato to Stacc, as the setup renames them, or both removed.
	Json renamed = stringsSettings();
	renamed["articulations"][1]["name"] = "Pizz";
	renamed["articulations"][2]["name"] = "Stacc";
	renamed["slots"][1]["articulations"] = {"Pizz"};
	renamed["slots"][2]["articulations"] = {"Stacc"};
	renamed["slots"][3]["articulations"] = {"Pizz", "Stacc"};
	renamed["map"] = id;
	const Json removed = {{"map", id}, {"articulations", {stringsSettings().at("articulations").at(0)}},
		{"slots", {stringsSettings().at("slots").at(0)}}};
	// The direction's name, or empty without one, and the note's attributes, of the part on a track.
	const auto onTrack = [&f](const Json& track)
	{
		std::pair<std::string, Json> found;
		const Json project = f.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("track") == track)
			{
				const Json& controllers = part.at("controllers");
				found.first = controllers.empty() ? "" : controllers.at(0).at("articulation").get<std::string>();
				found.second = part.at("notes").at(0).value("articulations", Json::array());
			}
		return found;
	};
	using Found = std::pair<std::string, Json>;

	SECTION("a shared copy on a track without the map")
	{
		const auto other = f.call("track.add", {{"type", "instrument"}}).at("track").at("id");
		f.call("event.copy", {{"events", {f.part}}, {"ticks", g_bar}, {"track", other}, {"shared", true}});
		f.call("articulationMap.set", renamed);
		CHECK(onTrack(other) == Found{"Pizz", {"Stacc"}});
		f.call("history.undo");
		CHECK(onTrack(other) == Found{"Pizzicato", {"Staccato"}});
		f.call("articulationMap.set", removed);
		CHECK(onTrack(other) == Found{"", Json::array()});
	}
	SECTION("the track's other version")
	{
		// The second version, a copy of the first, is active; the first one keeps the part.
		f.call("trackVersion.duplicate", {{"tracks", {f.track}}});
		const auto second = f.trackJson().at("activeVersion");
		f.call("articulationMap.set", renamed);
		f.call("trackVersion.activate", {{"tracks", {f.track}}, {"version", 1}});
		CHECK(onTrack(f.track) == Found{"Pizz", {"Stacc"}});
		f.call("articulationMap.set", removed);
		f.call("trackVersion.activate", {{"tracks", {f.track}}, {"version", second}});
		CHECK(onTrack(f.track) == Found{"", Json::array()});
	}
}

TEST_CASE("a key switch plays before the note it comes with, whatever its pitch", "[unit]")
{
	Fixture f;
	f.strings();
	// At the project's start the key switch C#0 (25) can't come a sample before the note, which is lower.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 20}, {"velocity", 0.5}}}}});
	const engine::RenderChannel channel = f.rendered();
	REQUIRE(channel.notes.size() == 2);
	CHECK(channel.notes[0].pitch == 25);
	CHECK(channel.notes[0].keySwitch);
	CHECK(channel.notes[1].pitch == 20);
	CHECK(channel.notes[0].start == channel.notes[1].start);
}

TEST_CASE("notes that don't play send no output events", "[unit]")
{
	Fixture f;
	f.strings();
	// A Staccato note that never plays, then an Arco one.
	Json silent = {{"position", 0}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5}, {"articulations", {"Staccato"}}};
	SECTION("its probability")
	{
		silent["probability"] = 0.0;
	}
	SECTION("a muted drum sound")
	{
		const auto drums = f.call("drumMap.add", {{"name", "Kit"}}).at("map").at("id");
		f.call("drumMap.set", {{"map", drums}, {"sounds", {{{"pitch", 61}, {"mute", true}}}}});
		f.call("track.set", {{"track", f.track}, {"drumMap", drums}});
	}
	bool solo = false;
	SECTION("a drum sound that Solo Instrument silences")
	{
		const auto drums = f.call("drumMap.add", {{"name", "Kit"}}).at("map").at("id");
		f.call("track.set", {{"track", f.track}, {"drumMap", drums}});
		solo = true;
	}
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes", {silent, {{"position", g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	if (solo) // the drum editor soloing the second note's sound
	{
		f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}, {"content", "drum"}});
		f.call("editor.set",
			{{"editor", "window"}, {"soloInstrument", true},
				{"selection", {{{"part", f.part}, {"note", added.at("notes").at(1).at("id")}}}}});
	}
	const engine::RenderChannel channel = f.rendered();
	CHECK(channel.controllers.empty()); // neither Staccato's controller 32 nor its off event
	REQUIRE(channel.notes.size() == 2);
	CHECK(notePlaying(channel, 24).end == notePlaying(channel, 60).start); // C0, Arco's key switch, before it
}

TEST_CASE(
	"a track sends a slot's output events where it differs from the last slot the track sent, across parts", "[unit]")
{
	Fixture f;
	f.strings();
	// Bar 1 plays Staccato, bars 2 and 3 Arco, each in a part of its own.
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	for (const int64_t bar : {1, 2})
	{
		const Json part = f.call("midiPart.add", {{"track", f.track}, {"position", bar * g_bar}, {"length", g_bar}})
							  .at("part")
							  .at("id");
		f.call("note.add",
			{{"part", part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	}
	// At 120 BPM and 48 kHz a bar is 96000 samples. Staccato's off event and C0 where bar 2 starts, not again in
	// bar 3.
	const engine::RenderChannel channel = f.rendered();
	REQUIRE(channel.controllers.size() == 2);
	CHECK(channel.controllers[0].position == 0);
	CHECK(channel.controllers[0].value == engine::midi::controllerFromMidi1(64));
	CHECK(channel.controllers[1].position == 96000);
	CHECK(channel.controllers[1].number == 32);
	CHECK(channel.controllers[1].value == 0);
	std::vector<int64_t> keySwitches;
	for (const engine::RenderNote& note : channel.notes)
		if (note.keySwitch)
			keySwitches.push_back(note.start);
	CHECK(keySwitches == std::vector<int64_t>{96000 - 1});
}

TEST_CASE("key switches at one sample go out in the order the track sends them", "[unit]")
{
	Fixture f;
	f.strings();
	// Two parts over each other with a note each where bar 2 starts: the first part's plays Pizzicato, C#0 (25), the
	// second's Arco, C0 (24), sent after it (#1521). The instrument ends in Arco, so the second part's next Arco note
	// sends nothing.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("midiPart.set", {{"part", f.part}, {"length", 2 * g_bar}});
	const Json other =
		f.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", 2 * g_bar}}).at("part").at("id");
	const auto note = [&f](const Json& part, int64_t position, int pitch)
	{
		f.call("note.add",
			{{"part", part},
				{"notes", {{{"position", position}, {"length", 60}, {"pitch", pitch}, {"velocity", 0.5}}}}});
	};
	note(f.part, g_bar, 62);
	note(other, g_bar, 60);
	note(other, g_bar + g_quarter, 64);
	std::vector<std::pair<int64_t, int>> keySwitches;
	for (const engine::RenderNote& played : f.rendered().notes)
		if (played.keySwitch)
			keySwitches.emplace_back(played.start, played.pitch);
	CHECK(keySwitches == std::vector<std::pair<int64_t, int>>{{96000 - 1, 25}, {96000 - 1, 24}});
}

TEST_CASE("sends before the modifiers get the sound slots' key switches", "[unit]")
{
	Fixture f;
	f.strings();
	f.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	f.call("channel.set",
		{{"channel", f.trackJson().at("channel")}, {"modifiers", {{"transpose", 12}}},
			{"midiSends", {{"pre", true}, {"slots", {{{"effect", "transformer"}}}}}}});
	// Arco's C0 (24) a sample before the note, which the sends get without the transpose.
	const engine::RenderChannel channel = f.rendered();
	CHECK(notePlaying(channel, 72).start == 24000);
	REQUIRE(channel.preNotes.size() == 2);
	CHECK(channel.preNotes[0].pitch == 24);
	CHECK(channel.preNotes[0].keySwitch);
	CHECK(channel.preNotes[0].start == 24000 - 1);
	CHECK(channel.preNotes[1].pitch == 60);
	CHECK_FALSE(channel.preNotes[1].keySwitch);

	// And the slots' controllers: a Staccato note's controller 32 at 64.
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 2 * g_quarter}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	const engine::RenderChannel staccato = f.rendered();
	CHECK(std::any_of(staccato.preControllers.begin(), staccato.preControllers.end(),
		[](const engine::RenderController& controller)
		{
			return controller.type == engine::ControllerType::Control && controller.number == 32 &&
				controller.value == engine::midi::controllerFromMidi1(64);
		}));
}

TEST_CASE("Merge MIDI in Loop takes the directions in effect where the range starts", "[unit]")
{
	Fixture f;
	f.strings();
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Arco"}},
					{{"position", 10}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", 2 * g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	// At 120 BPM and 48 kHz: from an eighth to the bar's end.
	const Json changes = f.call("midi.merge", {{"start", 12000}, {"end", 96000}});
	Json merged;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	REQUIRE(merged.at("controllers").size() == 1); // Pizzicato, the last of its group before the range
	CHECK(merged.at("controllers").at(0).at("articulation") == "Pizzicato");
	CHECK(merged.at("controllers").at(0).at("position") == 0);
	CHECK(merged.at("notes").size() == 1);
}

TEST_CASE("Merge MIDI in Loop takes no directions from parts that end before the range", "[unit]")
{
	Fixture f;
	f.strings();
	// Part A, bar 1, with Pizzicato; part B, bar 3, with a note and no directions: B plays Arco.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const Json b =
		f.call("midiPart.add", {{"track", f.track}, {"position", 2 * g_bar}, {"length", g_bar}}).at("part").at("id");
	f.call("note.add", {{"part", b}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	// At 120 BPM and 48 kHz a bar is 96000 samples: bar 3.
	const Json changes = f.call("midi.merge", {{"start", 192000}, {"end", 288000}});
	Json merged;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	CHECK(merged.at("controllers").empty());
	CHECK(merged.at("notes").size() == 1);
}

TEST_CASE("Merge MIDI in Loop starts each part with the default slot, on a new track with the map", "[unit]")
{
	Fixture f;
	const auto map = f.strings();
	// Part A, bar 1, plays Pizzicato; part B, bar 2, has no directions: it plays Arco.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const Json b =
		f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}}).at("part").at("id");
	for (const Json& part : {Json(f.part), b})
		f.call("note.add",
			{{"part", part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	// At 120 BPM and 48 kHz a bar is 96000 samples: bars 1 and 2, onto a new track.
	const Json changes = f.call("midi.merge", {{"start", 0}, {"end", 192000}});
	const Json project = f.call("project.get");
	Json merged;
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	REQUIRE(merged.at("track") == changes.at("tracks").at(0));
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == merged.at("track"))
			CHECK(track.at("articulationMap") == map);
	// Pizzicato for A's note, a reset of its group where B starts.
	std::vector<std::tuple<int64_t, std::string, bool>> directions;
	for (const Json& controller : merged.at("controllers"))
		directions.emplace_back(controller.at("position").get<int64_t>(),
			controller.at("articulation").get<std::string>(), controller.at("reset").get<bool>());
	std::sort(directions.begin(), directions.end());
	CHECK(directions ==
		std::vector<std::tuple<int64_t, std::string, bool>>{{0, "Pizzicato", false}, {g_bar, "Arco", true}});
}

TEST_CASE("Merge MIDI in Loop adds resets only where a direction of their group is in effect", "[unit]")
{
	Fixture f;
	f.strings();
	// Part B, bar 2, starts where no direction of Technique is in effect in the merged part: A has none, or a
	// reset of its own before B.
	SECTION("a part with attributes only")
	{
		f.call("note.add",
			{{"part", f.part},
				{"notes",
					{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
						{"articulations", {"Staccato"}}}}}});
	}
	SECTION("a part that resets its direction")
	{
		f.call("controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
						{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Arco"},
							{"reset", true}}}}});
	}
	const Json b =
		f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}}).at("part").at("id");
	f.call("note.add", {{"part", b}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	// At 120 BPM and 48 kHz a bar is 96000 samples: bars 1 and 2.
	const Json changes = f.call("midi.merge", {{"start", 0}, {"end", 192000}});
	Json merged;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	REQUIRE(merged.is_object());
	for (const Json& controller : merged.at("controllers"))
		CHECK(controller.at("position").get<int64_t>() < g_bar); // A's own, no reset where B starts
}

TEST_CASE(
	"Merge MIDI in Loop gives every new part the directions, and the track's key switches stay as they were", "[unit]")
{
	Fixture f;
	const auto map = f.strings();
	// Part A, bar 1, plays Arco; part B, bar 2, plays Pizzicato with a velocity of 20, which merge keeps on a new part
	// of its own, as the destination compresses the velocity before playback adds the part's (#1240); part C, bar 3,
	// plays Arco again, in the new part with A's notes, after B's part of its own sent C#0 (#1491).
	f.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const Json b =
		f.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}}).at("part").at("id");
	f.call("midiPart.set", {{"part", b}, {"velocity", 20}});
	f.call("controller.add",
		{{"part", b}, {"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.call("note.add", {{"part", b}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 62}, {"velocity", 0.5}}}}});
	const Json c =
		f.call("midiPart.add", {{"track", f.track}, {"position", 2 * g_bar}, {"length", g_bar}}).at("part").at("id");
	f.call("note.add", {{"part", c}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 64}, {"velocity", 0.5}}}}});
	// The key switches a track plays: start, pitch and channel.
	const auto keySwitches = [&](uint64_t track)
	{
		std::vector<std::tuple<int64_t, int, int>> played;
		for (const engine::RenderChannel& channel : f.engine.renderSnapshots().acquire().channels)
			if (channel.track == track)
				for (const engine::RenderNote& note : channel.notes)
					if (note.keySwitch)
						played.emplace_back(note.start, note.pitch, note.channel);
		std::sort(played.begin(), played.end());
		return played;
	};
	const auto before = keySwitches(f.track);
	REQUIRE(before.size() == 3); // C0 for Arco, C#0 for Pizzicato, C0 for Arco
	const Json destination = f.call("track.add", {{"type", "instrument"}});
	const auto other = destination.at("track").at("id").get<uint64_t>();
	f.call("track.set", {{"track", other}, {"articulationMap", map}});
	f.call("channel.set",
		{{"channel", destination.at("channel").at("id")}, {"modifiers", {{"velocityCompression", {1, 2}}}}});
	// At 120 BPM and 48 kHz a bar is 96000 samples: bars 1 to 3.
	const Json changes =
		f.call("midi.merge", {{"start", 0}, {"end", 288000}, {"tracks", {f.track}}, {"destination", other}});
	REQUIRE(changes.at("parts").size() == 2);
	CHECK(keySwitches(other) == before);
}

TEST_CASE("Merge MIDI in Loop shares one lane between the tracks' directions", "[unit]")
{
	using Directions = std::vector<std::tuple<int64_t, std::string, bool>>;
	Fixture f;
	const auto map = f.strings();
	// Track A's part, bar 1, plays Pizzicato; track B, with the same map, has a part from beat 3.
	Directions expected;
	SECTION("A's direction in effect where B's part starts: a reset there ends it")
	{
		f.call("controller.add",
			{{"part", f.part},
				{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
		expected = {{0, "Pizzicato", false}, {2 * g_quarter, "Arco", true}};
	}
	SECTION("A's direction reset before B's part starts: no reset there")
	{
		f.call("controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
						{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Arco"},
							{"reset", true}}}}});
		expected = {{0, "Pizzicato", false}, {g_quarter, "Arco", true}};
	}
	const auto other = f.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	f.call("track.set", {{"track", other}, {"articulationMap", map}});
	const Json b =
		f.call("midiPart.add", {{"track", other}, {"position", 2 * g_quarter}, {"length", g_bar}}).at("part").at("id");
	f.call("note.add", {{"part", b}, {"notes", {{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}}}}});
	// At 120 BPM and 48 kHz a bar is 96000 samples: bars 1 and 2 of both tracks, onto a new track.
	const Json changes = f.call("midi.merge", {{"start", 0}, {"end", 192000}, {"tracks", {f.track, other}}});
	Json merged;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	REQUIRE(merged.is_object());
	Directions directions;
	for (const Json& controller : merged.at("controllers"))
		directions.emplace_back(controller.at("position").get<int64_t>(),
			controller.at("articulation").get<std::string>(), controller.at("reset").get<bool>());
	std::sort(directions.begin(), directions.end());
	CHECK(directions == expected);
}

TEST_CASE("track presets and track import bring a track's articulation map along", "[integration]")
{
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path() / "settings");
	engine::Client client(engine);
	const auto call = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const auto track = call("track.add", {{"type", "midi"}, {"name", "Strings"}}).at("track").at("id");
	const auto map = call("articulationMap.add", stringsSettings()).at("map");
	call("track.set", {{"track", track}, {"articulationMap", map.at("id")}});
	call("track.savePreset", {{"tracks", {track}}, {"name", "Strings"}});
	const std::string archive = (dir.path() / "Strings.dawproject").u8string();
	call("track.export", {{"tracks", {track}}, {"path", archive}});
	// The map that the track has, but for its id.
	const auto mapOf = [&call](size_t index)
	{
		const Json project = call("project.get");
		const auto id = project.at("tracks").at(index).at("articulationMap");
		for (Json each : project.at("articulationMaps"))
			if (each.at("id") == id)
			{
				each.erase("id");
				return each;
			}
		return Json();
	};
	Json expected = map;
	expected.erase("id");

	SECTION("presets")
	{
		call("project.new");
		call("track.addFromPreset", {{"name", "Strings"}});
		CHECK(mapOf(0) == expected);
		// A second track from the preset uses the same map.
		call("track.addFromPreset", {{"name", "Strings"}});
		CHECK(call("project.get").at("articulationMaps").size() == 1);
		CHECK(mapOf(1) == expected);
	}
	SECTION("track import")
	{
		call("project.new");
		call("track.import", {{"path", archive}});
		CHECK(mapOf(0) == expected);
		call("track.import", {{"path", archive}});
		CHECK(call("project.get").at("articulationMaps").size() == 1);
		CHECK(mapOf(1) == expected);
	}
}

TEST_CASE("remote triggers played into a track select sound slots", "[integration]")
{
	// An instrument track that monitors, playing the note probe with the map Strings, on the dummy device.
	engine::Engine engine(audio::makeBackends(), {}, std::vector<std::unique_ptr<midi::Backend>>());
	engine::Client client(engine);
	const auto call = [&client](const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json added = call("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id");
	const auto channel = added.at("channel").at("id");
	call("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"monitor", true}});
	const auto map = call("articulationMap.add", stringsSettings()).at("map").at("id");
	call("track.set", {{"track", track}, {"articulationMap", map}});
	call("audio.render", {{"frames", 64}}); // the new graph
	call("midi.capture", {{"start", true}});
	// Plays MIDI messages into the track: what the instrument gets, each message's first two bytes, and a control
	// change's value.
	const auto play = [&](const std::vector<std::vector<int>>& messages)
	{
		Json injected = Json::array();
		for (const std::vector<int>& bytes : messages)
			injected.push_back({{"position", 0}, {"bytes", bytes}});
		call("midi.inject", {{"channel", channel}, {"messages", injected}});
		call("audio.render", {{"frames", 64}});
		std::vector<std::vector<int>> played;
		const Json capture = call("midi.capture");
		for (const Json& captured : capture.at("captured"))
		{
			const Json& bytes = captured.at("bytes");
			std::vector<int> message = {bytes.at(0).get<int>(), bytes.at(1).get<int>()};
			if ((message[0] & 0xF0) == 0xB0)
				message.push_back(bytes.at(2).get<int>());
			played.push_back(message);
		}
		return played;
	};
	using Played = std::vector<std::vector<int>>;

	SECTION("key switches")
	{
		// C#1 selects Pizzicato: its key switch C#0, then the notes on channel 3; the trigger doesn't play.
		CHECK(play({{0x90, 37, 100}, {0x80, 37, 0}, {0x90, 60, 100}, {0x80, 60, 0}}) ==
			Played{{0x92, 25}, {0x82, 25}, {0x92, 60}, {0x82, 60}});
		// D1 selects Staccato: controller 32 at 64, the notes on their own channel again. The same key again
		// sends nothing.
		CHECK(play({{0x90, 38, 100}, {0x80, 38, 0}, {0x90, 38, 100}, {0x80, 38, 0}, {0x91, 61, 100}, {0x81, 61, 0}}) ==
			Played{{0xB0, 32, 64}, {0x91, 61}, {0x81, 61}});
		// Without latch the default slot, Arco, comes back where the key is released: Staccato's off event, then
		// Arco's key switch C0.
		call("articulationMap.set", {{"map", map}, {"latch", false}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 37, 100}, {0x90, 62, 100}, {0x80, 62, 0}, {0x80, 37, 0}, {0x90, 63, 100}, {0x80, 63, 0}}) ==
			Played{{0xB0, 32, 0}, {0x92, 25}, {0x82, 25}, {0x92, 62}, {0x82, 62}, {0x90, 24}, {0x80, 24}, {0x90, 63},
				{0x80, 63}});
	}
	SECTION("program changes")
	{
		call("articulationMap.set",
			{{"map", map}, {"remoteTrigger", "programChange"},
				{"slots",
					{{{"name", "Arco"}, {"trigger", 0}},
						{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 1}, {"transpose", 12},
							{"outputs", {{{"status", "program"}, {"data1", 40}}}}}}}});
		call("audio.render", {{"frames", 64}});
		// Program 2 selects Pizzicato, which sends program 41 and plays the notes an octave up; program 10 is no
		// trigger and plays; key switches are notes again.
		CHECK(play({{0xC0, 1}, {0x90, 37, 100}, {0x80, 37, 0}, {0xC0, 9}}) ==
			Played{{0xC0, 40}, {0x90, 49}, {0x80, 49}, {0xC0, 9}});
	}
	SECTION("another map or other slots start from the default slot")
	{
		// Pizzicato selected, then another map with the same slots: the notes play the default slot, Arco, on their
		// own channel, until C#1 selects Pizzicato of the new map, with its key switch.
		CHECK(play({{0x90, 37, 100}, {0x80, 37, 0}}) == Played{{0x92, 25}, {0x82, 25}});
		const auto copy = call("articulationMap.add", {{"copy", map}}).at("map").at("id");
		call("track.set", {{"track", track}, {"articulationMap", copy}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 60, 100}, {0x80, 60, 0}, {0x90, 37, 100}, {0x80, 37, 0}}) ==
			Played{{0x90, 60}, {0x80, 60}, {0x92, 25}, {0x82, 25}});
		// Other slots in the map: the default slot again.
		Json slots = stringsSettings().at("slots");
		slots[1]["transpose"] = 12;
		call("articulationMap.set", {{"map", copy}, {"slots", slots}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 60, 100}, {0x80, 60, 0}}) == Played{{0x90, 60}, {0x80, 60}});
	}
	SECTION("renaming or recoloring a slot keeps the one selected")
	{
		// Pizzicato selected, then the setup renames and recolors it: the notes still play on its channel 3.
		CHECK(play({{0x90, 37, 100}, {0x80, 37, 0}}) == Played{{0x92, 25}, {0x82, 25}});
		Json slots = stringsSettings().at("slots");
		slots[1]["name"] = "Pizz.";
		slots[1]["color"] = "#ff0000";
		slots[1]["length"] = 80;                   // the notes played in don't end yet
		slots[2]["articulations"] = Json::array(); // what notes select it with doesn't play from the input either
		call("articulationMap.set", {{"map", map}, {"slots", slots}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 60, 100}, {0x80, 60, 0}}) == Played{{0x92, 60}, {0x82, 60}});
	}
	SECTION("a trigger key's note-off ends the note its note-on played")
	{
		// C#1 pressed without a map plays; with the map assigned while it is held, its release still ends it.
		call("track.set", {{"track", track}, {"articulationMap", 0}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 37, 100}}) == Played{{0x90, 37}});
		call("track.set", {{"track", track}, {"articulationMap", map}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x80, 37, 0}}) == Played{{0x80, 37}});
	}
	SECTION("add-on slots")
	{
		// E1 turns the add-on Mute on, and without latch off where it is released; the selected slot stays.
		Json slots = stringsSettings().at("slots");
		slots.push_back({{"name", "Mute"}, {"addOn", true}, {"articulations", {"Staccato"}}, {"trigger", 40},
			{"outputs",
				{{{"status", "controller"}, {"data1", 33}, {"data2", 127}},
					{{"status", "controller"}, {"data1", 33}, {"data2", 0}, {"off", true}}}}});
		call("articulationMap.set", {{"map", map}, {"slots", slots}, {"latch", false}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 40, 100}, {0x90, 60, 100}, {0x80, 60, 0}, {0x80, 40, 0}}) ==
			Played{{0xB0, 33, 127}, {0x90, 60}, {0x80, 60}, {0xB0, 33, 0}});
		// Pressed again on another channel while it is on: off on the channel it went to, on on the new one, where
		// its release ends it (#1718).
		CHECK(play({{0x90, 40, 100}, {0x91, 40, 100}, {0x81, 40, 0}}) ==
			Played{{0xB0, 33, 127}, {0xB0, 33, 0}, {0xB1, 33, 127}, {0xB1, 33, 0}});
	}
	SECTION("an add-on pressed again after a setup edit put another one on into its group")
	{
		// F1 turns Damp on, of a group of its own, then E1 Mute. The setup moves Damp's attribute into Mute's group
		// Length; both stay on. E1 again, on channel 2: Damp ends, Mute goes off on channel 1 and on on channel 2,
		// where its release ends it (#1744).
		Json settings = stringsSettings();
		settings["map"] = map;
		settings["latch"] = false;
		settings["groups"].push_back("Damping");
		settings["articulations"].push_back({{"name", "Damped"}, {"type", "attribute"}, {"group", 2}});
		settings["slots"].push_back(
			{{"name", "Mute"}, {"addOn", true}, {"articulations", {"Staccato"}}, {"trigger", 40},
				{"outputs",
					{{{"status", "controller"}, {"data1", 33}, {"data2", 127}},
						{{"status", "controller"}, {"data1", 33}, {"data2", 0}, {"off", true}}}}});
		settings["slots"].push_back({{"name", "Damp"}, {"addOn", true}, {"articulations", {"Damped"}}, {"trigger", 41},
			{"outputs",
				{{{"status", "controller"}, {"data1", 34}, {"data2", 127}},
					{{"status", "controller"}, {"data1", 34}, {"data2", 0}, {"off", true}}}}});
		call("articulationMap.set", settings);
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 41, 100}, {0x90, 40, 100}}) == Played{{0xB0, 34, 127}, {0xB0, 33, 127}});
		settings["articulations"][3]["group"] = 1;
		call("articulationMap.set", settings);
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x91, 40, 100}, {0x81, 40, 0}}) ==
			Played{{0xB0, 34, 0}, {0xB0, 33, 0}, {0xB1, 33, 127}, {0xB1, 33, 0}});
	}
	SECTION("add-on slots follow the notes to the channel of another slot, also the default slot coming back")
	{
		// Arco, the default slot, plays Senza sordino of the add-on Sordino's group Mute. Pizzicato held, Sordino
		// pressed meanwhile on Pizzicato's channel 3, Pizzicato released: Arco is back, Sordino stays on, as in a
		// recording, and goes with the notes to channel 1 (#1718).
		Json settings = stringsSettings();
		settings["map"] = map;
		settings["latch"] = false;
		settings["groups"].push_back("Mute");
		settings["articulations"].push_back({{"name", "Con sordino"}, {"type", "direction"}, {"group", 2}});
		settings["articulations"].push_back({{"name", "Senza sordino"}, {"type", "direction"}, {"group", 2}});
		settings["slots"][0]["articulations"] = {"Senza sordino"};
		settings["slots"].push_back(
			{{"name", "Sordino"}, {"addOn", true}, {"articulations", {"Con sordino"}}, {"trigger", 40},
				{"outputs",
					{{{"status", "controller"}, {"data1", 33}, {"data2", 127}},
						{{"status", "controller"}, {"data1", 33}, {"data2", 0}, {"off", true}}}}});
		call("articulationMap.set", settings);
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 37, 100}, {0x90, 40, 100}, {0x80, 37, 0}, {0x90, 60, 100}, {0x80, 60, 0}, {0x80, 40, 0}}) ==
			Played{{0x92, 25}, {0x82, 25}, {0xB2, 33, 127}, {0x90, 24}, {0x80, 24}, {0xB2, 33, 0}, {0xB0, 33, 127},
				{0x90, 60}, {0x80, 60}, {0xB0, 33, 0}});
	}
	SECTION("add-on slots with latch")
	{
		// E1 and F1 turn the add-ons Mute and Damp on, both of the group Length: with latch, one ends where the other
		// comes, on the channel it went to (#1667). They go on the channel of the selected slot, Pizzicato's, not on
		// one of their own, as the notes' add-ons do in playback.
		Json slots = stringsSettings().at("slots");
		slots.push_back(
			{{"name", "Mute"}, {"addOn", true}, {"articulations", {"Staccato"}}, {"trigger", 40}, {"channel", 5},
				{"outputs",
					{{{"status", "controller"}, {"data1", 33}, {"data2", 127}},
						{{"status", "controller"}, {"data1", 33}, {"data2", 0}, {"off", true}}}}});
		slots.push_back({{"name", "Damp"}, {"addOn", true}, {"articulations", {"Staccato"}}, {"trigger", 41},
			{"outputs",
				{{{"status", "controller"}, {"data1", 34}, {"data2", 127}},
					{{"status", "controller"}, {"data1", 34}, {"data2", 0}, {"off", true}}}}});
		call("articulationMap.set", {{"map", map}, {"slots", slots}});
		call("audio.render", {{"frames", 64}});
		CHECK(play({{0x90, 37, 100}, {0x80, 37, 0}, {0x90, 40, 100}, {0x80, 40, 0}}) ==
			Played{{0x92, 25}, {0x82, 25}, {0xB2, 33, 127}});
		CHECK(play({{0x90, 41, 100}, {0x80, 41, 0}}) == Played{{0xB2, 33, 0}, {0xB2, 34, 127}});
		// Staccato, a slot of their group, ends Damp too.
		CHECK(play({{0x90, 38, 100}, {0x80, 38, 0}}) == Played{{0xB2, 34, 0}, {0xB0, 32, 64}});
	}
}

TEST_CASE("add-on slots add their output events to the slot of the other groups", "[unit]")
{
	Fixture f;
	// Arco and Pizzicato switch with key switches; Legato is an add-on of a group of its own (pp. 1272, 1281):
	// controller 68 at 127 turns it on, at 0 off, whichever slot plays.
	Json settings = {{"name", "Add-on"}, {"groups", {"Technique", "Legato"}},
		{"articulations",
			{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
				{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
				{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}}},
		{"slots",
			{{{"name", "Arco"}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}},
					{"outputs", {{{"status", "note"}, {"data1", 25}}}}},
				{{"name", "Legato"}, {"articulations", {"Legato"}}, {"addOn", true},
					{"outputs",
						{{{"status", "controller"}, {"data1", 68}, {"data2", 127}},
							{{"status", "controller"}, {"data1", 68}, {"data2", 0}, {"off", true}}}}}}}};
	const Json map = f.call("articulationMap.add", settings).at("map");
	CHECK(map.at("slots").at(2).at("addOn") == true);
	CHECK(map.at("slots").at(0).at("addOn") == false);
	f.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 2 * g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto note = [](int64_t position, int pitch, Json articulations)
	{
		return Json{{"position", position}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 0.5},
			{"articulations", std::move(articulations)}};
	};
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{note(0, 60, Json::array()), note(g_quarter, 61, {"Legato"}), note(2 * g_quarter, 62, {"Legato"}),
					note(3 * g_quarter, 63, Json::array())}}});

	const engine::RenderChannel channel = f.rendered();
	// Arco's key switch once at the start, Pizzicato's with the third note; Legato on with the second note, off
	// with the fourth.
	CHECK(std::count_if(channel.notes.begin(), channel.notes.end(),
			  [](const engine::RenderNote& each) { return each.pitch == 24; }) == 1);
	CHECK(notePlaying(channel, 25).end == notePlaying(channel, 62).start);
	REQUIRE(channel.controllers.size() == 2);
	CHECK(channel.controllers[0].position == notePlaying(channel, 61).start);
	CHECK(channel.controllers[0].number == 68);
	CHECK(channel.controllers[0].value == engine::midi::controllerFromMidi1(127));
	CHECK(channel.controllers[1].position == notePlaying(channel, 63).start);
	CHECK(channel.controllers[1].value == 0);

	// The notes' sound slots are the other groups' slots.
	const Json slots = f.call("articulationMap.soundSlots", {{"part", f.part}}).at("notes");
	std::vector<std::string> names;
	for (const Json& each : slots)
		names.push_back(each.at("name").get<std::string>());
	CHECK(names == std::vector<std::string>{"Arco", "Arco", "Pizzicato", "Pizzicato"});

	// The default slot can't be an add-on.
	settings["slots"][0]["addOn"] = true;
	CHECK_THAT(f.fails("articulationMap.add", settings), ContainsSubstring("default"));
}

TEST_CASE("Attack Compensation, Separation and the pitch and velocity ranges modify the notes", "[unit]")
{
	Fixture f;
	Json settings = {{"name", "Modifiers"}, {"groups", {"Group 1"}},
		{"articulations", {{{"name", "Accent"}, {"type", "attribute"}, {"group", 0}}}},
		{"slots",
			{{{"name", "Normal"}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Accent"}, {"articulations", {"Accent"}},
					{"outputs",
						{{{"status", "note"}, {"data1", 25}},
							{{"status", "controller"}, {"data1", 1}, {"data2", 9}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 80}, {"velocity", 0.5},
					{"articulations", {"Accent"}}}}}});
	const engine::RenderChannel before = f.rendered();
	const engine::RenderNote plain = notePlaying(before, 80);
	CHECK(notePlaying(before, 25).start == plain.start - 1);

	// 10 ms earlier, its key switch 20 ms before it, and into the pitch range 50-70 and velocity range 100-120.
	settings["slots"][1].update({{"attack", 10}, {"separation", 20}, {"minPitch", 50}, {"maxPitch", 70},
		{"minVelocity", 100}, {"maxVelocity", 120}});
	f.call("articulationMap.set", {{"map", id}, {"slots", settings["slots"]}});
	const auto rate = f.call("project.get").at("sampleRate").get<double>();
	const auto ms = [rate](int64_t value)
	{ return static_cast<int64_t>(std::llround(static_cast<double>(value) * rate / 1000.0)); };
	const engine::RenderChannel channel = f.rendered();
	const engine::RenderNote& accent = notePlaying(channel, 70);
	CHECK(accent.start == plain.start - ms(10));
	CHECK(accent.end == plain.end - ms(10));
	CHECK(accent.velocity == engine::midi::velocityFromMidi1(100));
	const engine::RenderNote& keySwitch = notePlaying(channel, 25);
	CHECK(keySwitch.start == accent.start - ms(20));
	CHECK(keySwitch.end == keySwitch.start + 1);
	// The controller changes go with the key switches (#1667).
	REQUIRE(channel.controllers.size() == 1);
	CHECK(channel.controllers[0].position == keySwitch.start);
	const Json slot = f.maps().at(0).at("slots").at(1);
	CHECK(slot.at("attack") == 10);
	CHECK(slot.at("separation") == 20);
	CHECK(slot.at("minPitch") == 50);
	CHECK(slot.at("maxVelocity") == 120);

	settings["slots"][1]["minPitch"] = 80;
	CHECK_THAT(
		f.fails("articulationMap.set", {{"map", id}, {"slots", settings["slots"]}}), ContainsSubstring("maxPitch"));
}

TEST_CASE("Sound slots change in the order the notes play, earlier by their Attack Compensation", "[unit]")
{
	Fixture f;
	Json settings = {{"name", "Compensated"}, {"groups", {"Group 1"}},
		{"articulations", {{{"name", "Accent"}, {"type", "attribute"}, {"group", 0}}}},
		{"slots",
			{{{"name", "Normal"}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Accent"}, {"articulations", {"Accent"}}, {"attack", 150},
					{"outputs", {{{"status", "note"}, {"data1", 25}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	// A note of the uncompensated slot just before the first of two notes of the compensated one, which plays
	// before it.
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", (2 * g_quarter) - (g_quarter / 10)}, {"length", g_quarter / 20}, {"pitch", 60},
					 {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", g_quarter}, {"pitch", 61}, {"velocity", 0.5},
						{"articulations", {"Accent"}}},
					{{"position", 3 * g_quarter}, {"length", g_quarter}, {"pitch", 62}, {"velocity", 0.5},
						{"articulations", {"Accent"}}}}}});
	const engine::RenderChannel channel = f.rendered();
	REQUIRE(notePlaying(channel, 61).start < notePlaying(channel, 60).start);
	std::vector<std::pair<int64_t, int>> switches;
	for (const engine::RenderNote& note : channel.notes)
		if (note.pitch == 24 || note.pitch == 25)
			switches.emplace_back(note.start, note.pitch);
	std::sort(switches.begin(), switches.end());
	REQUIRE(switches.size() == 3);
	CHECK(switches[0].second == 25);
	CHECK(switches[1].second == 24);
	CHECK(switches[1].first < notePlaying(channel, 60).start);
	// The compensated slot's key switch goes again before the third note.
	CHECK(switches[2].second == 25);
	CHECK(switches[2].first < notePlaying(channel, 62).start);
}

TEST_CASE("Separation sends a slot's output events early, but after the start of the note before", "[unit]")
{
	Fixture f;
	// Accent switches with a key switch, a controller and a program change, a second before its notes (p. 1271).
	const Json settings = {{"name", "Separated"}, {"groups", {"Group 1"}},
		{"articulations", {{{"name", "Accent"}, {"type", "attribute"}, {"group", 0}}}},
		{"slots",
			{{{"name", "Normal"}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Accent"}, {"articulations", {"Accent"}}, {"separation", 1000},
					{"outputs",
						{{{"status", "note"}, {"data1", 25}}, {{"status", "controller"}, {"data1", 1}, {"data2", 9}},
							{{"status", "program"}, {"data1", 3}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	// A note of the default slot an eighth before the accented one: less than the second.
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", g_quarter}, {"length", g_quarter / 4}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter + (g_quarter / 2)}, {"length", g_quarter}, {"pitch", 61}, {"velocity", 0.5},
						{"articulations", {"Accent"}}}}}});
	const engine::RenderChannel channel = f.rendered();
	const engine::RenderNote& before = notePlaying(channel, 60);
	const engine::RenderNote& keySwitch = notePlaying(channel, 25);
	// Not before the note before, which would play the accented slot instead.
	CHECK(keySwitch.start > before.start);
	CHECK(keySwitch.start < notePlaying(channel, 61).start);
	REQUIRE(channel.controllers.size() == 2);
	for (const engine::RenderController& controller : channel.controllers)
		CHECK(controller.position == keySwitch.start);
}

TEST_CASE("add-on slots go out on the channel of the notes and follow it to another one", "[unit]")
{
	Fixture f;
	// Pizzicato plays on channel 3; the add-on Legato turns on with controller 68 at 127 and off with it at 0.
	const Json settings = {{"name", "Add-on"}, {"groups", {"Technique", "Legato"}},
		{"articulations",
			{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
				{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
				{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}}},
		{"slots",
			{{{"name", "Arco"}}, {{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"channel", 2}},
				{{"name", "Legato"}, {"articulations", {"Legato"}}, {"addOn", true},
					{"outputs",
						{{{"status", "controller"}, {"data1", 68}, {"data2", 127}},
							{{"status", "controller"}, {"data1", 68}, {"data2", 0}, {"off", true}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto note = [](int64_t position, int pitch, Json articulations)
	{
		return Json{{"position", position}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 0.5},
			{"articulations", std::move(articulations)}};
	};
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{note(0, 60, {"Legato"}), note(g_quarter, 61, {"Legato"}), note(2 * g_quarter, 62, Json::array())}}});
	const engine::RenderChannel channel = f.rendered();
	const engine::RenderNote& first = notePlaying(channel, 60);
	const engine::RenderNote& second = notePlaying(channel, 61);
	REQUIRE(second.channel == 2);
	// Legato on with the first note on its channel; where the notes go to channel 3 it goes off there and on again on
	// channel 3, where it goes off with the third note.
	std::vector<std::tuple<int64_t, int, uint32_t>> found;
	found.reserve(channel.controllers.size());
	for (const engine::RenderController& controller : channel.controllers)
		found.emplace_back(controller.position, controller.channel, controller.value);
	std::sort(found.begin(), found.end());
	const uint32_t on = engine::midi::controllerFromMidi1(127);
	CHECK(found ==
		std::vector<std::tuple<int64_t, int, uint32_t>>{{first.start, first.channel, on},
			{second.start, first.channel, 0}, {second.start, 2, on}, {notePlaying(channel, 62).start, 2, 0}});
}

TEST_CASE("sound slots follow the notes to their own channels, as add-on slots do", "[unit]")
{
	Fixture f;
	// An instrument track has no MIDI channel: the notes keep their own. Arco, the default slot, switches with the
	// key C0; the add-on Legato turns on with controller 68 at 127 and off with it at 0 (#1718). Each channel keeps
	// what it was sent, so that notes on several channels sound together with their slots (#1744).
	const Json settings = {{"name", "Add-on"}, {"groups", {"Legato"}},
		{"articulations", {{{"name", "Legato"}, {"type", "attribute"}, {"group", 0}}}},
		{"slots",
			{{{"name", "Arco"}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Legato"}, {"articulations", {"Legato"}}, {"addOn", true},
					{"outputs",
						{{{"status", "controller"}, {"data1", 68}, {"data2", 127}},
							{{"status", "controller"}, {"data1", 68}, {"data2", 0}, {"off", true}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	const auto note = [](int64_t position, int pitch, int channel, Json articulations)
	{
		return Json{{"position", position}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 0.5},
			{"channel", channel}, {"articulations", std::move(articulations)}};
	};
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{note(0, 60, 0, {"Legato"}), note(g_quarter, 61, 1, {"Legato"}),
					note(2 * g_quarter, 62, 1, Json::array())}}});
	const engine::RenderChannel channel = f.rendered();
	const engine::RenderNote& first = notePlaying(channel, 60);
	const engine::RenderNote& second = notePlaying(channel, 61);
	REQUIRE(second.channel == 1);
	// Arco's key switch before the first note on its channel, and again before the second on channel 2.
	std::vector<std::pair<int64_t, int>> switches;
	for (const engine::RenderNote& each : channel.notes)
		if (each.pitch == 24)
			switches.emplace_back(each.start, each.channel);
	std::sort(switches.begin(), switches.end());
	REQUIRE(switches.size() == 2);
	CHECK(switches[0].first <= first.start); // at the project's start a key switch can't come earlier
	CHECK(switches[0].second == 0);
	CHECK(switches[1].first < second.start);
	CHECK(switches[1].first > first.start);
	CHECK(switches[1].second == 1);
	// Legato goes the same way: on on channel 2 with the second note, and off there with the third; channel 1 keeps
	// it, as no note there plays without it.
	std::vector<std::tuple<int64_t, int, uint32_t>> found;
	found.reserve(channel.controllers.size());
	for (const engine::RenderController& controller : channel.controllers)
		found.emplace_back(controller.position, controller.channel, controller.value);
	std::sort(found.begin(), found.end());
	const uint32_t on = engine::midi::controllerFromMidi1(127);
	CHECK(found ==
		std::vector<std::tuple<int64_t, int, uint32_t>>{
			{first.start, 0, on}, {second.start, 1, on}, {notePlaying(channel, 62).start, 1, 0}});

	// A chord on channels 1 and 2, as from MPE input: each channel gets the slot and Legato, and neither goes off
	// where the other's note starts.
	f.call("note.add", {{"part", f.part}, {"notes", {note(0, 63, 1, {"Legato"})}}});
	const engine::RenderChannel chord = f.rendered();
	switches.clear();
	found.clear();
	for (const engine::RenderNote& each : chord.notes)
		if (each.pitch == 24)
			switches.emplace_back(each.start, each.channel);
	for (const engine::RenderController& controller : chord.controllers)
		found.emplace_back(controller.position, controller.channel, controller.value);
	std::sort(switches.begin(), switches.end());
	std::sort(found.begin(), found.end());
	REQUIRE(switches.size() == 2);
	CHECK(switches[0].second == 0);
	CHECK(switches[1].second == 1);
	CHECK(switches[1].first <= first.start);
	CHECK(found ==
		std::vector<std::tuple<int64_t, int, uint32_t>>{
			{first.start, 0, on}, {first.start, 1, on}, {notePlaying(chord, 62).start, 1, 0}});
}

TEST_CASE("notes of two own channels that slots send to one channel switch it each time", "[unit]")
{
	Fixture f;
	// An instrument track: the notes keep their own channels, and each is a line of its own (#1744). Arco, the default
	// slot, switches with the key C0 and Staccato with D0, both on channel 3; the add-on Legato turns on with
	// controller 68 at 127 and off with it at 0. Notes on channels 1 and 2 alternate between the slots: each sends
	// its slot and add-ons again, as the channel they play on last got the other's.
	const Json settings = {{"name", "Shared"}, {"groups", {"Technique", "Legato"}},
		{"articulations",
			{{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}},
				{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}}},
		{"slots",
			{{{"name", "Arco"}, {"channel", 2}, {"outputs", {{{"status", "note"}, {"data1", 24}}}}},
				{{"name", "Staccato"}, {"articulations", {"Staccato"}}, {"channel", 2},
					{"outputs", {{{"status", "note"}, {"data1", 26}}}}},
				{{"name", "Legato"}, {"articulations", {"Legato"}}, {"addOn", true},
					{"outputs",
						{{{"status", "controller"}, {"data1", 68}, {"data2", 127}},
							{{"status", "controller"}, {"data1", 68}, {"data2", 0}, {"off", true}}}}}}}};
	const auto id = f.call("articulationMap.add", settings).at("map").at("id");
	f.call("track.set", {{"track", f.track}, {"articulationMap", id}});
	const auto note = [](int64_t position, int pitch, int channel, Json articulations)
	{
		return Json{{"position", position}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 0.5},
			{"channel", channel}, {"articulations", std::move(articulations)}};
	};
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{note(0, 60, 0, {"Staccato", "Legato"}), note(g_quarter, 61, 1, Json::array()),
					note(2 * g_quarter, 62, 0, {"Staccato", "Legato"}), note(3 * g_quarter, 63, 1, Json::array())}}});
	const engine::RenderChannel channel = f.rendered();
	std::vector<std::tuple<int64_t, int, int>> switches;
	for (const engine::RenderNote& each : channel.notes)
		if (each.pitch == 24 || each.pitch == 26)
			switches.emplace_back(each.start, each.pitch, each.channel);
	std::sort(switches.begin(), switches.end());
	REQUIRE(switches.size() == 4);
	const std::vector<int> pitches = {60, 61, 62, 63};
	const std::vector<int> keys = {26, 24, 26, 24};
	for (size_t index = 0; index < switches.size(); ++index)
	{
		const engine::RenderNote& played = notePlaying(channel, pitches.at(index));
		CHECK(played.channel == 2);
		CHECK(std::get<0>(switches.at(index)) <= played.start);
		CHECK(std::get<1>(switches.at(index)) == keys.at(index));
		CHECK(std::get<2>(switches.at(index)) == 2);
	}
	std::vector<std::tuple<int64_t, int, uint32_t>> found;
	found.reserve(channel.controllers.size());
	for (const engine::RenderController& controller : channel.controllers)
		found.emplace_back(controller.position, controller.channel, controller.value);
	std::sort(found.begin(), found.end());
	const uint32_t on = engine::midi::controllerFromMidi1(127);
	CHECK(found ==
		std::vector<std::tuple<int64_t, int, uint32_t>>{{notePlaying(channel, 60).start, 2, on},
			{notePlaying(channel, 61).start, 2, 0}, {notePlaying(channel, 62).start, 2, on},
			{notePlaying(channel, 63).start, 2, 0}});
}

TEST_CASE("articulationMap.remoteTriggers transposes, reassigns and removes the remote triggers", "[unit]")
{
	Fixture f;
	const auto strings = f.strings(); // triggers 36, 37, 38 and none
	const auto brass =
		f.call("articulationMap.add", {{"name", "Brass"}, {"slots", {{{"name", "Open"}, {"trigger", 40}}}}})
			.at("map")
			.at("id");
	const auto triggers = [&f](size_t index)
	{
		std::vector<int> found;
		const Json maps = f.maps();
		for (const Json& slot : maps.at(index).at("slots"))
			found.push_back(slot.at("trigger").is_null() ? -1 : slot.at("trigger").get<int>());
		return found;
	};
	using Triggers = std::vector<int>;

	// Transpose All, by semitones (p. 1274): the map's, or with allMaps every map's, in one undo step.
	f.call("articulationMap.remoteTriggers", {{"map", strings}, {"action", "transpose"}, {"semitones", 12}});
	CHECK(triggers(0) == Triggers{48, 49, 50, -1});
	CHECK(triggers(1) == Triggers{40});
	f.call("articulationMap.remoteTriggers",
		{{"map", strings}, {"action", "transpose"}, {"semitones", -24}, {"allMaps", true}});
	CHECK(triggers(0) == Triggers{24, 25, 26, -1});
	CHECK(triggers(1) == Triggers{16});
	f.call("history.undo");
	CHECK(triggers(0) == Triggers{48, 49, 50, -1});
	CHECK(triggers(1) == Triggers{40});
	CHECK_THAT(
		f.fails("articulationMap.remoteTriggers", {{"map", strings}, {"action", "transpose"}, {"semitones", 80}}),
		ContainsSubstring("0-127"));
	// Further than -127 to 127 the schema refuses, also a value int can't hold (#1667).
	CHECK_THAT(f.fails("articulationMap.remoteTriggers",
				   {{"map", strings}, {"action", "transpose"}, {"semitones", int64_t{1} << 40}}),
		ContainsSubstring("semitones"));
	CHECK(triggers(0) == Triggers{48, 49, 50, -1});

	// Reassign All: from a start key, on the white or black keys or all, optionally skipping the first slot.
	f.call("articulationMap.remoteTriggers",
		{{"map", strings}, {"action", "reassign"}, {"start", 60}, {"keys", "white"}, {"skipFirst", true}});
	CHECK(triggers(0) == Triggers{48, 60, 62, 64});
	// The first slot keeps its trigger, which the others don't get again.
	f.call("articulationMap.remoteTriggers",
		{{"map", strings}, {"action", "reassign"}, {"start", 47}, {"keys", "white"}, {"skipFirst", true}});
	CHECK(triggers(0) == Triggers{48, 47, 50, 52});
	f.call(
		"articulationMap.remoteTriggers", {{"map", strings}, {"action", "reassign"}, {"start", 60}, {"keys", "black"}});
	CHECK(triggers(0) == Triggers{61, 63, 66, 68});
	f.call("articulationMap.remoteTriggers", {{"map", strings}, {"action", "reassign"}, {"start", 126}});
	CHECK(triggers(0) == Triggers{126, 127, -1, -1}); // none beyond 127

	// Program changes: consecutive programs, whatever the keys.
	f.call("articulationMap.set", {{"map", brass}, {"remoteTrigger", "programChange"}});
	f.call("articulationMap.remoteTriggers", {{"map", brass}, {"action", "reassign"}, {"start", 5}, {"keys", "black"}});
	CHECK(triggers(1) == Triggers{5});

	// Remove All.
	f.call("articulationMap.remoteTriggers", {{"map", strings}, {"action", "remove"}});
	CHECK(triggers(0) == Triggers{-1, -1, -1, -1});
	CHECK_THAT(
		f.fails("articulationMap.remoteTriggers", {{"map", 999}, {"action", "remove"}}), ContainsSubstring("999"));
}

TEST_CASE("articulationMap.setTriggerMode changes the remote trigger mode and latch of several maps", "[unit]")
{
	// #3381, reference manual p. 1268: several maps selected in the setup's list take the Remote Trigger Mode and the
	// Latch Mode that the Sound Slots section's settings say, in one undo step.
	Fixture f;
	const auto strings = f.strings();
	const auto brass =
		f.call("articulationMap.add", {{"name", "Brass"}, {"slots", {{{"name", "Open"}}}}}).at("map").at("id");
	const auto mode = [&f](size_t index) { return f.maps().at(index).at("remoteTrigger").get<std::string>(); };
	const auto latch = [&f](size_t index) { return f.maps().at(index).at("latch").get<bool>(); };
	REQUIRE(mode(0) == "keySwitch");
	REQUIRE(latch(0));

	// The mode of both maps, and no undo step for each: the map keeps its slots and its name.
	f.call("articulationMap.setTriggerMode", {{"maps", {strings, brass}}, {"remoteTrigger", "programChange"}});
	CHECK(mode(0) == "programChange");
	CHECK(mode(1) == "programChange");
	CHECK(f.maps().at(0).at("name") == "Strings");
	CHECK(f.maps().at(0).at("slots").size() == 4);
	f.call("history.undo");
	CHECK(mode(0) == "keySwitch");
	CHECK(mode(1) == "keySwitch");

	// The latch of both, and one undo step takes both back.
	f.call("articulationMap.setTriggerMode", {{"maps", {strings, brass}}, {"latch", false}});
	CHECK(!latch(0));
	CHECK(!latch(1));
	f.call("history.undo");
	CHECK(latch(0));
	CHECK(latch(1));

	// One map of the two: the other keeps its settings.
	f.call("articulationMap.setTriggerMode", {{"maps", {brass}}, {"remoteTrigger", "programChange"}, {"latch", false}});
	CHECK(mode(0) == "keySwitch");
	CHECK(mode(1) == "programChange");
	CHECK(latch(0));
	CHECK(!latch(1));

	// A map that is gone refuses the whole change, and neither setting changes.
	const Json before = f.maps();
	CHECK_THAT(f.fails("articulationMap.setTriggerMode", {{"maps", {strings, 999}}, {"latch", false}}),
		ContainsSubstring("999"));
	CHECK(f.maps() == before);

	// What the command needs: a map, and one of the two settings.
	CHECK_THAT(f.fails("articulationMap.setTriggerMode", {{"maps", {strings}}}), ContainsSubstring("remoteTrigger"));
	CHECK_THAT(f.fails("articulationMap.setTriggerMode", {{"maps", Json::array()}, {"latch", false}}),
		ContainsSubstring("maps"));
	CHECK_THAT(f.fails("articulationMap.setTriggerMode", {{"maps", {strings}}, {"remoteTrigger", "keys"}}),
		ContainsSubstring("remoteTrigger"));
}

TEST_CASE("muted directions and attributes select no sound slot", "[unit]")
{
	// #1684, reference manual p. 1289: the mute tool's muted articulations.
	Fixture f;
	f.strings();
	const Json direction =
		f.call("controller.add",
			 {{"part", f.part},
				 {"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}})
			.at("controllers")
			.at(0);
	CHECK_FALSE(direction.contains("muted"));
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5},
						{"articulations", {"Staccato"}}}}}});
	const Json staccato = added.at("notes").at(1);
	CHECK(notePlaying(f.rendered(), 60).channel == 2); // Pizzicato
	CHECK(notePlaying(f.rendered(), 73).channel == 0); // Pizzicato Staccato, an octave up
	CHECK(engine::midi::soundSlots(f.maps().at(0), f.partJson()).at(staccato.at("id").get<uint64_t>()) == 3);

	// A muted direction ends no direction before it and selects no slot: the default slot plays.
	const Json muted =
		f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", direction.at("id")}, {"muted", true}}}}})
			.at("controllers")
			.at(0);
	CHECK(muted.at("muted") == true);
	CHECK(notePlaying(f.rendered(), 60).channel == 0);
	CHECK(notePlaying(f.rendered(), 24).start == 0); // C0, Arco's key switch
	// A muted attribute selects no slot either: the note plays the default slot, not Staccato.
	const Json mutedNote =
		f.call("note.set",
			 {{"part", f.part}, {"notes", {{{"id", staccato.at("id")}, {"mutedArticulations", {"Staccato"}}}}}})
			.at("notes")
			.at(0);
	CHECK(mutedNote.at("mutedArticulations") == Json{"Staccato"});
	CHECK(mutedNote.at("articulations") == Json{"Staccato"});
	CHECK(notePlaying(f.rendered(), 61).channel == 0);
	CHECK(f.rendered().controllers.empty()); // no Staccato controller 32
	CHECK(engine::midi::soundSlots(f.maps().at(0), f.partJson()).at(staccato.at("id").get<uint64_t>()) == 0);

	// Only a note's own attributes can be muted.
	CHECK_THAT(f.fails("note.set",
				   {{"part", f.part},
					   {"notes", {{{"id", added.at("notes").at(0).at("id")}, {"mutedArticulations", {"Staccato"}}}}}}),
		ContainsSubstring("mutedArticulations"));

	// An attribute that goes takes its mute with it; unmuted, the slots play again.
	const Json cleared =
		f.call(
			 "note.set", {{"part", f.part}, {"notes", {{{"id", staccato.at("id")}, {"articulations", Json::array()}}}}})
			.at("notes")
			.at(0);
	CHECK_FALSE(cleared.contains("mutedArticulations"));
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", staccato.at("id")}, {"articulations", {"Staccato"}}}}}});
	CHECK_FALSE(f.partJson().at("notes").at(1).contains("mutedArticulations"));
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", direction.at("id")}, {"muted", false}}}}});
	CHECK_FALSE(f.partJson().at("controllers").at(0).contains("muted"));
	CHECK(notePlaying(f.rendered(), 73).channel == 0);
}

TEST_CASE("muted articulations are saved, renamed with the map and stay muted in Merge MIDI in Loop", "[integration]")
{
	// #1684.
	Fixture f;
	const test::TempDir dir;
	const std::string file = (dir.path() / "muted.dawproject").u8string();
	const auto id = f.strings();
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", 10}, {"type", "articulation"}, {"articulation", "Arco"}, {"muted", true}},
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Arco"}, {"muted", true}}}}});
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 2 * g_quarter}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}, {"mutedArticulations", {"Staccato"}}}}}});
	const Json before = f.call("project.get");
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	f.call("project.load", {{"path", file}});
	CHECK(f.call("project.get").at("midiParts") == before.at("midiParts"));

	// Renamed in the map: the muted names too.
	Json settings = stringsSettings();
	settings["articulations"][2]["name"] = "Stacc";
	settings["slots"][2]["articulations"] = {"Stacc"};
	settings["slots"][3]["articulations"] = {"Pizzicato", "Stacc"};
	settings["map"] = id;
	f.call("articulationMap.set", settings);
	CHECK(f.partJson().at("notes").at(0).at("mutedArticulations") == Json{"Stacc"});

	// Merge MIDI in Loop: the muted Arco isn't in effect where the range starts, Pizzicato is; the muted Arco inside
	// the range is copied, muted (#1799), and the muted attribute stays muted.
	const Json changes = f.call("midi.merge", {{"start", 12000}, {"end", 96000}});
	Json merged;
	const Json project = f.call("project.get");
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == changes.at("parts").at(0))
			merged = part;
	REQUIRE(merged.at("controllers").size() == 2);
	CHECK(merged.at("controllers").at(0).at("articulation") == "Pizzicato");
	CHECK_FALSE(merged.at("controllers").at(0).contains("muted"));
	CHECK(merged.at("controllers").at(1).at("articulation") == "Arco");
	CHECK(merged.at("controllers").at(1).value("muted", false));
	CHECK(merged.at("notes").at(0).at("mutedArticulations") == Json{"Stacc"});
}

TEST_CASE("the selected notes' entries name the attributes selected of them", "[unit]")
{
	// #1688: the Articulations lane's attribute selection is the editor view's.
	Fixture f;
	f.strings();
	const Json added = f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5}, {"articulations", {"Staccato"}}},
					{{"position", g_quarter}, {"length", 60}, {"pitch", 61}, {"velocity", 0.5}}}}});
	const Json first = added.at("notes").at(0).at("id");
	const Json second = added.at("notes").at(1).at("id");
	f.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	const Json view = f.call("editor.set",
		{{"editor", "window"},
			{"selection",
				{{{"part", f.part}, {"note", first}, {"articulations", {"Staccato"}}},
					{{"part", f.part}, {"note", second}}}}});
	CHECK(view.at("selection") ==
		Json::array({{{"part", f.part}, {"note", first}, {"articulations", {"Staccato"}}},
			{{"part", f.part}, {"note", second}}}));
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("selection") == view.at("selection"));
	// A new selection without them selects all of a note's attributes again.
	CHECK(f.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", first}}}}})
			  .at("selection") == Json::array({{{"part", f.part}, {"note", first}}}));

	// Only the note's own, each once, and not none (#1762, #1799).
	const auto select = [&](const Json& names)
	{
		return Json{
			{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", first}, {"articulations", names}}}}};
	};
	CHECK_THAT(f.fails("editor.set", select(Json{"Pizzicato"})), ContainsSubstring("Pizzicato"));
	CHECK_THAT(f.fails("editor.set", select(Json::array())), ContainsSubstring("articulations"));
	CHECK(f.call("editor.set", select(Json{"Staccato", "Staccato"})).at("selection").at(0).at("articulations") ==
		Json{"Staccato"});
	// An attribute that goes leaves the entry; with none of them left the note is no longer selected, as after
	// Delete on the lane.
	f.call("editor.set",
		{{"editor", "window"},
			{"selection",
				{{{"part", f.part}, {"note", first}, {"articulations", {"Staccato"}}},
					{{"part", f.part}, {"note", second}}}}});
	f.call("note.set", {{"part", f.part}, {"notes", {{{"id", first}, {"articulations", Json::array()}}}}});
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("selection") ==
		Json::array({{{"part", f.part}, {"note", second}}}));
}

TEST_CASE("a loaded project keeps only a note's own muted attributes, each once", "[unit]")
{
	// #1762, #1799: as note.add and note.set take them.
	Fixture f;
	f.strings();
	f.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", 60}, {"pitch", 60}, {"velocity", 0.5},
					{"articulations", {"Staccato"}}}}}});
	Json saved = f.call("project.get");
	saved["midiParts"][0]["notes"][0]["mutedArticulations"] = {"Pizzicato", "Staccato", "Staccato"};
	const engine::Project loaded = engine::projectFromJson(saved);
	CHECK(loaded.midiParts.at(f.part).notes.begin()->second.mutedArticulations == std::vector<std::string>{"Staccato"});
}
