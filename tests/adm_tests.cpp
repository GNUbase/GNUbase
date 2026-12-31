// SPDX-License-Identifier: GPL-3.0-or-later
// ADM Broadcast Wave export (#189, docs/features/object-audio.md).
#include "engine/audio/admdocument.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <pugixml.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	namespace fs = std::filesystem;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, Json parameters)
	{
		const Result result = client.call("adm.export", std::move(parameters));
		INFO("adm.export succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	uint32_t number(const std::string& bytes, size_t at, size_t size)
	{
		uint32_t value = 0;
		for (size_t i = 0; i < size; ++i)
			value |= static_cast<uint32_t>(static_cast<uint8_t>(bytes.at(at + i))) << (8 * i);
		return value;
	}

	// The chunks of a WAV file by their ids.
	std::map<std::string, std::string> chunksOf(const fs::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
		REQUIRE(bytes.substr(0, 4) == "RIFF");
		std::map<std::string, std::string> chunks;
		for (size_t at = 12; at + 8 <= bytes.size();)
		{
			const uint32_t size = number(bytes, at + 4, 4);
			chunks[bytes.substr(at, 4)] = bytes.substr(at + 8, size);
			at += 8 + size + (size % 2);
		}
		return chunks;
	}

	// A project with a 7.1.2 output bus, a 5.1 group channel as the bed with a track in it, and two tracks past it, a
	// mono and a stereo one, each with a clip of a constant level.
	struct Session
	{
		Session()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 12}});
			room =
				idOf(run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "7.1.2"}}), "bus");
			const Json bedGroup = run(client, "track.add", {{"type", "group"}, {"name", "Bed"}, {"format", "5.1"}});
			bed = idOf(bedGroup, "channel");
			bedTrack = idOf(bedGroup, "track");
			run(client, "channel.set", {{"channel", bed}, {"output", room}});
			add("Music", 1, 0.25f, bed);
			voice = add("Voice", 1, 0.5f, room);
			wide = add("Wide", 2, 0.125f, room);
		}

		static ObjectId idOf(const Json& result, const char* what) { return result.at(what).at("id").get<ObjectId>(); }

		// A linear track with 1 s of a constant level on each channel, the right one's half of the left one's.
		ObjectId add(const std::string& name, int channels, float level, ObjectId output)
		{
			gnubase::test::Audio audio;
			audio.channels = channels;
			for (int frame = 0; frame < 48000; ++frame)
				for (int c = 0; c < channels; ++c)
					audio.samples.push_back(c == 0 ? level : level / 2.0f);
			const fs::path file = dir.path() / (name + ".wav");
			gnubase::test::writeWav(file, audio);
			const ObjectId media = idOf(run(client, "media.add", {{"path", file.u8string()}}), "media");
			const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
			const Json track = run(client, "track.add",
				{{"type", "audio"}, {"name", name}, {"timeBase", "linear"}, {"channels", channels}});
			run(client, "audioEvent.add",
				{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0},
					{"length", 48000}});
			tracks[idOf(track, "channel")] = idOf(track, "track");
			run(client, "channel.set", {{"channel", track.at("channel").at("id")}, {"output", output}});
			return idOf(track, "channel");
		}

		Json exported(Json parameters)
		{
			parameters["path"] = path().u8string();
			const Json job = run(client, "adm.export", std::move(parameters)).at("job");
			const Json done = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			return done.at("result");
		}

		fs::path path() const { return dir.path() / "mix.wav"; }

		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};
		std::map<ObjectId, ObjectId> tracks; // by their channels
		ObjectId room = 0;
		ObjectId bed = 0;
		ObjectId bedTrack = 0;
		ObjectId voice = 0;
		ObjectId wide = 0;
	};

	double coordinate(const pugi::xml_node& block, const char* name)
	{
		const pugi::xml_node node = block.find_child_by_attribute("position", "coordinate", name);
		REQUIRE(!node.empty());
		return node.text().as_double();
	}

	Json automaticTrimBalance()
	{
		return {{"automatic", true}, {"surroundTrim", 0.0}, {"heightTrim", 0.0}, {"overheadBalance", 0.0},
			{"listenerBalance", 0.0}};
	}

	Json defaultTrimDownmix()
	{
		const Json balance = automaticTrimBalance();
		return {{"stereoMode", "loro"}, {"surround51Mode", "standard"},
			{"downmixes",
				{{"stereoDirect", balance}, {"surround51Stereo", balance}, {"surround512", balance},
					{"surround514", balance}, {"surround71", balance}}}};
	}
}

TEST_CASE("ADM blocks that stand still join, and those that moved keep their ends", "[unit]")
{
	const RoomPosition a{0.0, 1.0, 0.0};
	const RoomPosition b{1.0, 1.0, 0.0};
	std::vector<adm::Block> blocks = {
		{0, 10, a}, {10, 10, a}, {20, 10, b}, {30, 10, b}, {40, 10, b}, {50, 10, a}, {60, 5, a}};
	adm::simplify(blocks);
	std::vector<std::pair<int64_t, int64_t>> spans;
	spans.reserve(blocks.size());
	for (const adm::Block& block : blocks)
		spans.emplace_back(block.start, block.length);
	// The move from 20 to 30, then what stands, the move back from 50 to 60 and what stands there.
	CHECK(spans == std::vector<std::pair<int64_t, int64_t>>{{0, 20}, {20, 10}, {30, 20}, {50, 10}, {60, 5}});
}

