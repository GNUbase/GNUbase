// SPDX-License-Identifier: GPL-3.0-or-later
// Extensions of clips (#185, docs/features/extensions.md, reference manual pp. 703-709): the ARA test plugin, whose
// editor halves the audio's level each time it is shown, edits clips from its plugin host process.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_frames = 5000;

	test::Audio ramp(int channels)
	{
		test::Audio audio;
		audio.channels = channels;
		for (int64_t i = 0; i < g_frames * channels; ++i)
			audio.samples.push_back(static_cast<float>(i) / 16384.0F);
		return audio;
	}

	test::Audio times(test::Audio audio, float gain)
	{
		for (float& sample : audio.samples)
			sample *= gain;
		return audio;
	}

	struct App
	{
		App()
		{
			engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			engine.pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		// A command that starts a job: waits for the job and returns it.
		Json finished(const std::string& command, const Json& parameters)
		{
			return test::waitForJob(client, call(command, parameters).at("job").at("id").get<uint64_t>());
		}

		Json run(const std::string& command, const Json& parameters)
		{
			const Json done = finished(command, parameters);
			INFO(command << ": " << done.dump());
			REQUIRE(done.at("state") == "done");
			return done.at("result");
		}

		// Makes the test plugin of that name known and returns its id.
		std::string scan(const std::string& name, const std::string& format = "clap")
		{
			const std::filesystem::path file =
				std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / format / ("gnubase-test-" + name + "." + format);
			call("plugins.scan", {{"paths", Json::array({file.u8string()})}, {"timeout", 60000}});
			REQUIRE(test::waitForEvent(client, "plugins.scanned"));
			const Json known = call("plugins.get");
			for (const Json& plugin : known.at("plugins"))
				if (plugin.at("path") == file.u8string())
					return plugin.at("id").get<std::string>();
			FAIL("the scan didn't find " << file);
		}

		Json item(const std::string& list, int64_t id)
		{
			const Json project = call("project.get");
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			FAIL("no item " << id << " in " << list);
		}

		test::Audio played(int64_t clip)
		{
			const auto media = item("clips", clip).at("media").get<int64_t>();
			return test::readWav(std::filesystem::u8path(item("media", media).at("path").get<std::string>()));
		}

		// Opens the editor, in which the test plugin halves the level, and waits until that edit is done.
		void edit(int64_t clip)
		{
			call("extension.openEditor", {{"clip", clip}});
			const Json done = test::waitForEvent(client, "job.finished",
				[](const Json& event)
				{
					return event.at("job").at("kind") == "extension.edit";
				}).value_or(Json());
			INFO(done.dump());
			REQUIRE(!done.is_null());
			REQUIRE(done.at("job").at("state") == "done");
		}

		void close(int64_t clip)
		{
			call("extension.closeEditor", {{"clip", clip}});
			REQUIRE(test::waitForEvent(
				client, "extension.editorClosed", [clip](const Json& event) { return event.at("clip") == clip; }));
		}

		engine::Engine engine;
		engine::Client client{engine};
	};

	struct Song : App
	{
		explicit Song(int channels = 2) : audio(ramp(channels))
		{
			test::writeWav(dir.path() / "take.wav", audio);
			call("project.save", {{"path", project.u8string()}});
			track = call("track.add", {{"type", "audio"}}).at("track").at("id").get<int64_t>();
			const Json media = call("media.add",
				{{"path", (dir.path() / "take.wav").u8string()}, {"sampleRate", 48000}, {"channels", channels},
					{"length",
						g_frames}}).at("media");
			original = media.at("id").get<int64_t>();
			clip = call("clip.add", {{"media", original}}).at("clip").at("id").get<int64_t>();
			event = addEvent();
		}

		int64_t addEvent()
		{
			return call("audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", g_frames}})
				.at("event")
				.at("id")
				.get<int64_t>();
		}

		test::TempDir dir;
		std::filesystem::path project = dir.path() / "song.dawproject";
		test::Audio audio;
		int64_t track = 0;
		int64_t original = 0;
		int64_t clip = 0;
		int64_t event = 0;
	};

	bool same(const test::Audio& actual, const test::Audio& expected)
	{
		const test::AudioDiff diff = test::compareAudio(actual, expected, 0.0F);
		INFO(diff.report);
		CHECK(diff.equal);
		return diff.equal;
	}
}

