// SPDX-License-Identifier: GPL-3.0-or-later
// Serial mixdown queue rendering (#115, reference manual pp. 1490-1494).
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	struct Fixture
	{
		Fixture()
		{
			call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
			test::Audio audio;
			audio.channels = 2;
			for (int frame = 0; frame < 6000; ++frame)
			{
				audio.samples.push_back(static_cast<float>(frame % 127) / 256.0F);
				audio.samples.push_back(static_cast<float>(frame % 113) / 512.0F);
			}
			const auto file = folder.path() / "source.wav";
			test::writeWav(file, audio);
			const Json media = call("media.add", {{"path", file.u8string()}}).at("media").at("id");
			const Json clip = call("clip.add", {{"media", media}}).at("clip").at("id");
			const Json added = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
			track = added.at("track").at("id");
			channel = added.at("channel").at("id");
			call(
				"audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 6000}});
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

		Json settings(const std::string& name) const
		{
			return {{"folder", exports().u8string()}, {"name", name}, {"channels", Json::array({output})},
				{"start", 1000}, {"end", 3001}, {"sampleFormat", "float32"}};
		}
		void add(const Json& settings) { call("mixdown.queueAdd", {{"settings", settings}}); }
		Json entries() { return call("mixdown.queueGet").at("entries"); }
		std::filesystem::path exports() const { return folder.path() / "exports"; }
		Json wait(const Json& started, std::vector<Json>* progress = nullptr)
		{
			return test::waitForJob(client, started.at("job").at("id").get<uint64_t>(), progress);
		}

		test::TempDir folder;
		engine::Engine engine;
		engine::Client client{engine};
		Json output;
		Json track;
		Json channel;
	};

	std::vector<float> samples(const std::filesystem::path& path)
	{
		const auto reader = engine::AudioFileReader::open(path.u8string());
		std::vector<float> data(static_cast<size_t>(reader->info().frames * reader->info().channels));
		REQUIRE(reader->read(data.data(), static_cast<size_t>(reader->info().frames)) ==
			static_cast<size_t>(reader->info().frames));
		return data;
	}

	Json exported(Fixture& f, Json settings)
	{
		settings["folder"] = (f.folder.path() / "expected").u8string();
		const Json job = f.wait(f.call("mixdown.export", std::move(settings)));
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("files");
	}
}

TEST_CASE("the export queue renders entries serially with their settings and overall progress", "[integration]")
{
	Fixture f;
	Json first = f.settings("First");
	first["channelMode"] = "split";
	Json second = f.settings("Second");
	second.update({{"format", "flac"}, {"sampleFormat", "int16"}, {"sampleRate", 44100}, {"channelMode", "mono"},
		{"normalize", -6.0}, {"dither", true}});
	f.add(first);
	f.add(second);
	const Json expected = {exported(f, first), exported(f, second)};
	const Json before = f.entries();
	const Json revision = f.call("project.revision");
	const Json graph = f.call("graph.get");
	f.call("transport.play");
	const Json transport = f.call("transport.get");
	std::vector<Json> progress;
	const Json job = f.wait(f.call("mixdown.queueExport"), &progress);
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const Json entries = job.at("result").at("entries");
	REQUIRE(entries.size() == 2);
	for (size_t i = 0; i < entries.size(); ++i)
	{
		CHECK(entries[i].at("index") == i);
		const Json& files = entries[i].at("files");
		REQUIRE(files.size() == expected[i].size());
		for (size_t j = 0; j < files.size(); ++j)
			CHECK(samples(files[j].at("path").get<std::string>()) ==
				samples(expected[i][j].at("path").get<std::string>()));
	}
	CHECK(f.entries() == before);
	CHECK(f.call("project.revision") == revision);
	CHECK(f.call("graph.get") == graph);
	CHECK(f.call("transport.get") == transport);
	double previous = 0.0;
	bool secondStarted = false;
	bool firstReported = false;
	for (const Json& event : progress)
	{
		const double fraction = event.at("progress").get<double>();
		CHECK(fraction >= previous);
		CHECK(fraction <= 1.0);
		previous = fraction;
		const auto detail = event.at("detail").get<std::string>();
		if (detail.find("First") != std::string::npos)
		{
			CHECK(!secondStarted);
			CHECK(detail.find("1 remaining") != std::string::npos);
			firstReported = true;
		}
		if (detail.find("Second") != std::string::npos)
		{
			CHECK(firstReported);
			CHECK(detail.find("0 remaining") != std::string::npos);
			secondStarted = true;
		}
	}
	CHECK(firstReported);
	CHECK(secondStarted);
	CHECK(previous == 1.0);
}

TEST_CASE("a running export queue keeps its starting definitions and project audio", "[integration]")
{
	Fixture f;
	f.add(f.settings("First"));
	f.add(f.settings("Second"));
	const auto expected = samples(exported(f, f.settings("Expected"))[0].at("path").get<std::string>());
	const Json job = test::whileHeld(f.engine, f.client, "mixdown.queueExport", Json::object(),
		[&](uint64_t)
		{
			f.call("channel.set", {{"channel", f.channel}, {"volume", -80.0}});
			f.call("mixdown.queueClear");
			f.call("track.remove", {{"track", f.track}});
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	REQUIRE(job.at("result").at("entries").size() == 2);
	for (const Json& entry : job.at("result").at("entries"))
		CHECK(samples(entry.at("files")[0].at("path").get<std::string>()) == expected);
	CHECK(f.entries().empty());
}

TEST_CASE(
	"cancelling an export queue removes all its files and keeps definitions and existing outputs", "[integration]")
{
	Fixture f;
	const std::string conflicts = GENERATE("unique", "overwrite");
	const int cancelAt = GENERATE(1, 2, 3);
	std::filesystem::create_directories(f.exports());
	const test::Audio original{{0.25F, -0.5F}, 1, 48000};
	for (const std::string name : {"First", "Second"})
	{
		test::writeWav(f.exports() / (name + ".wav"), original);
		Json settings = f.settings(name);
		settings["conflicts"] = conflicts;
		f.add(settings);
	}
	const Json before = f.entries();
	const Json revision = f.call("project.revision");
	engine::Client controller(f.engine);
	bool cancelled = false;
	std::string error;
	f.engine.setJobProgressHook(
		[&](uint64_t id, const std::string& kind)
		{
			if (kind != "mixdown.queueExport" || cancelled)
				return;
			const auto status = controller.call("job.get", {{"job", id}});
			if (status.ok() &&
				(cancelAt == 3 ? status.value.at("job").at("progress") == 1.0
							   : status.value.at("job").at("detail").get<std::string>().find(
									 "Job " + std::to_string(cancelAt) + "/2") != std::string::npos))
			{
				error = controller.call("job.cancel", {{"job", id}}).error;
				cancelled = true;
			}
		});
	const Json job = f.wait(f.call("mixdown.queueExport"));
	f.engine.setJobProgressHook({});
	CHECK(cancelled);
	CHECK(error.empty());
	CHECK(job.at("state") == "cancelled");
	CHECK(f.entries() == before);
	CHECK(f.call("project.revision") == revision);
	CHECK(samples(f.exports() / "First.wav") == original.samples);
	CHECK(samples(f.exports() / "Second.wav") == original.samples);
	CHECK(std::distance(std::filesystem::directory_iterator(f.exports()), std::filesystem::directory_iterator{}) == 2);
}

TEST_CASE("a failed queue removes completed staging and preserves existing files and folders", "[integration]")
{
	Fixture f;
	const int failure = GENERATE(0, 1, 2);
	std::filesystem::create_directories(f.exports());
	const test::Audio original{{0.25F}, 1, 48000};
	test::writeWav(f.exports() / "First.wav", original);
	Json first = f.settings("First");
	first["conflicts"] = "overwrite";
	f.add(first);
	Json second = f.settings("Second");
	second["conflicts"] = "overwrite";
	if (failure == 1)
		std::filesystem::create_directory(f.exports() / "Second.wav");
	else if (failure == 0)
		second["folder"] = (f.exports() / "First.wav").u8string();
	else
		test::writeWav(f.exports() / "Second.wav", original);
	f.add(second);
	const Json before = f.entries();
	engine::Client controller(f.engine);
	bool removed = false;
	if (failure == 2)
		f.engine.setJobProgressHook(
			[&](uint64_t id, const std::string& kind)
			{
				if (kind != "mixdown.queueExport")
					return;
				const auto status = controller.call("job.get", {{"job", id}});
				if (status.ok() && status.value.at("job").at("progress") == 1.0)
				{
					std::error_code error;
					removed = std::filesystem::remove(f.exports() / "Second.wav.writing", error);
				}
			});
	const Json job = f.wait(f.call("mixdown.queueExport"));
	f.engine.setJobProgressHook({});
	INFO(job.dump());
	CHECK(job.at("state") == "failed");
	CHECK(f.entries() == before);
	CHECK(samples(f.exports() / "First.wav") == original.samples);
	CHECK(std::distance(std::filesystem::directory_iterator(f.exports()), std::filesystem::directory_iterator{}) ==
		(failure == 0 ? 1 : 2));
	if (failure == 1)
		CHECK(std::filesystem::is_directory(f.exports() / "Second.wav"));
	if (failure == 2)
	{
		CHECK(removed);
		CHECK(samples(f.exports() / "Second.wav") == original.samples);
	}
}

TEST_CASE("queue export preflights every entry before starting a job or writing files", "[integration]")
{
	Fixture f;
	CHECK(!f.client.call("mixdown.queueExport").ok());
	f.add(f.settings("Valid"));
	Json stale = f.settings("Stale");
	stale["channels"] = Json::array({f.channel});
	f.add(stale);
	f.call("track.remove", {{"track", f.track}});
	const auto result = f.client.call("mixdown.queueExport");
	CHECK(!result.ok());
	CHECK_THAT(result.error, ContainsSubstring("channel"));
	CHECK(f.call("job.list").at("jobs").empty());
	CHECK(!std::filesystem::exists(f.exports()));
}

TEST_CASE("queued sample ranges keep their time after the project sample rate changes", "[integration]")
{
	Fixture f;
	f.add(f.settings("Saved"));
	const Json before = f.entries();
	f.call("project.set", {{"sampleRate", 96000}});
	f.call("audio.setDevice", {{"sampleRate", 96000}, {"blockSize", 64}});
	Json settings = f.settings("Expected");
	settings.update({{"start", 2000}, {"end", 6002}, {"sampleRate", 48000}});
	const auto expected = samples(exported(f, settings)[0].at("path").get<std::string>());
	const Json job = f.wait(f.call("mixdown.queueExport"));
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(samples(job.at("result").at("entries")[0].at("files")[0].at("path").get<std::string>()) == expected);
	CHECK(f.entries() == before);
}

TEST_CASE("queue-wide filename conflicts stay unique or fail without overwriting", "[integration]")
{
	Fixture f;
	const int mode = GENERATE(0, 1, 2, 3);
	Json settings = f.settings("Same");
	settings["conflicts"] = (mode == 1 || mode == 2) ? "overwrite" : "unique";
	f.add(settings);
	settings["conflicts"] = (mode == 1 || mode == 3) ? "overwrite" : "unique";
	f.add(settings);
	const Json job = f.wait(f.call("mixdown.queueExport"));
	INFO(job.dump());
	if (mode == 1 || mode == 3)
	{
		CHECK(job.at("state") == "failed");
		CHECK(std::filesystem::directory_iterator(f.exports()) == std::filesystem::directory_iterator{});
	}
	else
	{
		REQUIRE(job.at("state") == "done");
		const Json& entries = job.at("result").at("entries");
		const auto first = entries[0].at("files")[0].at("path").get<std::string>();
		const auto second = entries[1].at("files")[0].at("path").get<std::string>();
		CHECK(first != second);
		CHECK(samples(first) == samples(second));
	}
}

TEST_CASE("rescaled queue ranges refuse overflow and collapsed ranges before starting", "[integration]")
{
	Fixture f;
	const bool collapsed = GENERATE(false, true);
	Json settings = f.settings("Range");
	settings["end"] = collapsed ? int64_t{1001} : (int64_t{1} << 48);
	f.add(settings);
	const int rate = collapsed ? 8000 : 96000;
	f.call("project.set", {{"sampleRate", rate}});
	f.call("audio.setDevice", {{"sampleRate", rate}});
	const auto result = f.client.call("mixdown.queueExport");
	CHECK(!result.ok());
	CHECK_THAT(result.error, ContainsSubstring("range"));
	CHECK(f.call("job.list").at("jobs").empty());
	CHECK(!std::filesystem::exists(f.exports()));
}

TEST_CASE("successful queue publication replaces existing files without leaving staging or backups", "[integration]")
{
	Fixture f;
	std::filesystem::create_directories(f.exports());
	const test::Audio original{{0.25F}, 1, 48000};
	for (const std::string name : {"First", "Second"})
	{
		test::writeWav(f.exports() / (name + ".wav"), original);
		Json settings = f.settings(name);
		settings["conflicts"] = "overwrite";
		f.add(settings);
	}
	const Json job = f.wait(f.call("mixdown.queueExport"));
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(samples(f.exports() / "First.wav").size() == 4002);
	CHECK(samples(f.exports() / "First.wav") == samples(f.exports() / "Second.wav"));
	CHECK(std::distance(std::filesystem::directory_iterator(f.exports()), std::filesystem::directory_iterator{}) == 2);
}

TEST_CASE("queue overwrite conflicts respect native filename aliases", "[integration]")
{
	Fixture f;
	const bool existing = GENERATE(false, true);
	const std::string upper = u8"\u00c4";
	const std::string lower = u8"\u00e4";
	std::filesystem::create_directories(f.exports());
	const auto first = f.exports() / std::filesystem::u8path(upper + ".wav");
	const auto second = f.exports() / std::filesystem::u8path(lower + ".wav");
	const test::Audio original{{0.25F}, 1, 48000};
	test::writeWav(first, original);
	const bool aliases = std::filesystem::exists(second);
	if (!existing)
		std::filesystem::remove(first);
	else if (!aliases)
		test::writeWav(second, original);
	for (const std::string& name : {upper, lower})
	{
		Json settings = f.settings(name);
		settings["conflicts"] = "overwrite";
		f.add(settings);
	}
	const Json job = f.wait(f.call("mixdown.queueExport"));
	INFO(job.dump());
	if (aliases)
	{
		CHECK(job.at("state") == "failed");
		if (existing)
			CHECK(samples(first) == original.samples);
		else
			CHECK(std::filesystem::directory_iterator(f.exports()) == std::filesystem::directory_iterator{});
	}
	else
	{
		REQUIRE(job.at("state") == "done");
		CHECK(samples(first).size() == 4002);
		CHECK(samples(first) == samples(second));
	}
}

TEST_CASE("queued ranges have the tails of events before them, as single exports do (#2860)", "[integration]")
{
	Fixture f;
	const Json slot =
		f.call("plugin.insert", {{"channel", f.channel}, {"plugin", "builtin:delay"}}).at("slot").at("id");
	test::waitForPlugin(f.client, slot);
	// The event plays frames 0 to 6000, and its first echo 24000 frames later.
	Json late = f.settings("Late");
	late.update({{"start", 25001}, {"end", 28000}});
	Json whole = f.settings("Whole");
	whole.update({{"start", 0}, {"end", 28000}});
	f.add(whole);
	f.add(late);
	const Json job = f.wait(f.call("mixdown.queueExport"));
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const std::vector<float> tail = samples(f.exports() / "Late.wav");
	const std::vector<float> all = samples(f.exports() / "Whole.wav");
	REQUIRE(all.size() == 56000);
	CHECK(tail == std::vector<float>(all.begin() + 50002, all.end()));
	CHECK(*std::max_element(tail.begin(), tail.end()) > 0.01F);
	CHECK(samples(exported(f, late).at(0).at("path").get<std::string>()) == tail);
}