TEST_CASE("adm.export writes a bed and objects with their audio and their positions", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "channel.set",
		{{"channel", session.voice}, {"volume", -6.0205999}, {"pan", -0.5},
			{"surround", {{"front", 0.25}, {"height", 1.0}, {"lfe", 100.0}}}});
	const Json result = session.exported({{"bed", session.bed},
		{"objects", {{{"channel", session.voice}, {"name", "Speaker & Co."}}, {{"channel", session.wide}}}},
		{"start", 4800}, {"end", 24000}});
	CHECK(result.at("channels") == 9);
	CHECK(result.at("objects") == 3);
	CHECK(result.at("frames") == 19200);
	CHECK(fs::path(result.at("path").get<std::string>()).filename() == "mix.wav");

	// The audio: the mono track in the bed on C, then the objects after their faders, without their panners.
	const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(session.path().u8string());
	REQUIRE(reader->info().channels == 9);
	CHECK(reader->info().frames == 19200);
	CHECK(reader->info().sampleFormat == SampleFormat::Int24);
	std::vector<float> samples(size_t{9} * 19200);
	REQUIRE(reader->read(samples.data(), 19200) == 19200);
	const std::vector<double> expected = {0.0, 0.0, 0.25, 0.0, 0.0, 0.0, 0.25, 0.125, 0.0625};
	size_t wrong = 0;
	for (size_t i = 0; i < samples.size(); ++i)
		if (std::abs(samples[i] - expected[i % 9]) > 1e-5)
			++wrong;
	CHECK(wrong == 0);

	const std::map<std::string, std::string> chunks = chunksOf(session.path());
	const std::string& chna = chunks.at("chna");
	REQUIRE(chna.size() == 4 + (9 * 40));
	CHECK(number(chna, 0, 2) == 9);
	CHECK(number(chna, 2, 2) == 9);
	CHECK(chna.substr(6, 12) == "ATU_00000001");
	CHECK(chna.substr(18, 14) == "AT_00011001_01");
	CHECK(chna.substr(32, 11) == "AP_00011001");
	const size_t object = 4 + (6 * 40);
	CHECK(number(chna, object, 2) == 7);
	CHECK(chna.substr(object + 2, 12) == "ATU_00000007");
	CHECK(chna.substr(object + 14, 14) == "AT_00031001_01");
	CHECK(chna.substr(object + 28, 11) == "AP_00031001");

	pugi::xml_document document;
	REQUIRE(document.load_string(chunks.at("axml").c_str()));
	const pugi::xml_node format =
		document.child("ebuCoreMain").child("coreMetadata").child("format").child("audioFormatExtended");
	// Every reference names an element that is there.
	std::vector<std::string> ids;
	for (const pugi::xml_node& element : format.children())
		for (const pugi::xml_attribute& attribute : element.attributes())
			if (const std::string name = attribute.name(); name == "UID" || name == std::string(element.name()) + "ID")
				ids.emplace_back(attribute.value());
	for (const pugi::xml_node& element : format.children())
		for (const pugi::xml_node& child : element.children())
			if (std::string(child.name()).find("IDRef") != std::string::npos)
			{
				INFO(element.name() << " refers to " << child.text().get());
				CHECK(std::count(ids.begin(), ids.end(), child.text().get()) == 1);
			}
	std::vector<std::string> names;
	for (const pugi::xml_node& each : format.children("audioObject"))
		names.emplace_back(each.attribute("audioObjectName").value());
	CHECK(names == std::vector<std::string>{"Bed", "Speaker & Co.", "Wide L", "Wide R"});
	std::vector<std::string> labels;
	for (const pugi::xml_node& channel : format.children("audioChannelFormat"))
		if (!channel.child("audioBlockFormat").child("speakerLabel").empty())
			labels.emplace_back(channel.child("audioBlockFormat").child("speakerLabel").text().get());
	CHECK(labels == std::vector<std::string>{"M+030", "M-030", "M+000", "LFE1", "M+110", "M-110"});

	const auto blockOf = [&format](const char* id)
	{
		return format.find_child_by_attribute("audioChannelFormat", "audioChannelFormatID", id)
			.child("audioBlockFormat");
	};
	const pugi::xml_node voice = blockOf("AC_00031001");
	CHECK(coordinate(voice, "X") == Approx(-0.5));
	CHECK(coordinate(voice, "Y") == Approx(0.25));
	CHECK(coordinate(voice, "Z") == Approx(1.0));
	CHECK(voice.attribute("rtime").value() == std::string("00:00:00.00000"));
	CHECK(voice.attribute("duration").value() == std::string("00:00:00.40000"));
	CHECK(voice.next_sibling("audioBlockFormat").empty());
	CHECK(coordinate(blockOf("AC_00031002"), "X") == Approx(-1.0));
	CHECK(coordinate(blockOf("AC_00031003"), "X") == Approx(1.0));
}

TEST_CASE("adm.export writes an object's Object Mode settings into the metadata (p. 854)", "[integration]")
{
	Session session;
	Client& client = session.client;
	pugi::xml_document document;
	const auto objectBlock = [&session, &document]
	{
		document.reset();
		REQUIRE(document.load_string(chunksOf(session.path()).at("axml").c_str()));
		const pugi::xml_node format =
			document.child("ebuCoreMain").child("coreMetadata").child("format").child("audioFormatExtended");
		pugi::xml_node block;
		for (const pugi::xml_node& channel : format.children("audioChannelFormat"))
			if (std::string(channel.attribute("typeDefinition").value()) == "Objects")
			{
				block = channel.child("audioBlockFormat");
				break;
			}
		REQUIRE(!block.empty());
		return block;
	};
	const Json object = {{{"channel", session.voice}}};

	// Object Size and the active speaker zones: zones that are not active are excluded.
	run(client, "channel.set",
		{{"channel", session.voice}, {"surround", {{"objectSize", 50.0}, {"objectZones", {"front", "left"}}}}});
	session.exported({{"objects", object}, {"start", 0}, {"end", 100}});
	pugi::xml_node block = objectBlock();
	CHECK(block.child("width").text().get() == std::string("0.500"));
	CHECK(block.child("height").text().get() == std::string("0.500"));
	CHECK(block.child("depth").text().get() == std::string("0.500"));
	std::vector<std::string> excluded;
	for (const pugi::xml_node& zone : block.child("zoneExclusion").children("zone"))
	{
		INFO(zone.text().get());
		excluded.emplace_back(zone.text().get());
	}
	CHECK(excluded == std::vector<std::string>{"Rear", "Right"});
	const pugi::xml_node rear = block.child("zoneExclusion").find_child_by_attribute("zone", "maxY", "-0.500");
	REQUIRE(!rear.empty());
	CHECK(rear.attribute("minX").value() == std::string("-1.000"));
	CHECK(rear.attribute("maxX").value() == std::string("1.000"));
	CHECK(rear.attribute("minY").value() == std::string("-1.000"));
	CHECK(rear.attribute("minZ").value() == std::string("-1.000"));
	CHECK(rear.attribute("maxZ").value() == std::string("1.000"));
	CHECK(block.child("channelLock").empty());

	// Speaker Snap is a channel lock; with all zones active there is no zone exclusion.
	run(client, "channel.set",
		{{"channel", session.voice},
			{"surround",
				{{"speakerSnap", true}, {"objectSize", 0.0}, {"objectZones", {"front", "rear", "left", "right"}}}}});
	session.exported({{"objects", object}, {"start", 0}, {"end", 100}});
	block = objectBlock();
	CHECK(block.child("channelLock").text().get() == std::string("1"));
	CHECK(block.child("channelLock").attribute("maxDistance").value() == std::string("2.000"));
	CHECK(block.child("width").empty());
	CHECK(block.child("zoneExclusion").empty());

	// At their defaults none of them is written.
	run(client, "channel.set", {{"channel", session.voice}, {"surround", {{"speakerSnap", false}}}});
	session.exported({{"objects", object}, {"start", 0}, {"end", 100}});
	block = objectBlock();
	CHECK(block.child("width").empty());
	CHECK(block.child("zoneExclusion").empty());
	CHECK(block.child("channelLock").empty());
}