TEST_CASE("a clip gets an extension, plays through it and loses it again", "[integration]")
{
	const std::string format = GENERATE("clap", "vst3");
	const int channels = GENERATE(1, 2);
	CAPTURE(format, channels);
	Song song(channels);
	const std::string plugin = song.scan("ara", format);
	song.run("clip.addProcess", {{"clip", song.clip}, {"type", "invertPhase"}});

	const Json result = song.run("extension.set", {{"event", song.event}, {"plugin", plugin}});
	CHECK(result.at("clip") == song.clip);
	const Json processes = song.item("clips", song.clip).at("processes");
	REQUIRE(processes.size() == 2);
	CHECK(processes.at(1).at("type") == "extension");
	const Json settings = processes.at(1).at("settings");
	CHECK(settings.at("plugin") == plugin);
	CHECK(settings.at("name") == "GNUbase Test ARA");
	CHECK(settings.at("state") != ""); // the plugin's edits as it starts
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));

	// Only the extension's own commands change the clip's processes now.
	CHECK_THAT(song.fails("clip.addProcess", {{"clip", song.clip}, {"type", "reverse"}}),
		ContainsSubstring("the clip has an extension"));
	CHECK_THAT(song.fails("clip.removeProcess", {{"clip", song.clip}, {"all", true}}),
		ContainsSubstring("the clip has an extension"));
	CHECK_THAT(song.fails("extension.set", {{"clip", song.clip}, {"plugin", plugin}}),
		ContainsSubstring("already has the extension GNUbase Test ARA"));

	song.run("extension.remove", {{"clip", song.clip}});
	CHECK(song.item("clips", song.clip).at("processes").size() == 1);
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));
	CHECK_THAT(song.fails("extension.remove", {{"clip", song.clip}}), ContainsSubstring("has no extension"));
	song.call("history.undo");
	CHECK(song.item("clips", song.clip).at("processes") == processes);
}

TEST_CASE("only a known plugin with ARA is an extension, and a shared clip asks which events get it", "[integration]")
{
	Song song;
	const std::string gain = song.scan("gain");
	CHECK_THAT(song.fails("extension.set", {{"clip", song.clip}, {"plugin", gain}}), ContainsSubstring("ARA"));
	CHECK_THAT(song.fails("extension.set", {{"clip", song.clip}, {"plugin", "clap:nobody"}}),
		ContainsSubstring("unknown plugin clap:nobody"));
	CHECK_THAT(song.fails("extension.openEditor", {{"clip", song.clip}}), ContainsSubstring("has no extension"));

	const std::string plugin = song.scan("ara");
	const int64_t other = song.addEvent();
	CHECK_THAT(song.fails("extension.set", {{"event", other}, {"plugin", plugin}}), ContainsSubstring("sharedCopies"));
	const Json result =
		song.run("extension.set", {{"event", other}, {"plugin", plugin}, {"sharedCopies", "newVersion"}});
	CHECK(result.at("clip") != song.clip);
	CHECK(song.item("audioEvents", other).at("clip") == result.at("clip"));
	CHECK(song.item("clips", song.clip).at("processes").empty());

	// A plugin that can't be started leaves the clip as it is.
	song.run("extension.remove", {{"event", other}});
	song.engine.pluginHosts().setExecutable(song.dir.path() / "no-such-pluginhost");
	CHECK(song.finished("extension.set", {{"clip", song.clip}, {"plugin", plugin}}).at("state") == "failed");
	CHECK(same(song.played(song.clip), song.audio));
}

TEST_CASE("edits in an extension's editor are rendered, undone, saved and made permanent", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	// The extension edits what the processes before it make.
	song.run("clip.addProcess", {{"clip", song.clip}, {"type", "invertPhase"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	const auto steps = song.call("history.get").at("steps").size();

	song.edit(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, -0.5F)));
	CHECK(song.call("history.get").at("steps").size() == steps + 1);
	// The editor stays open, and opening it again changes nothing.
	const Json editor = song.run("extension.openEditor", {{"event", song.event}});
	CHECK(editor.at("clip") == song.clip);
	CHECK(editor.at("width").get<int>() > 0);

	// The plugin gets the edits back that the undo restores: what it saves as it closes is no new edit.
	song.call("history.undo");
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));
	song.close(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));
	song.call("history.redo");
	CHECK(same(song.played(song.clip), times(song.audio, -0.5F)));

	song.edit(song.clip); // goes on from there
	CHECK(same(song.played(song.clip), times(song.audio, -0.25F)));
	song.close(song.clip);
	song.call("project.save");

	{
		App app;
		app.call("project.load", {{"path", song.project.u8string()}});
		CHECK(same(app.played(song.clip), times(song.audio, -0.25F)));
		// Without the plugin the clip plays its last rendering, but can't be edited.
		const Json failed = app.finished("extension.openEditor", {{"clip", song.clip}});
		CHECK(failed.at("state") == "failed");
		CHECK_THAT(failed.at("error").get<std::string>(), ContainsSubstring("GNUbase Test ARA isn't installed"));
		REQUIRE(app.scan("ara") == plugin);
		app.edit(song.clip);
		CHECK(same(app.played(song.clip), times(song.audio, -0.125F)));
		// Another project ends it.
		app.call("project.new");
		CHECK(test::waitForEvent(app.client, "extension.editorClosed"));
	}

	song.edit(song.clip);
	song.call("clip.makeProcessingPermanent", {{"clip", song.clip}});
	CHECK(test::waitForEvent(song.client, "extension.editorClosed"));
	CHECK(song.item("clips", song.clip).at("processes").empty());
	CHECK(same(song.played(song.clip), times(song.audio, -0.125F)));
	CHECK(same(test::readWav(song.dir.path() / "take.wav"), song.audio)); // the original file is never written
}