TEST_CASE("adm.export writes the renderer's trim and downmix settings into the metadata (p. 850)", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json object = {{{"channel", session.voice}}};
	const auto load = [&session](pugi::xml_document& document)
	{
		REQUIRE(document.load_string(chunksOf(session.path()).at("axml").c_str()));
		return document.child("ebuCoreMain").child("coreMetadata").child("format");
	};
	const auto customSet = [](const pugi::xml_node& format)
	{
		const pugi::xml_node set = format.child("audioFormatCustom").child("audioFormatCustomSet");
		REQUIRE(!set.empty());
		return set;
	};

	// At their defaults the settings are written as such, and audioFormatExtended has only the standard's
	// children (BS.2076-3, table A1-60): the settings are application-specific metadata in an
	// audioFormatCustomSet next to it (ITU-R BS.2388-6, section 6.3).
	const std::vector<std::string> standardChildren = {"audioProgramme", "audioContent", "audioObject",
		"audioPackFormat", "audioChannelFormat", "audioStreamFormat", "audioTrackFormat", "audioTrackUID",
		"profileList", "tagList"};
	session.exported({{"objects", object}, {"start", 0}, {"end", 100}});
	{
		pugi::xml_document document;
		const pugi::xml_node format = load(document);
		const pugi::xml_node extended = format.child("audioFormatExtended");
		REQUIRE(!extended.empty());
		for (const pugi::xml_node& child : extended.children())
		{
			INFO("audioFormatExtended child " << child.name());
			CHECK(std::find(standardChildren.begin(), standardChildren.end(), child.name()) != standardChildren.end());
		}
		const pugi::xml_node set = customSet(format);
		CHECK(set.attribute("audioFormatCustomSetID").value() == std::string("AFC_1001"));
		CHECK(std::string(set.attribute("audioFormatCustomSetName").value()).size() > 0);
		CHECK(std::string(set.attribute("audioFormatCustomSetType").value()).size() > 0);
		CHECK(set.attribute("audioFormatCustomSetVersion").value() == std::string("1"));
		const pugi::xml_node settings = set.child("rendererTrimDownmix");
		REQUIRE(!settings.empty());
		CHECK(settings.attribute("stereoMode").value() == std::string("loro"));
		CHECK(settings.attribute("surround51Mode").value() == std::string("standard"));
		std::vector<std::string> names;
		for (const pugi::xml_node& downmix : settings.children("downmix"))
		{
			names.emplace_back(downmix.attribute("name").value());
			CHECK(downmix.attribute("automatic").value() == std::string("1"));
			CHECK(downmix.attribute("surroundTrim").value() == std::string("0.000"));
			CHECK(downmix.attribute("heightTrim").value() == std::string("0.000"));
			CHECK(downmix.attribute("overheadBalance").value() == std::string("0.000"));
			CHECK(downmix.attribute("listenerBalance").value() == std::string("0.000"));
		}
		CHECK(names ==
			std::vector<std::string>{"stereoDirect", "surround51Stereo", "surround512", "surround514", "surround71"});
	}

	run(client, "adm.setTrimDownmix",
		{{"stereoMode", "direct"}, {"surround51Mode", "matrix"},
			{"downmixes",
				{{"stereoDirect",
					 {{"automatic", false}, {"surroundTrim", -3.0}, {"heightTrim", -6.0}, {"overheadBalance", 0.5},
						 {"listenerBalance", -0.25}}},
					{"surround514", {{"surroundTrim", -12.0}, {"heightTrim", -1.25}}}}}});
	session.exported({{"objects", object}, {"start", 0}, {"end", 100}});
	{
		pugi::xml_document document;
		const pugi::xml_node format = load(document);
		const pugi::xml_node set = customSet(format);
		const pugi::xml_node settings = set.child("rendererTrimDownmix");
		REQUIRE(!settings.empty());
		CHECK(settings.attribute("stereoMode").value() == std::string("direct"));
		CHECK(settings.attribute("surround51Mode").value() == std::string("matrix"));
		const auto downmixNamed = [&settings](const char* name)
		{
			for (const pugi::xml_node& downmix : settings.children("downmix"))
				if (std::string(downmix.attribute("name").value()) == name)
					return downmix;
			FAIL("no downmix " << name);
		};
		const pugi::xml_node direct = downmixNamed("stereoDirect");
		CHECK(direct.attribute("automatic").value() == std::string("0"));
		CHECK(direct.attribute("surroundTrim").value() == std::string("-3.000"));
		CHECK(direct.attribute("heightTrim").value() == std::string("-6.000"));
		CHECK(direct.attribute("overheadBalance").value() == std::string("0.500"));
		CHECK(direct.attribute("listenerBalance").value() == std::string("-0.250"));
		const pugi::xml_node surround514 = downmixNamed("surround514");
		CHECK(surround514.attribute("automatic").value() == std::string("1"));
		CHECK(surround514.attribute("surroundTrim").value() == std::string("-12.000"));
		CHECK(surround514.attribute("heightTrim").value() == std::string("-1.250"));
		const pugi::xml_node surround512 = downmixNamed("surround512");
		CHECK(surround512.attribute("surroundTrim").value() == std::string("0.000"));
	}
}

TEST_CASE("an object's position follows the panner's automation in blocks that meet", "[integration]")
{
	Session session;
	const ObjectId lane =
		Session::idOf(run(session.client, "automationLane.add",
						  {{"track", session.tracks.at(session.voice)},
							  {"target", {{"type", "strip"}, {"parameter", StripParameter::SurroundFront}}}}),
			"lane");
	run(session.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 12000}, {"value", 1.0}}, {{"position", 24000}, {"value", -1.0}}}}});
	session.exported({{"objects", {{{"channel", session.voice}}}}, {"start", 0}, {"end", 48000}});
	pugi::xml_document document;
	REQUIRE(document.load_string(chunksOf(session.path()).at("axml").c_str()));
	const pugi::xml_node channel = document.child("ebuCoreMain")
									   .child("coreMetadata")
									   .child("format")
									   .child("audioFormatExtended")
									   .child("audioChannelFormat");
	double at = 0.0;
	int blocks = 0;
	for (const pugi::xml_node& block : channel.children("audioBlockFormat"))
	{
		const auto seconds = [&block](const char* name)
		{ return std::stod(std::string(block.attribute(name).value()).substr(6)); };
		CHECK(seconds("rtime") == Approx(at).margin(1e-9));
		at += seconds("duration");
		// The block ends at its position: 1 up to a quarter of a second, -1 from half a second on.
		CHECK(coordinate(block, "Y") == Approx(std::clamp(1.0 - ((at - 0.25) * 8.0), -1.0, 1.0)).margin(1e-5));
		++blocks;
	}
	CHECK(at == Approx(1.0));
	CHECK(blocks == 27); // it stands, 25 steps of 10 ms, it stands
}

TEST_CASE("adm.export refuses what an ADM file can't have", "[integration]")
{
	Session session;
	Client& client = session.client;
	const std::string path = session.path().u8string();
	const Json objects = {{{"channel", session.voice}}};
	CHECK_THAT(reject(client, {{"path", path}, {"start", 0}, {"end", 100}}), ContainsSubstring("give a bed"));
	CHECK_THAT(reject(client, {{"path", path}, {"objects", objects}, {"start", 100}, {"end", 100}}),
		ContainsSubstring("range is empty"));
	CHECK_THAT(
		reject(client, {{"path", path}, {"bed", session.room}, {"objects", objects}, {"start", 0}, {"end", 100}}),
		ContainsSubstring("Voice plays into the bed"));
	CHECK_THAT(reject(client, {{"path", path}, {"objects", {{{"channel", session.bed}}}}, {"start", 0}, {"end", 100}}),
		ContainsSubstring("mono or stereo"));
	CHECK_THAT(reject(client,
				   {{"path", path}, {"objects", {{{"channel", session.voice}}, {{"channel", session.voice}}}},
					   {"start", 0}, {"end", 100}}),
		ContainsSubstring("twice"));
	CHECK_THAT(reject(client, {{"path", path}, {"bed", 9999}, {"start", 0}, {"end", 100}}), ContainsSubstring("9999"));
	run(client, "channel.set", {{"channel", session.bed}, {"format", "3OA"}});
	CHECK_THAT(
		reject(client, {{"path", path}, {"bed", session.bed}, {"start", 0}, {"end", 100}}), ContainsSubstring("3OA"));

	// The objects' audio comes from before the post-fader slots.
	run(client, "channel.set", {{"channel", session.voice}, {"preFaderSlots", 0}});
	const ObjectId slot = Session::idOf(
		run(client, "plugin.insert", {{"channel", session.voice}, {"plugin", "builtin:compressor"}}), "slot");
	const Json parameters = {{"path", path}, {"objects", objects}, {"start", 0}, {"end", 100}};
	CHECK_THAT(reject(client, parameters), ContainsSubstring("on Voice is in a post-fader slot"));
	CHECK(!fs::exists(session.path()));
	SECTION("a bypassed one plays nothing")
	{
		run(client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	}
	SECTION("nor does a deactivated one")
	{
		run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	}
	SECTION("before the fader it is in the file")
	{
		run(client, "channel.set", {{"channel", session.voice}, {"preFaderSlots", 1}});
	}
	CHECK(session.exported(parameters).at("objects") == 1);
}

TEST_CASE("adm.export creates its file's folder before it renders", "[integration]")
{
	Session session;
	const auto finished = [&session](const fs::path& path)
	{
		const Json job = run(session.client, "adm.export",
			{{"path", path.u8string()}, {"objects", {{{"channel", session.voice}}}}, {"start", 0}, {"end", 100}})
							 .at("job");
		return gnubase::test::waitForJob(session.client, job.at("id").get<uint64_t>());
	};
	const fs::path path = session.dir.path() / "new" / "folder" / "mix.wav";
	CHECK(finished(path).at("state") == "done");
	CHECK(fs::exists(path));
	const Json failed = finished(session.dir.path() / "Voice.wav" / "mix.wav"); // in a file
	CHECK(failed.at("state") == "failed");
	CHECK_THAT(failed.at("error").get<std::string>(), ContainsSubstring("can't create the folder"));
}

TEST_CASE("adm.export exports the saved ADM structure with the object IDs of its renderer inputs", "[integration]")
{
	Session session;
	Client& client = session.client;
	run(client, "channel.set",
		{{"channel", session.voice}, {"volume", -6.0205999}, {"pan", -0.5},
			{"surround", {{"front", 0.25}, {"height", 1.0}, {"lfe", 100.0}}}});
	// The 5.1 bed takes renderer inputs 1 to 6 from its object ID. The stereo source takes the two inputs after its
	// object ID and the mono source its one, writing the objects by object ID, not in the order they were added.
	run(client, "adm.addBed", {{"name", "Main Bed"}, {"track", session.bedTrack}, {"objectId", 1}});
	run(client, "adm.createFromTracks",
		{{"tracks", {session.tracks.at(session.voice), session.tracks.at(session.wide)}}});
	const Json structure = run(client, "adm.get");
	const auto objectNamed = [&structure](const std::string& name)
	{
		for (const Json& object : structure.at("objects"))
			if (object.at("name") == name)
				return object.at("id").get<ObjectId>();
		FAIL("no ADM object named " << name);
	};
	run(client, "adm.set", {{"object", objectNamed("Voice")}, {"name", "Speaker & Co."}, {"objectId", 12}});
	run(client, "adm.set", {{"object", objectNamed("Wide")}, {"objectId", 10}});
	const fs::path path = session.dir.path() / "structure.wav";
	const Json job =
		run(client, "adm.export", {{"path", path.u8string()}, {"structure", true}, {"start", 4800}, {"end", 24000}})
			.at("job");
	const Json done = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("result").at("channels") == 9);
	CHECK(done.at("result").at("objects") == 3);
	CHECK(done.at("result").at("frames") == 19200);
	CHECK(fs::path(done.at("result").at("path").get<std::string>()).filename() == "structure.wav");

	// The audio: the bed on C, the stereo source's two objects at 10 and 11, then the mono source at 12.
	const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path.u8string());
	REQUIRE(reader->info().channels == 9);
	CHECK(reader->info().frames == 19200);
	std::vector<float> samples(size_t{9} * 19200);
	REQUIRE(reader->read(samples.data(), 19200) == 19200);
	const std::vector<double> expected = {0.0, 0.0, 0.25, 0.0, 0.0, 0.0, 0.125, 0.0625, 0.25};
	size_t wrong = 0;
	for (size_t i = 0; i < samples.size(); ++i)
		if (std::abs(samples[i] - expected[i % 9]) > 1e-5)
			++wrong;
	CHECK(wrong == 0);

	// The audio objects are numbered by their renderer inputs: 0x1000 plus the input, in hex.
	pugi::xml_document document;
	REQUIRE(document.load_string(chunksOf(path).at("axml").c_str()));
	const pugi::xml_node format =
		document.child("ebuCoreMain").child("coreMetadata").child("format").child("audioFormatExtended");
	std::vector<std::string> names;
	std::vector<std::string> ids;
	for (const pugi::xml_node& each : format.children("audioObject"))
	{
		names.emplace_back(each.attribute("audioObjectName").value());
		ids.emplace_back(each.attribute("audioObjectID").value());
	}
	CHECK(names == std::vector<std::string>{"Main Bed", "Wide L", "Wide R", "Speaker & Co."});
	CHECK(ids == std::vector<std::string>{"AO_1001", "AO_100a", "AO_100b", "AO_100c"});
	std::vector<std::string> refs;
	for (const pugi::xml_node& ref : format.child("audioContent").children("audioObjectIDRef"))
		refs.emplace_back(ref.text().get());
	CHECK(refs == ids);
}

TEST_CASE("adm.export from the structure refuses missing sources and overlapping object IDs", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto reject = [&client](Json parameters)
	{
		const Result result = client.call("adm.export", std::move(parameters));
		INFO("adm.export succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	};
	const std::string path = (session.dir.path() / "bad.wav").u8string();
	const Json range = {{"path", path}, {"structure", true}, {"start", 0}, {"end", 100}};
	CHECK_THAT(reject(range), ContainsSubstring("structure is empty"));
	CHECK_THAT(reject({{"path", path}, {"structure", true}, {"bed", session.bed}, {"start", 0}, {"end", 100}}),
		ContainsSubstring("give no bed or objects"));
	run(client, "adm.addObjects");
	const ObjectId loose = run(client, "adm.get").at("objects").at(0).at("id").get<ObjectId>();
	CHECK_THAT(reject(range), ContainsSubstring("Object 1 has no source track"));
	run(client, "adm.set", {{"object", loose}, {"track", session.tracks.at(session.voice)}, {"objectId", 5}});
	run(client, "adm.addBed", {{"name", "Bed"}, {"track", session.bedTrack}, {"objectId", 1}});
	CHECK_THAT(reject(range), ContainsSubstring("object ID 5"));
	run(client, "adm.set", {{"object", loose}, {"track", session.tracks.at(session.wide)}, {"objectId", 128}});
	CHECK_THAT(reject(range), ContainsSubstring("128"));
	CHECK(!fs::exists(path));
	// An object ID whose inputs fit exports.
	run(client, "adm.set", {{"object", loose}, {"objectId", 10}});
	const Json job = run(client, "adm.export", range).at("job");
	CHECK(gnubase::test::waitForJob(client, job.at("id").get<uint64_t>()).at("state") == "done");
}

namespace
{
	struct Structure
	{
		Json call(const std::string& command, Json parameters = Json::object())
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		ObjectId track(const char* type, const std::string& name)
		{
			return call("track.add", {{"type", type}, {"name", name}}).at("track").at("id").get<ObjectId>();
		}

		static Json find(const Json& structure, ObjectId object)
		{
			for (const Json& each : structure.at("objects"))
				if (each.at("id") == object)
					return each;
			FAIL("no ADM object " << object);
		}

		static ObjectId idOf(const Json& structure, int objectId)
		{
			for (const Json& each : structure.at("objects"))
				if (each.at("objectId") == objectId)
					return each.at("id").get<ObjectId>();
			FAIL("no ADM object with ID " << objectId);
		}

		Engine engine;
		Client client{engine};
	};
}

TEST_CASE("the ADM object structure holds beds and objects with their source tracks, groups and IDs", "[integration]")
{
	Structure f;
	Client& client = f.client;
	CHECK(f.call("adm.get") ==
		Json{{"objects", Json::array()}, {"groups", Json{"Dialog", "Music", "Effects", "Narration"}},
			{"trimDownmix", defaultTrimDownmix()}});
	const ObjectId bedTrack = f.track("group", "Bed");
	const ObjectId voiceTrack = f.track("audio", "Voice");
	const ObjectId musicTrack = f.track("instrument", "Music");
	const ObjectId midiTrack = f.track("midi", "Notes");

	std::mutex mutex;
	std::vector<Json> changes;
	const Listener listener(f.engine,
		[&](const Event& event)
		{
			if (event.name == "adm.changed")
			{
				const std::scoped_lock lock(mutex);
				changes.push_back(event.data);
			}
		});

	Json structure = f.call("adm.addObjects", {{"count", 2}});
	REQUIRE(structure.at("objects").size() == 2);
	CHECK(structure.at("objects").at(0) ==
		Json{{"id", structure.at("objects").at(0).at("id")}, {"bed", false}, {"name", "Object 1"}, {"track", 0},
			{"group", ""}, {"objectId", 1}});
	CHECK(structure.at("objects").at(1).at("name") == "Object 2");
	CHECK(structure.at("objects").at(1).at("objectId") == 2);
	const ObjectId first = structure.at("objects").at(0).at("id").get<ObjectId>();
	const ObjectId second = structure.at("objects").at(1).at("id").get<ObjectId>();

	// A project has one bed. It is added to the list like the objects, with its own ID.
	structure = f.call("adm.addBed", {{"name", "Main Bed"}, {"track", bedTrack}, {"group", "Music"}, {"objectId", 20}});
	REQUIRE(structure.at("objects").size() == 3);
	Json bed = structure.at("objects").at(2);
	CHECK(bed.value("bed", false));
	CHECK(bed.at("name") == "Main Bed");
	CHECK(bed.at("track") == bedTrack);
	CHECK(bed.at("group") == "Music");
	CHECK(bed.at("objectId") == 20);
	CHECK_THAT(f.fails("adm.addBed", Json::object()), ContainsSubstring("already has a bed"));

	structure = f.call(
		"adm.set", {{"object", first}, {"name", "Voice"}, {"track", voiceTrack}, {"group", "Dialog"}, {"objectId", 7}});
	CHECK(Structure::find(structure, first) ==
		Json{{"id", first}, {"bed", false}, {"name", "Voice"}, {"track", voiceTrack}, {"group", "Dialog"},
			{"objectId", 7}});
	CHECK(Structure::find(f.call("adm.set", {{"object", second}, {"track", musicTrack}}), second).at("track") ==
		musicTrack);

	// Refusals leave the structure as it was.
	const Json before = f.call("adm.get");
	CHECK_THAT(
		f.fails("adm.set", {{"object", second}, {"track", voiceTrack}}), ContainsSubstring("already the source"));
	CHECK_THAT(f.fails("adm.set", {{"object", second}, {"objectId", 7}}), ContainsSubstring("object ID 7"));
	CHECK(!f.fails("adm.set", {{"object", second}, {"objectId", 129}}).empty());
	CHECK_THAT(f.fails("adm.set", {{"object", second}, {"group", "Nope"}}), ContainsSubstring("group Nope"));
	CHECK_THAT(f.fails("adm.set", {{"object", second}, {"track", midiTrack}}),
		ContainsSubstring("no audio, group or instrument track"));
	CHECK_THAT(f.fails("adm.set", {{"object", second}, {"name", ""}}), ContainsSubstring("name"));
	CHECK_THAT(f.fails("adm.set", {{"object", 9999}, {"name", "x"}}), ContainsSubstring("no ADM object"));
	CHECK_THAT(f.fails("adm.remove", {{"objects", {second, 9999}}}), ContainsSubstring("no ADM object"));
	CHECK_THAT(f.fails("adm.remove", {{"objects", {second, second}}}), ContainsSubstring("twice"));
	CHECK(f.call("adm.get") == before);
	CHECK(f.call("project.get").at("adm") == before);

	// The commands announce the structure, and undo puts it back.
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(!changes.empty());
		CHECK(changes.back() == before);
	}
	run(client, "history.undo");
	CHECK(Structure::find(f.call("adm.get"), second).at("track") == 0);
	run(client, "history.redo");
	CHECK(Structure::find(f.call("adm.get"), second).at("track") == musicTrack);
}

TEST_CASE("ADM objects come from selected tracks, groups and names, and the structure is saved with the project",
	"[integration]")
{
	Structure f;
	Client& client = f.client;
	std::mutex mutex;
	std::vector<Json> admChanges;
	const Listener listener(f.engine,
		[&](const Event& event)
		{
			if (event.name == "adm.changed")
			{
				const std::scoped_lock lock(mutex);
				admChanges.push_back(event.data);
			}
		});
	const ObjectId bedTrack = f.track("group", "Standard Bed");
	const ObjectId drums = f.track("audio", "Drums");
	const ObjectId bass = f.track("audio", "Bass");
	const ObjectId midi = f.track("midi", "MIDI");
	f.call("adm.addBed", {{"name", "Bed"}, {"track", bedTrack}});

	Json structure = f.call("adm.createFromTracks", {{"tracks", {drums, bass}}});
	REQUIRE(structure.at("objects").size() == 3);
	CHECK(structure.at("objects").at(1) ==
		Json{{"id", structure.at("objects").at(1).at("id")}, {"bed", false}, {"name", "Drums"}, {"track", drums},
			{"group", ""}, {"objectId", 3}});
	CHECK(structure.at("objects").at(2).at("name") == "Bass");
	CHECK(structure.at("objects").at(2).at("track") == bass);
	const ObjectId drumsObject = structure.at("objects").at(1).at("id").get<ObjectId>();
	const ObjectId bassObject = structure.at("objects").at(2).at("id").get<ObjectId>();
	CHECK_THAT(f.fails("adm.createFromTracks", {{"tracks", {drums}}}), ContainsSubstring("already the source"));
	CHECK_THAT(f.fails("adm.createFromTracks", {{"tracks", {midi}}}),
		ContainsSubstring("no audio, group or instrument track"));
	CHECK_THAT(f.fails("adm.createFromTracks", {{"tracks", {drums, drums}}}), ContainsSubstring("twice"));
	CHECK_THAT(f.fails("adm.createFromTracks", {{"tracks", {9999}}}), ContainsSubstring("no track 9999"));

	// Apply Source Track Name takes the current name of the source track.
	run(client, "track.set", {{"track", bass}, {"name", "Bass Guitar"}});
	structure = f.call("adm.applySourceTrackName", {{"objects", {drumsObject, bassObject}}});
	CHECK(Structure::find(structure, bassObject).at("name") == "Bass Guitar");
	CHECK(Structure::find(structure, drumsObject).at("name") == "Drums");
	// An object without a source track keeps its name.
	structure = f.call("adm.addObjects");
	const ObjectId loose = structure.at("objects").at(3).at("id").get<ObjectId>();
	CHECK(f.call("adm.applySourceTrackName", {{"objects", {loose}}}).at("objects").at(3).at("name") == "Object 3");

	// Object groups: assigning needs a group of the list; removing one clears it from its objects.
	f.call("adm.set", {{"object", drumsObject}, {"group", "Effects"}});
	structure = f.call("adm.setGroups", {{"groups", {"Dialog", "Music"}}});
	CHECK(structure.at("groups") == Json{"Dialog", "Music"});
	CHECK(Structure::find(structure, drumsObject).at("group") == "");
	CHECK_THAT(f.fails("adm.setGroups", {{"groups", {"Dialog", "Dialog"}}}), ContainsSubstring("twice"));
	CHECK_THAT(f.fails("adm.setGroups", {{"groups", {"Dialog", ""}}}), ContainsSubstring("empty"));
	CHECK_THAT(f.fails("adm.set", {{"object", bassObject}, {"group", "Effects"}}), ContainsSubstring("group Effects"));

	// Removing objects frees their IDs, which the next objects take.
	f.call("adm.set", {{"object", bassObject}, {"objectId", 5}});
	structure = f.call("adm.remove", {{"objects", {bassObject, loose}}});
	CHECK(structure.at("objects").size() == 2);
	structure = f.call("adm.addObjects");
	CHECK(structure.at("objects").at(2).at("objectId") == 5); // the lowest free ID after the other items' inputs

	// Undo takes back the addition and the removal, redo makes them again.
	run(client, "history.undo");
	CHECK(f.call("adm.get").at("objects").size() == 2);
	run(client, "history.undo");
	CHECK(f.call("adm.get").at("objects").size() == 4);
	run(client, "history.redo");
	CHECK(f.call("adm.get").at("objects").size() == 2);
	run(client, "history.redo");
	CHECK(f.call("adm.get").at("objects").size() == 3);

	// The structure is saved with the project and loaded again.
	f.call("adm.set", {{"object", drumsObject}, {"group", "Music"}});
	const Json saved = f.call("adm.get");
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "adm.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.new");
	CHECK(f.call("adm.get").at("objects").empty());
	CHECK(f.call("adm.get").at("groups") == Json{"Dialog", "Music", "Effects", "Narration"});
	run(client, "project.load", {{"path", file}});
	CHECK(f.call("adm.get") == saved);

	// Removing a source track leaves the object without one, announces the structure, and undo gives both back.
	size_t removedChanges = 0;
	{
		const std::scoped_lock lock(mutex);
		removedChanges = admChanges.size();
	}
	run(client, "track.remove", {{"track", drums}});
	CHECK(Structure::find(f.call("adm.get"), drumsObject).at("track") == 0);
	CHECK(Structure::find(f.call("adm.get"), drumsObject).at("name") == "Drums");
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(admChanges.size() == removedChanges + 1);
		CHECK(Structure::find(admChanges.back(), drumsObject).at("track") == 0);
	}
	run(client, "history.undo");
	CHECK(Structure::find(f.call("adm.get"), drumsObject).at("track") == drums);
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(admChanges.size() == removedChanges + 2);
		CHECK(Structure::find(admChanges.back(), drumsObject).at("track") == drums);
	}

	// Objects are limited to 128, and IDs to 1 to 128.
	CHECK(!f.fails("adm.addObjects", {{"count", 0}}).empty());
	CHECK(!f.fails("adm.addObjects", {{"count", 129}}).empty());
	Structure full;
	full.track("audio", "Only");
	full.call("adm.addObjects", {{"count", 128}});
	CHECK_THAT(full.fails("adm.addObjects", Json::object()), ContainsSubstring("128"));
	CHECK_THAT(full.fails("adm.addBed", Json::object()), ContainsSubstring("object ID"));
}

TEST_CASE("a loaded ADM structure drops what can't be used", "[unit]")
{
	Engine engine;
	Client client{engine};
	const ObjectId first =
		run(client, "track.add", {{"type", "audio"}, {"name", "One"}}).at("track").at("id").get<ObjectId>();
	const ObjectId second =
		run(client, "track.add", {{"type", "audio"}, {"name", "Two"}}).at("track").at("id").get<ObjectId>();
	run(client, "adm.addObjects", {{"count", 2}});
	run(client, "adm.set", {{"object", Structure::idOf(run(client, "adm.get"), 1)}, {"track", first}});
	run(client, "adm.set", {{"object", Structure::idOf(run(client, "adm.get"), 2)}, {"track", second}});
	Json project = run(client, "project.get");
	Json& objects = project.at("adm").at("objects");
	objects.at(0)["track"] = 9999;   // no such track
	objects.at(1)["track"] = first;  // but a usable one
	objects.at(1)["group"] = "Nope"; // no such group
	objects.at(0)["objectId"] = 50;
	objects.at(1)["objectId"] = 50; // IDs twice
	objects.push_back(
		Json{{"id", 9999}, {"bed", true}, {"name", "Bad Bed"}, {"track", first}, {"group", ""}, {"objectId", 9999}});
	Json& trim = project.at("adm").at("trimDownmix");
	trim["stereoMode"] = "quad";
	trim["surround51Mode"] = "quad";
	trim.at("downmixes").at("stereoDirect")["automatic"] = "yes";
	trim.at("downmixes").at("stereoDirect")["surroundTrim"] = 3.0;
	trim.at("downmixes").at("surround512")["heightTrim"] = "loud";
	trim.at("downmixes").at("surround514")["overheadBalance"] = 2.0;
	trim.at("downmixes").at("surround71")["listenerBalance"] = 0.25;
	std::vector<std::string> warnings;
	const Project loaded = projectFromJson(project, &warnings);
	REQUIRE(loaded.adm.objects.size() == 3);
	CHECK(loaded.adm.objects.at(0).track == 0);
	CHECK(loaded.adm.objects.at(1).track == first);
	CHECK(loaded.adm.objects.at(1).group.empty());
	CHECK(loaded.adm.objects.at(2).track == 0); // first is the source of the object before it
	CHECK(loaded.adm.objects.at(0).objectId == 50);
	CHECK(loaded.adm.objects.at(1).objectId != 50);
	CHECK((loaded.adm.objects.at(1).objectId >= 1 && loaded.adm.objects.at(1).objectId <= 128));
	CHECK(loaded.adm.objects.at(2).objectId != 9999);
	CHECK((loaded.adm.objects.at(2).objectId >= 1 && loaded.adm.objects.at(2).objectId <= 128));
	CHECK(loaded.adm.objects.at(2).objectId != loaded.adm.objects.at(0).objectId);
	CHECK(loaded.adm.trimDownmix.stereoMode == "loro");
	CHECK(loaded.adm.trimDownmix.surround51Mode == "standard");
	CHECK(loaded.adm.trimDownmix.stereoDirect.automatic);
	CHECK(loaded.adm.trimDownmix.stereoDirect.surroundTrim == 0.0);
	CHECK(loaded.adm.trimDownmix.surround512.heightTrim == 0.0);
	CHECK(loaded.adm.trimDownmix.surround514.overheadBalance == 0.0);
	CHECK(loaded.adm.trimDownmix.surround71.listenerBalance == 0.25);
	CHECK(!warnings.empty());
}

TEST_CASE("the ADM renderer's trim and downmix settings are saved, announced and undone", "[integration]")
{
	Structure f;
	Client& client = f.client;
	const Json defaults = defaultTrimDownmix();
	CHECK(f.call("adm.get").at("trimDownmix") == defaults);

	std::mutex mutex;
	std::vector<Json> changes;
	const Listener listener(f.engine,
		[&](const Event& event)
		{
			if (event.name == "adm.changed")
			{
				const std::scoped_lock lock(mutex);
				changes.push_back(event.data);
			}
		});

	const Json settings = f.call("adm.setTrimDownmix",
							   {{"stereoMode", "ltrt"}, {"surround51Mode", "matrix"},
								   {"downmixes",
									   {{"stereoDirect",
											{{"automatic", false}, {"surroundTrim", -3.0}, {"heightTrim", -6.0},
												{"overheadBalance", 0.5}, {"listenerBalance", -0.25}}},
										   {"surround71", {{"heightTrim", -1.5}}}}}})
							  .at("trimDownmix");
	CHECK(settings.at("stereoMode") == "ltrt");
	CHECK(settings.at("surround51Mode") == "matrix");
	CHECK(settings.at("downmixes").at("stereoDirect") ==
		Json{{"automatic", false}, {"surroundTrim", -3.0}, {"heightTrim", -6.0}, {"overheadBalance", 0.5},
			{"listenerBalance", -0.25}});
	CHECK(settings.at("downmixes").at("surround71") ==
		Json{{"automatic", true}, {"surroundTrim", 0.0}, {"heightTrim", -1.5}, {"overheadBalance", 0.0},
			{"listenerBalance", 0.0}});
	CHECK(settings.at("downmixes").at("surround512") == automaticTrimBalance());
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(!changes.empty());
		CHECK(changes.back().at("trimDownmix") == settings);
	}

	// Refusals leave the settings as they were.
	const Json before = f.call("adm.get");
	CHECK(!f.fails("adm.setTrimDownmix", {{"downmixes", {{"surround512", {{"surroundTrim", 1.0}}}}}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"downmixes", {{"surround514", {{"heightTrim", -13.0}}}}}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"downmixes", {{"stereoDirect", {{"overheadBalance", 2.0}}}}}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"downmixes", {{"stereoDirect", {{"listenerBalance", -2.0}}}}}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"stereoMode", "quad"}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"surround51Mode", "quad"}}).empty());
	CHECK(!f.fails("adm.setTrimDownmix", {{"automatic", false}}).empty());
	CHECK(f.call("adm.get") == before);

	// Undo and redo, and saving and loading with the project.
	run(client, "history.undo");
	CHECK(f.call("adm.get").at("trimDownmix") == defaults);
	run(client, "history.redo");
	CHECK(f.call("adm.get").at("trimDownmix") == settings);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "trim.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.new");
	CHECK(f.call("adm.get").at("trimDownmix") == defaults);
	run(client, "project.load", {{"path", file}});
	CHECK(f.call("adm.get").at("trimDownmix") == settings);
}

TEST_CASE("automatic ADM object IDs leave room for each item's renderer inputs", "[integration]")
{
	Session session;
	Client& client = session.client;
	// The manual's example (pp. 843-844): a 7.1.2 group bed, four mono dialogue tracks and a stereo track, with no
	// object ID set by hand.
	const Json bedTrack = run(client, "track.add", {{"type", "group"}, {"name", "Bed 7.1.2"}, {"format", "7.1.2"}});
	run(client, "channel.set", {{"channel", bedTrack.at("channel").at("id")}, {"output", session.room}});
	std::vector<ObjectId> sources;
	for (int i = 1; i <= 4; ++i)
	{
		const Json track =
			run(client, "track.add", {{"type", "audio"}, {"name", "DIA " + std::to_string(i)}, {"channels", 1}});
		run(client, "channel.set", {{"channel", track.at("channel").at("id")}, {"output", session.room}});
		sources.push_back(track.at("track").at("id").get<ObjectId>());
	}
	const Json stereo = run(client, "track.add", {{"type", "audio"}, {"name", "Wide"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", stereo.at("channel").at("id")}, {"output", session.room}});
	sources.push_back(stereo.at("track").at("id").get<ObjectId>());

	Json structure = run(client, "adm.addBed", {{"name", "Main Bed"}});
	const ObjectId bed = structure.at("objects").at(0).at("id").get<ObjectId>();
	CHECK(structure.at("objects").at(0).at("objectId") == 1);
	structure = run(client, "adm.set", {{"object", bed}, {"track", bedTrack.at("track").at("id")}});
	CHECK(structure.at("objects").at(0).at("objectId") == 1); // the 7.1.2 bed takes inputs 1 to 10
	structure = run(client, "adm.createFromTracks", {{"tracks", sources}});
	REQUIRE(structure.at("objects").size() == 6);
	for (size_t i = 1; i <= 4; ++i)
		CHECK(structure.at("objects").at(i).at("objectId") == static_cast<int>(10 + i));
	CHECK(structure.at("objects").at(5).at("objectId") == 15); // the stereo object takes 15 and 16

	const fs::path path = session.dir.path() / "automatic.wav";
	const Json job =
		run(client, "adm.export", {{"path", path.u8string()}, {"structure", true}, {"start", 0}, {"end", 100}})
			.at("job");
	const Json done = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
	INFO(done.dump());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("result").at("channels") == 16);
	CHECK(done.at("result").at("objects") == 6);

	// A structure with two stereo sources gives them inputs 1 to 2 and 3 to 4.
	Structure f;
	const auto track = [&f](const std::string& name)
	{
		return f.call("track.add", {{"type", "audio"}, {"name", name}, {"channels", 2}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	};
	const Json created = f.call("adm.createFromTracks", {{"tracks", {track("Left"), track("Right")}}});
	CHECK(created.at("objects").at(0).at("objectId") == 1);
	CHECK(created.at("objects").at(1).at("objectId") == 3);
}

TEST_CASE("adm.set moves an ADM object's ID when a wider source no longer fits", "[integration]")
{
	Structure f;
	const auto track = [&f](const std::string& name, int channels)
	{
		return f.call("track.add", {{"type", "audio"}, {"name", name}, {"channels", channels}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	};
	const ObjectId mono = track("Mono", 1);
	const ObjectId stereo = track("Stereo", 2);
	const ObjectId otherStereo = track("Other", 2);
	Json structure = f.call("adm.addObjects", {{"count", 2}});
	const ObjectId first = structure.at("objects").at(0).at("id").get<ObjectId>();
	const ObjectId second = structure.at("objects").at(1).at("id").get<ObjectId>();
	structure = f.call("adm.set", {{"object", first}, {"track", mono}});
	CHECK(Structure::find(structure, first).at("objectId") == 1);
	structure = f.call("adm.set", {{"object", second}, {"track", stereo}});
	CHECK(Structure::find(structure, second).at("objectId") == 2); // inputs 2 and 3 fit
	// Widening the first no longer fits over the second at 2: it moves to the first free pair, inputs 4 and 5.
	structure = f.call("adm.set", {{"object", first}, {"track", otherStereo}});
	CHECK(Structure::find(structure, first).at("objectId") == 4);
	CHECK(Structure::find(structure, second).at("objectId") == 2);
}

TEST_CASE("adm.export limits the bed and objects together to 128 renderer inputs", "[integration]")
{
	Session session;
	Client& client = session.client;
	Json objects = Json::array();
	for (int i = 0; i < 62; ++i)
	{
		const ObjectId channel =
			run(client, "track.add", {{"type", "audio"}, {"name", "Object " + std::to_string(i)}, {"channels", 2}})
				.at("channel")
				.at("id")
				.get<ObjectId>();
		objects.push_back({{"channel", channel}});
	}
	const fs::path path = session.dir.path() / "too-many.wav";
	const std::string message = reject(
		client, {{"path", path.u8string()}, {"bed", session.bed}, {"objects", objects}, {"start", 0}, {"end", 100}});
	CHECK_THAT(message, ContainsSubstring("128"));
	CHECK(message.find("object ID 129") == std::string::npos);
	CHECK(!fs::exists(path));
}
