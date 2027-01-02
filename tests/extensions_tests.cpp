// SPDX-License-Identifier: GPL-3.0-or-later
// Extensions of clips (#185, docs/features/extensions.md, reference manual pp. 703-709): the ARA test plugin, whose
// editor halves the audio's level each time it is shown, edits clips from its plugin host process.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/time/tempomap.h"
#include "testutils/araplugin.h"
#include "testutils/editorframe.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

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
			const Json done = editEnded();
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
		}

		// Waits for the next edit to end and returns its job, not one that found nothing new, as when an editor closes.
		Json editEnded()
		{
			const Json done = test::waitForEvent(client, "job.finished",
				[](const Json& event)
				{
					const Json& job = event.at("job");
					return job.at("kind") == "extension.edit" &&
						(job.at("state") != "done" || job.at("result").contains("processes"));
				}).value_or(Json());
			REQUIRE(!done.is_null());
			return done.at("job");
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

	// Counts the editors that opened and closed.
	struct EditorCounts
	{
		explicit EditorCounts(engine::Engine& engine)
			: listener(engine,
				  [this](const engine::Event& event)
				  {
					  opened += event.name == "extension.editorOpened" ? 1 : 0;
					  closed += event.name == "extension.editorClosed" ? 1 : 0;
				  })
		{
		}

		std::atomic<int> opened{0};
		std::atomic<int> closed{0};
		engine::Listener listener; // last: it uses the counts
	};

	bool same(const test::Audio& actual, const test::Audio& expected)
	{
		const test::AudioDiff diff = test::compareAudio(actual, expected, 0.0F);
		INFO(diff.report);
		CHECK(diff.equal);
		return diff.equal;
	}

	test::AraObserved observedOf(Song& song, int64_t clip)
	{
		const Json processes = song.item("clips", clip).at("processes");
		REQUIRE(!processes.empty());
		const Json& settings = processes.at(0).at("settings");
		const std::vector<uint8_t> state =
			engine::fromBase64(settings.at("state").get<std::string>()).value_or(std::vector<uint8_t>());
		test::AraObserved observed;
		REQUIRE(test::readAraState(state, observed));
		return observed;
	}

	void waitForTransport(App& app, const std::function<bool(const Json&)>& matches)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		Json transport = app.call("transport.get");
		while (!matches(transport) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			transport = app.call("transport.get");
		}
		CHECK(matches(transport));
	}

	size_t editJobs(App& app)
	{
		size_t count = 0;
		const Json jobs = app.call("job.list").at("jobs");
		for (const Json& job : jobs)
			if (job.at("kind") == "extension.edit")
				++count;
		return count;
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
	CHECK(!settings.at("state").get_ref<const std::string&>().empty()); // the plugin's edits as it starts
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

TEST_CASE("an extension edits the whole clip after a length-changing process", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("clip.addProcess", {{"clip", song.clip}, {"type", "resample"}, {"settings", {{"difference", 100}}}});
	const test::Audio resampled = song.played(song.clip);
	REQUIRE(resampled.samples.size() == 2 * song.audio.samples.size());

	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	CHECK(same(song.played(song.clip), resampled));
	song.edit(song.clip);
	CHECK(same(song.played(song.clip), times(resampled, 0.5F)));
	song.run("extension.remove", {{"clip", song.clip}});
	CHECK(same(song.played(song.clip), resampled));
}

TEST_CASE("an extension after a plug-in effect's process opens its editor", "[integration]")
{
	Song song;
	const std::string gain = song.scan("gain");
	const std::string plugin = song.scan("ara");
	song.run("clip.addProcess",
		{{"clip", song.clip}, {"type", "plugin"}, {"settings", {{"plugin", gain}, {"name", "Test gain"}}}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, 0.5F)));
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

TEST_CASE("an extension's editor stays open though the closing of the one before it takes long", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	const EditorCounts editors(song.engine);

	// The plugins' thread is busy, so the first editor's plugin is still there when the next editor is asked for.
	std::promise<void> release;
	static_cast<void>(song.engine.pluginHosts().run([released = release.get_future().share()] { released.wait(); }));
	song.call("history.undo", {{"steps", 2}});
	CHECK(song.item("clips", song.clip).at("processes").empty());
	CHECK(editors.closed == 1);
	// Takes this closing's event, or close() below would see it and not wait for the next one.
	REQUIRE(test::waitForEvent(song.client, "extension.editorClosed"));
	song.call("history.redo", {{"steps", 2}});
	song.call("extension.openEditor", {{"clip", song.clip}});
	release.set_value();

	CHECK(song.editEnded().at("state") == "done");
	CHECK(same(song.played(song.clip), times(song.audio, 0.25F)));
	song.run("extension.openEditor", {{"clip", song.clip}}); // finds it open
	CHECK(editors.opened == 1);
	CHECK(editors.closed == 1);
	song.close(song.clip);
	song.call("project.get"); // the engine thread is done telling every listener
	CHECK(editors.closed == 2);
}

TEST_CASE("after its plugin crashed an extension's editor closes and opens again with the edits", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);

	const Json hosts = song.call("pluginhost.get").at("hosts");
	REQUIRE(hosts.size() == 1);
	REQUIRE(song.engine.pluginHosts().kill(hosts.at(0).at("process").get<uint32_t>()));
	REQUIRE(test::waitForEvent(song.client, "extension.editorClosed"));
	CHECK(same(song.played(song.clip), times(song.audio, 0.5F)));

	song.edit(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, 0.25F)));
}

TEST_CASE("edits that the plugin doesn't take open no editor and stay as they are", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});

	// As of a version of the plugin whose archives this one doesn't know: its state starts with the archive's id.
	Json processes = song.item("clips", song.clip).at("processes");
	Json& settings = processes.at(0).at("settings");
	std::vector<uint8_t> state =
		engine::fromBase64(settings.at("state").get<std::string>()).value_or(std::vector<uint8_t>());
	REQUIRE(!state.empty());
	state.front() ^= 1;
	settings["state"] = engine::toBase64(state);
	std::promise<std::string> applied;
	song.engine.post("clip.applyProcessing", {{"clip", song.clip}, {"processes", processes}},
		[&applied](const engine::Result& result) { applied.set_value(result.error); });
	REQUIRE(applied.get_future().get().empty());
	REQUIRE(song.item("clips", song.clip).at("processes") == processes);

	const Json failed = song.finished("extension.openEditor", {{"clip", song.clip}});
	CHECK(failed.at("state") == "failed");
	CHECK_THAT(failed.at("error").get<std::string>(), ContainsSubstring("doesn't take its edits"));
	song.call("extension.closeEditor", {{"clip", song.clip}});
	CHECK(song.item("clips", song.clip).at("processes") == processes);
}

TEST_CASE("a lock or a frozen track refuses an extension's edit, which the editor keeps", "[integration]")
{
	const bool frozen = GENERATE(false, true);
	CAPTURE(frozen);
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}}); // to freeze, which renders
	if (frozen)
		song.run("track.freeze", {{"tracks", {song.track}}, {"tail", 0}});
	else
		song.call("event.set", {{"events", {song.event}}, {"lock", true}});

	song.call("extension.openEditor", {{"clip", song.clip}});
	const Json refused = song.editEnded();
	CHECK(refused.at("state") == "failed");
	CHECK_THAT(refused.at("error").get<std::string>(), ContainsSubstring(frozen ? "frozen" : "locked"));
	CHECK(same(song.played(song.clip), song.audio));

	if (frozen)
		song.call("track.unfreeze", {{"tracks", {song.track}}});
	else
		song.call("event.set", {{"events", {song.event}}, {"lock", false}});
	song.close(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, 0.5F)));
}

TEST_CASE("an extension's edits during the job of an earlier one are the next job's", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	const auto steps = song.call("history.get").at("steps").size();

	test::HeldJob held(song.engine, "extension.edit");
	song.call("extension.openEditor", {{"clip", song.clip}});
	REQUIRE(held.waitUntilHeld()); // it has the first edit
	// The move to another host process closes the editor, and opening it again edits once more.
	song.call("pluginhost.setMode", {{"mode", "perInstance"}});
	REQUIRE(test::waitForEvent(song.client, "extension.editorClosed"));
	song.run("extension.openEditor", {{"clip", song.clip}});
	CHECK(same(song.played(song.clip), song.audio));
	REQUIRE(held.release());

	CHECK(song.editEnded().at("state") == "done");
	CHECK(song.editEnded().at("state") == "done");
	CHECK(same(song.played(song.clip), times(song.audio, 0.25F)));
	song.close(song.clip);
	CHECK(song.call("history.get").at("steps").size() == steps + 2);
}

TEST_CASE("an audio track's extension is that of all its events, also of later ones", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	const auto other = song.call("track.add", {{"type", "audio"}}).at("track").at("id").get<int64_t>();
	const Json place = {{"clip", song.clip}, {"position", 0}, {"offset", 0}, {"length", g_frames}};
	const auto addTo = [&](int64_t track)
	{
		Json parameters = place;
		parameters["track"] = track;
		return song.call("audioEvent.add", parameters).at("event").at("id").get<int64_t>();
	};
	const auto clipOf = [&](int64_t event) { return song.item("audioEvents", event).at("clip").get<int64_t>(); };
	const auto extended = [&](int64_t event)
	{
		const Json processes = song.item("clips", clipOf(event)).at("processes");
		return processes.size() == 1 && processes.at(0).at("type") == "extension" &&
			processes.at(0).at("settings").at("plugin") == plugin;
	};
	const auto steps = [&] { return song.call("history.get").at("steps").size(); };
	const int64_t elsewhere = addTo(other); // plays the same clip on a track without the extension
	const size_t before = steps();

	const Json track = song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}}).at("track");
	CHECK(track.at("extension") == Json{{"plugin", plugin}, {"name", "GNUbase Test ARA"}});
	CHECK(steps() == before + 1);
	CHECK(extended(song.event));
	CHECK(!extended(elsewhere));
	CHECK(clipOf(elsewhere) == song.clip);
	// Nobody edited it yet: it plays the file it played.
	CHECK(song.item("clips", clipOf(song.event)).at("media") == song.original);

	// An event that comes to the track later gets it in the same undo step.
	const int64_t later = addTo(song.track);
	CHECK(extended(later));
	CHECK(steps() == before + 2);
	CHECK(!extended(elsewhere));
	song.call("event.duplicate", {{"events", {elsewhere}}});
	CHECK(!extended(elsewhere));

	// Not for single events of the track.
	for (const char* command : {"extension.remove", "clip.makeProcessingPermanent"})
		CHECK_THAT(
			song.fails(command, {{"clip", clipOf(song.event)}}), ContainsSubstring("the extension is that of track"));
	CHECK_THAT(song.fails("extension.set", {{"event", song.event}, {"plugin", plugin}}),
		ContainsSubstring("the extension is that of track"));
	CHECK_THAT(song.fails("extension.setTrack", {{"track", song.track}, {"plugin", plugin}}),
		ContainsSubstring("already has the extension GNUbase Test ARA"));
	CHECK_THAT(song.fails("extension.setTrack", {{"track", other}}), ContainsSubstring("has no extension"));

	// Its editor edits the audio, and an undo back to no edits leaves none to save as the editor closes.
	const int64_t clip = clipOf(song.event);
	song.edit(clip);
	CHECK(same(song.played(clip), times(song.audio, 0.5F)));
	song.call("history.undo");
	const size_t undone = song.call("history.get").at("position").get<size_t>();
	song.close(clip);
	song.call("project.get");
	CHECK(song.call("history.get").at("position") == undone);
	CHECK(song.item("clips", clip).at("media") == song.original);
	song.call("history.redo");
	CHECK(same(song.played(clip), times(song.audio, 0.5F)));

	// Saved with the project.
	song.call("project.save");
	{
		App app;
		app.call("project.load", {{"path", song.project.u8string()}});
		CHECK(app.item("tracks", song.track).at("extension").at("plugin") == plugin);
		CHECK(same(app.played(clip), times(song.audio, 0.5F)));
	}

	// Removing it takes the edits away, from all events of the track.
	song.run("extension.setTrack", {{"track", song.track}});
	CHECK(song.item("tracks", song.track).at("extension").is_null());
	CHECK(!extended(song.event));
	CHECK(!extended(later));
	CHECK(same(song.played(clipOf(song.event)), song.audio));
	song.call("history.undo");
	CHECK(extended(song.event));
	CHECK(same(song.played(clip), times(song.audio, 0.5F)));
}

TEST_CASE("an undo to no edits in an editor that was opened again leaves nothing to save", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	song.edit(song.clip);
	song.close(song.clip);
	const Json edited = song.item("clips", song.clip);

	int undone = 1;
	SECTION("after the plugin's next edit")
	{
		song.edit(song.clip);
		undone = 2;
		song.call("history.undo", {{"steps", undone}});
	}
	SECTION("before the plugin is there")
	{
		std::promise<void> release;
		static_cast<void>(
			song.engine.pluginHosts().run([released = release.get_future().share()] { released.wait(); }));
		song.call("extension.openEditor", {{"clip", song.clip}});
		song.call("history.undo");
		release.set_value();
		REQUIRE(test::waitForEvent(song.client, "extension.editorOpened"));
	}
	const Json history = song.call("history.get");
	song.close(song.clip);
	CHECK(song.call("history.get") == history);
	CHECK(song.item("clips", song.clip).at("media") == song.original);
	song.call("history.redo", {{"steps", undone}});
	CHECK(same(song.played(song.clip), times(song.audio, undone == 2 ? 0.25F : 0.5F)));
	if (undone > 1)
		song.call("history.undo", {{"steps", undone - 1}});
	CHECK(song.item("clips", song.clip) == edited);
}

TEST_CASE("an event's own other extension stays when its track's is removed", "[integration]")
{
	Song song;
	const std::string own = song.scan("ara");
	const std::string plugin = song.scan("ara", "vst3");
	REQUIRE(own != plugin);
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	// It comes from another track, and a process before its extension would have to be rendered without that.
	const Json other = song.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const auto clip = song.call("clip.add", {{"media", song.original}}).at("clip").at("id").get<int64_t>();
	const Json event = song.call("audioEvent.add",
							   {{"track", other}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", g_frames}})
						   .at("event")
						   .at("id");
	song.run("clip.addProcess", {{"clip", clip}, {"type", "invertPhase"}});
	song.run("extension.set", {{"clip", clip}, {"plugin", own}});
	song.edit(clip);
	song.close(clip);
	song.call("event.move", {{"events", {event}}, {"track", song.track}});
	const Json before = song.item("clips", clip);
	REQUIRE(before.at("processes").at(1).at("settings").at("plugin") == own);

	song.run("extension.setTrack", {{"track", song.track}});
	CHECK(song.item("clips", clip) == before);
	CHECK(same(song.played(clip), times(song.audio, -0.5F)));
	CHECK(song.item("clips", song.clip).at("processes").empty());
}

TEST_CASE("an extension's editor opens over an area, moves, and becomes a window and back", "[integration]")
{
#if defined(_WIN32) || defined(__APPLE__)
	constexpr bool docks = true;
#else
	constexpr bool docks = false; // X11 needs the window the area is in: tests/editorframesx11_tests.cpp
#endif
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	Json area = {{"x", 100}, {"y", 200}, {"width", 640}, {"height", 320}};
	const Json editor = song.run("extension.openEditor", {{"clip", song.clip}, {"area", area}});
	CHECK(editor.at("docked") == docks);
	CHECK(editor.at("open") == true);
	const auto docked = [&] { return song.run("extension.openEditor", {{"clip", song.clip}}).at("docked"); };
	CHECK(docked() == docks);
	area["x"] = 300;
	song.call("extension.placeEditor", {{"clip", song.clip}, {"area", area}});
	CHECK(docked() == docks);
	song.call("extension.placeEditor", {{"clip", song.clip}});
	CHECK(docked() == false);
	song.call("extension.placeEditor", {{"clip", song.clip}, {"area", area}});
	CHECK(docked() == docks);
	song.close(song.clip);
	song.call("extension.placeEditor", {{"clip", song.clip}, {"area", area}}); // does nothing without an editor
	area["width"] = 0;
	song.fails("extension.placeEditor", {{"clip", song.clip}, {"area", area}});
}

TEST_CASE("a click into an extension's editor is announced", "[integration]")
{
	const test::FrameDesktop desktop;
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.run("extension.openEditor", {{"clip", song.clip}});
	const Json hosts = song.call("pluginhost.get").at("hosts");
	const auto host = std::find_if(hosts.begin(), hosts.end(),
		[&](const Json& each) { return desktop.move(each.at("process").get<uint32_t>(), 100, 200); });
#ifdef __APPLE__
	CHECK(host == hosts.end()); // a test can do nothing in another process's window
#else
	REQUIRE(host != hosts.end());
	REQUIRE(desktop.press(host->at("process").get<uint32_t>()));
	CHECK(test::waitForEvent(
		song.client, "extension.editorPressed", [&](const Json& event) { return event.at("clip") == song.clip; }));
#endif
}

TEST_CASE("the scale and window settings of an extension's editor are its plug-in's", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	CHECK(song.call("plugin.setEditorScale", {{"plugin", plugin}, {"scale", 1.5}}) ==
		Json{{"plugin", plugin}, {"scale", 1.5}});
	CHECK(song.call("settings.get", {{"key", "plugins.editorScale"}}).at("value") == Json{{plugin, 1.5}});
	CHECK(song.call("plugin.setAllowWindowResize", {{"plugin", plugin}, {"allow", true}}) ==
		Json{{"plugin", plugin}, {"allow", true}});
	CHECK(song.call("settings.get", {{"key", "plugins.allowWindowResize"}}).at("value") == Json{{plugin, true}});
	song.fails("plugin.setEditorScale", {{"scale", 1.5}});
	song.fails("plugin.setEditorScale", {{"plugin", plugin}, {"slot", 1}, {"scale", 1.5}});
	song.fails("plugin.setAllowWindowResize", {{"plugin", "gain"}, {"allow", true}});
}

TEST_CASE("opening an editor says when the extension went before the editor was there", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	const EditorCounts editors(song.engine);
	std::promise<void> release;
	static_cast<void>(song.engine.pluginHosts().run([released = release.get_future().share()] { released.wait(); }));
	const auto job = song.call("extension.openEditor", {{"clip", song.clip}}).at("job").at("id").get<uint64_t>();
	song.call("history.undo");
	release.set_value();
	const Json done = test::waitForJob(song.client, job);
	INFO(done.dump());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("result").at("open") == false);
	CHECK(editors.opened == 0);
}

TEST_CASE("an extension of a track keeps the processes before it, and its edits become permanent", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("clip.addProcess", {{"clip", song.clip}, {"type", "invertPhase"}});
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	REQUIRE(song.item("clips", song.clip).at("processes").size() == 2);
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));
	song.edit(song.clip);
	song.close(song.clip);
	CHECK(same(song.played(song.clip), times(song.audio, -0.5F)));

	song.run("extension.setTrack", {{"track", song.track}});
	CHECK(song.item("clips", song.clip).at("processes").size() == 1);
	CHECK(same(song.played(song.clip), times(song.audio, -1.0F)));
	song.call("history.undo");

	// A clip nobody edited only loses the extension.
	const auto plain = song.call("clip.add", {{"media", song.original}}).at("clip").at("id").get<int64_t>();
	song.call("audioEvent.add",
		{{"track", song.track}, {"clip", plain}, {"position", 9000}, {"offset", 0}, {"length", g_frames}});
	const Json made = song.call("extension.makeTrackPermanent", {{"track", song.track}});
	CHECK(made.at("track").at("extension").is_null());
	CHECK(song.item("clips", song.clip).at("processes").empty());
	CHECK(song.item("clips", song.clip).at("sourceMedia") == 0);
	CHECK(same(song.played(song.clip), times(song.audio, -0.5F)));
	CHECK(song.item("clips", plain).at("processes").empty());
	CHECK(song.item("clips", plain).at("media") == song.original);
	CHECK_THAT(song.fails("extension.makeTrackPermanent", {{"track", song.track}}), ContainsSubstring("no extension"));
	song.call("history.undo");
	CHECK(song.item("clips", song.clip).at("processes").size() == 2);
}

TEST_CASE("a track's extension keeps inserted silence and pasted audio of the processes before it", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	const auto process = [&](const std::string& operation, int start, int end)
	{
		song.run(
			"sampleEditor.process", {{"event", song.event}, {"operation", operation}, {"start", start}, {"end", end}});
	};
	process("copy", 3000, 3300);
	process("insertSilence", 200, 350);
	song.run("clip.addProcess",
		{{"clip", song.clip}, {"type", "envelope"},
			{"settings", {{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 275}, {"volume", -6.0}}}}}}});
	process("paste", 1000, 1100);
	const test::Audio processed = song.played(song.clip);
	REQUIRE(processed.frames() == g_frames + 150 + 200);

	// Another track's event plays the clip too, so the track's event gets a new version of it.
	const Json other = song.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const Json elsewhere =
		song.call("audioEvent.add",
				{{"track", other}, {"clip", song.clip}, {"position", 0}, {"offset", 0}, {"length", g_frames}})
			.at("event")
			.at("id");
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	const auto clip = song.item("audioEvents", song.event).at("clip").get<int64_t>();
	REQUIRE(clip != song.clip);
	const Json processes = song.item("clips", clip).at("processes");
	REQUIRE(processes.size() == 4);
	const Json silence = processes.at(1).at("settings").at("points").at(1).at("positionSilence");
	CHECK(silence.at("process") == processes.at(0).at("id"));
	CHECK(silence.at("offset") == 75);
	song.edit(clip); // renders all of them
	song.close(clip);
	CHECK(same(song.played(clip), times(processed, 0.5F)));

	SECTION("removed")
	{
		song.run("extension.setTrack", {{"track", song.track}});
		CHECK(song.item("clips", clip).at("processes").size() == 3);
		CHECK(same(song.played(clip), processed));
	}
	SECTION("made permanent")
	{
		// Only the track's clip uses the pasted file then.
		song.call("audioEvent.remove", {{"event", elsewhere}});
		song.call("pool.removeUnused");
		song.call("extension.makeTrackPermanent", {{"track", song.track}});
		song.call("project.save");
		App app;
		app.call("project.load", {{"path", song.project.u8string()}});
		CHECK(app.call("project.get").at("media").size() == 1);
		CHECK(same(app.played(clip), times(processed, 0.5F)));
	}
}

TEST_CASE("an event that leaves a track with an extension keeps it as its own", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	const Json other = song.call("track.add", {{"type", "audio"}}).at("track").at("id");
	song.edit(song.clip);
	song.close(song.clip);
	// A copy on the other track, whose clip the track's event plays too: only the copy's audio is bounced.
	const auto copy =
		song.call("audioEvent.add",
				{{"track", other}, {"clip", song.clip}, {"position", 0}, {"offset", 0}, {"length", g_frames}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const auto bounced = song.call("clip.makeProcessingPermanent", {{"event", copy}, {"sharedCopies", "newVersion"}})
							 .at("clip")
							 .get<int64_t>();
	CHECK(bounced != song.clip);
	CHECK(song.item("audioEvents", copy).at("clip") == bounced);
	CHECK(song.item("clips", bounced).at("processes").empty());
	CHECK(same(song.played(bounced), times(song.audio, 0.5F)));
	CHECK(song.item("clips", song.clip).at("processes").size() == 1);

	// The event itself, moved there, can lose the extension.
	song.call("event.move", {{"events", {song.event}}, {"track", other}});
	CHECK(song.item("clips", song.clip).at("processes").size() == 1);
	song.run("extension.remove", {{"event", song.event}});
	CHECK(same(song.played(song.clip), song.audio));
	// And gets the track's again when it comes back.
	song.call("event.move", {{"events", {song.event}}, {"track", song.track}});
	CHECK(song.item("clips", song.clip).at("processes").size() == 1);
}

TEST_CASE("only audio tracks have an extension, and locks and freezing refuse it", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	const Json midi = song.call("track.add", {{"type", "midi"}}).at("track").at("id");
	CHECK_THAT(
		song.fails("extension.setTrack", {{"track", midi}, {"plugin", plugin}}), ContainsSubstring("audio tracks"));
	const std::string gain = song.scan("gain");
	CHECK_THAT(song.fails("extension.setTrack", {{"track", song.track}, {"plugin", gain}}), ContainsSubstring("ARA"));
	song.call("event.set", {{"events", {song.event}}, {"lock", true}});
	CHECK_THAT(
		song.fails("extension.setTrack", {{"track", song.track}, {"plugin", plugin}}), ContainsSubstring("locked"));
	CHECK(song.item("tracks", song.track).at("extension").is_null());

	// The events of audio parts are ignored.
	song.call("event.set", {{"events", {song.event}}, {"lock", false}});
	song.call("event.toPart", {{"events", {song.event}}});
	song.run("extension.setTrack", {{"track", song.track}, {"plugin", plugin}});
	CHECK(song.item("clips", song.clip).at("processes").empty());
}

TEST_CASE("an extension's editor gets the project's musical context and its changes", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("project.set", {{"tempo", 90.0}, {"rootKey", "D"}});
	song.call("signature.add", {{"bar", 2}, {"numerator", 3}, {"denominator", 4}});
	song.call("chord.add", {{"position", 0}, {"chord", "Cmaj7"}});
	song.call("chord.add", {{"position", 2 * time::g_ticksPerQuarter}, {"chord", "G/B"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);

	test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.updates == 1);
	CHECK(observed.tempoCount == 2);
	CHECK(observed.tempoFirstSeconds == 0.0);
	CHECK(observed.tempoFirstQuarters == 0.0);
	CHECK(observed.tempoLastSeconds == Catch::Approx(60.0 / 90.0));
	CHECK(observed.tempoLastQuarters == 1.0);
	CHECK(observed.barCount == 2);
	CHECK(observed.barFirstNumerator == 4);
	CHECK(observed.barFirstDenominator == 4);
	CHECK(observed.barFirstQuarters == 0.0);
	CHECK(observed.barLastNumerator == 3);
	CHECK(observed.barLastDenominator == 4);
	CHECK(observed.barLastQuarters == 8.0);
	CHECK(observed.keyCount == 1);
	CHECK(observed.keyFirstRoot == 2); // D major
	CHECK(observed.keyFirstQuarters == 0.0);
	CHECK(observed.keyFirstIntervals[0] == 0xFF);
	CHECK(observed.keyFirstIntervals[2] == 0xFF);
	CHECK(observed.keyFirstIntervals[1] == 0x00);
	CHECK(observed.chordCount == 2);
	CHECK(observed.chordFirstName == "Cmaj7");
	CHECK(observed.chordFirstRoot == 0);
	CHECK(observed.chordFirstBass == 0);
	CHECK(observed.chordFirstQuarters == 0.0);
	CHECK(observed.chordFirstIntervals[0] == 0xFF);
	CHECK(observed.chordFirstIntervals[4] == 0xFF);
	CHECK(observed.chordFirstIntervals[7] == 0xFF);
	CHECK(observed.chordFirstIntervals[11] == 0xFF);
	CHECK(observed.chordFirstIntervals[1] == 0x00);
	CHECK(observed.chordLastName == "G/B");
	CHECK(observed.chordLastRoot == 1);
	CHECK(observed.chordLastBass == 5);
	CHECK(observed.chordLastQuarters == 2.0);
	CHECK(observed.concertPitch == 440.0f);

	// A change of the musical context reaches the open editor, but what the plugin reports about it is no edit.
	waitForTransport(song, [](const Json& transport) { return transport.at("playing") == true; });
	const size_t steps = song.call("history.get").at("steps").size();
	const size_t edits = editJobs(song);
	song.call("project.set", {{"tempo", 120.0}});
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.call("extension.update");
	CHECK(editJobs(song) == edits);
	CHECK(song.call("history.get").at("steps").size() == steps + 1);

	// Closing the editor saves what the plugin saw: the new content.
	song.close(song.clip);
	observed = observedOf(song, song.clip);
	CHECK(observed.updates == 2);
	CHECK(observed.tempoLastSeconds == Catch::Approx(0.5));
	CHECK(observed.chordLastName == "G/B");
}

TEST_CASE("an extension's editor asks the host to control playback", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("chord.add", {{"position", 0}, {"chord", "C"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.call("extension.openEditor", {{"clip", song.clip}});
	waitForTransport(song,
		[](const Json& transport)
		{
			return transport.at("playing") == true && transport.at("cycle") == true && transport.at("left") == 48000 &&
				transport.at("right") == 144000 && transport.at("position").get<int64_t>() >= 72000;
		});
	const Json playing = song.call("transport.get");
	CHECK(playing.at("playing") == true);
	CHECK(playing.at("cycle") == true);
	CHECK(playing.at("left") == 48000);
	CHECK(playing.at("right") == 144000);
	CHECK(playing.at("position").get<int64_t>() >= 72000);

	// A change of the musical context in the open editor stops playback and turns its cycle off.
	song.call("project.set", {{"tempo", 100.0}});
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.close(song.clip);
}

TEST_CASE("extension playback clamps a cycle range that starts before the project", "[integration]")
{
	Song song;
	std::promise<std::string> done;
	song.engine.post("extension.playback", {{"action", "setCycleRange"}, {"seconds", -2.0}, {"duration", 4.0}},
		[&done](const engine::Result& result) { done.set_value(result.error); });
	CHECK(done.get_future().get().empty());
	const Json transport = song.call("transport.get");
	CHECK(transport.at("left") == 0);
	CHECK(transport.at("right") == 96000);
}

TEST_CASE("an extension's editor sees the clip where its event plays", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	const time::Ticks bar3 = 8 * time::g_ticksPerQuarter;
	const time::Ticks bar5 = 16 * time::g_ticksPerQuarter;
	const time::Samples offset = 1200;
	song.call("project.set", {{"tempoTrackActive", true}});
	song.call("tempo.add", {{"position", bar3}, {"bpm", 60.0}, {"ramp", false}});
	song.call("chord.add", {{"position", bar3}, {"chord", "G"}});
	song.call("audioEvent.set",
		{{"event", song.event}, {"position", bar3}, {"offset", offset}, {"length", g_frames - offset}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	const Json opened = song.run("extension.openEditor", {{"event", song.event}});
	CHECK(opened.at("open") == true);
	const Json done = song.editEnded();
	REQUIRE(done.at("state") == "done");

	const double offsetSeconds = static_cast<double>(offset) / 48000.0;
	const double start = 4.0 - offsetSeconds;
	test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.tempoCount == 3);
	CHECK(observed.tempoFirstSeconds == Catch::Approx(-start));
	CHECK(observed.tempoFirstQuarters == 0.0);
	CHECK(observed.tempoLastSeconds == Catch::Approx(1.0 + offsetSeconds));
	CHECK(observed.tempoLastQuarters == 9.0);
	CHECK(observed.barCount == 1);
	CHECK(observed.chordCount == 2);
	CHECK(observed.chordFirstName == "X");
	CHECK(observed.chordFirstQuarters == 0.0);
	CHECK(observed.chordFirstIntervals == std::array<uint8_t, 12>{});
	CHECK(observed.chordLastName == "G");
	CHECK(observed.chordLastQuarters == 8.0);

	const auto near = [](int64_t actual, double expected)
	{ return std::abs(static_cast<double>(actual) - expected) <= 1.0; };
	waitForTransport(song,
		[&](const Json& transport)
		{
			return transport.at("playing") == true && transport.at("cycle") == true &&
				near(transport.at("left").get<int64_t>(), (start + 1.0) * 48000.0) &&
				near(transport.at("right").get<int64_t>(), (start + 3.0) * 48000.0) &&
				transport.at("position").get<int64_t>() >= static_cast<int64_t>((start + 1.5) * 48000.0) - 1;
		});

	// Moving the event gives the open editor's plugin the content at its new place, as no edit.
	const size_t edits = editJobs(song);
	song.call("audioEvent.set", {{"event", song.event}, {"position", bar5}});
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.call("extension.update");
	CHECK(editJobs(song) == edits);
	song.close(song.clip);
	const double moved = 12.0 - offsetSeconds;
	observed = observedOf(song, song.clip);
	CHECK(observed.updates == 2);
	CHECK(observed.tempoFirstSeconds == Catch::Approx(-moved));
}

TEST_CASE("an extension's editor moves to another event of the same clip", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("chord.add", {{"position", 0}, {"chord", "C"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	const time::Ticks bar3 = 8 * time::g_ticksPerQuarter;
	const int64_t later =
		song.call("audioEvent.add",
				{{"track", song.track}, {"clip", song.clip}, {"position", bar3}, {"offset", 0}, {"length", g_frames}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const Json opened = song.run("extension.openEditor", {{"event", song.event}});
	CHECK(opened.at("open") == true);
	const Json edited = song.editEnded();
	REQUIRE(edited.at("state") == "done");
	waitForTransport(song, [](const Json& transport) { return transport.at("playing") == true; });

	// Opening it again for the event at bar 3 gives the open editor's plugin the content there.
	const Json moved = song.run("extension.openEditor", {{"event", later}});
	CHECK(moved.at("open") == true);
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.close(song.clip);
	const test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.updates == 2);
	CHECK(observed.tempoFirstSeconds == Catch::Approx(-4.0));
}

TEST_CASE("an extension's editor gets the tempo after the last tempo point", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("project.set", {{"tempoTrackActive", true}});
	song.call("tempo.add", {{"position", 16 * time::g_ticksPerQuarter}, {"bpm", 90.0}, {"ramp", false}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	const test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.tempoCount == 3);
	CHECK(observed.tempoFirstSeconds == 0.0);
	CHECK(observed.tempoFirstQuarters == 0.0);
	CHECK(observed.tempoLastQuarters == 17.0);
	CHECK(observed.tempoLastSeconds == Catch::Approx(8.0 + (60.0 / 90.0)));
	song.close(song.clip);

	Song ramp;
	const std::string rampPlugin = ramp.scan("ara");
	ramp.call("project.set", {{"tempoTrackActive", true}});
	ramp.call("tempo.add", {{"position", 4 * time::g_ticksPerQuarter}, {"bpm", 60.0}, {"ramp", true}});
	ramp.run("extension.set", {{"clip", ramp.clip}, {"plugin", rampPlugin}});
	ramp.edit(ramp.clip);
	const time::TempoMap map({{0, 120.0, false}, {4 * time::g_ticksPerQuarter, 60.0, true}});
	const test::AraObserved ramped = observedOf(ramp, ramp.clip);
	CHECK(ramped.tempoCount == 6);
	CHECK(ramped.tempoFirstSeconds == 0.0);
	CHECK(ramped.tempoLastQuarters == 5.0);
	CHECK(ramped.tempoLastSeconds == Catch::Approx(map.toSecondsExact(5.0 * time::g_ticksPerQuarter)));
	ramp.close(ramp.clip);
}

TEST_CASE("an extension's editor gets the chord track's chords as the project plays them", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("chord.add", {{"position", 2 * time::g_ticksPerQuarter}, {"chord", "C/E"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.chordCount == 2);
	CHECK(observed.chordFirstName == "X");
	CHECK(observed.chordFirstQuarters == 0.0);
	CHECK(observed.chordFirstIntervals == std::array<uint8_t, 12>{});
	CHECK(observed.chordLastName == "C/E");
	CHECK(observed.chordLastQuarters == 2.0);
	song.close(song.clip);

	Song shifted;
	const std::string shiftedPlugin = shifted.scan("ara");
	shifted.call("chord.add", {{"position", 0}, {"chord", "C"}});
	shifted.call("chord.add", {{"position", time::g_ticksPerQuarter}, {"chord", "G"}});
	shifted.call("chord.add", {{"position", 2 * time::g_ticksPerQuarter}, {"chord", "Am"}});
	shifted.call("chord.setTrack", {{"shiftChords", -time::g_ticksPerQuarter}});
	shifted.run("extension.set", {{"clip", shifted.clip}, {"plugin", shiftedPlugin}});
	shifted.edit(shifted.clip);
	observed = observedOf(shifted, shifted.clip);
	CHECK(observed.chordCount == 2);
	CHECK(observed.chordFirstName == "G");
	CHECK(observed.chordFirstQuarters == 0.0);
	CHECK(observed.chordLastName == "Am");
	CHECK(observed.chordLastQuarters == 1.0);
	shifted.close(shifted.clip);

	Song muted;
	const std::string mutedPlugin = muted.scan("ara");
	muted.call("chord.add", {{"position", 0}, {"chord", "C"}});
	muted.call("chord.setTrack", {{"mute", true}});
	muted.run("extension.set", {{"clip", muted.clip}, {"plugin", mutedPlugin}});
	muted.edit(muted.clip);
	observed = observedOf(muted, muted.clip);
	CHECK(observed.chordCount == 0);
	muted.close(muted.clip);
}

TEST_CASE("new musical content is no edit of the audio", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("project.set", {{"tempo", 90.0}});
	song.call("chord.add", {{"position", 0}, {"chord", "C"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	waitForTransport(song, [](const Json& transport) { return transport.at("playing") == true; });
	const size_t steps = song.call("history.get").at("steps").size();
	const size_t edits = editJobs(song);
	song.call("project.set", {{"tempo", 120.0}});
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.call("extension.update");
	CHECK(editJobs(song) == edits);
	CHECK(song.call("history.get").at("steps").size() == steps + 1);

	const size_t position = song.call("history.get").at("position").get<size_t>();
	song.call("history.undo");
	CHECK(song.call("history.get").at("position") == position - 1);
	song.call("history.redo");
	CHECK(song.call("history.get").at("position") == position);
	song.close(song.clip);
}

TEST_CASE("restoring edits gives the editor's plugin the current musical content", "[integration]")
{
	Song song;
	const std::string plugin = song.scan("ara");
	song.call("project.set", {{"tempo", 90.0}});
	song.call("chord.add", {{"position", 0}, {"chord", "C"}});
	song.run("extension.set", {{"clip", song.clip}, {"plugin", plugin}});
	song.edit(song.clip);
	song.close(song.clip);
	song.call("project.set", {{"tempo", 120.0}});

	// Opening the editor again restores the edits' archive, which has the old content; load gives the plugin the
	// current content after it, which its next edit saves.
	song.call("extension.openEditor", {{"clip", song.clip}});
	const Json done = song.editEnded();
	REQUIRE(done.at("state") == "done");
	const test::AraObserved observed = observedOf(song, song.clip);
	CHECK(observed.updates == 2);
	CHECK(observed.tempoLastSeconds == Catch::Approx(0.5));

	// Undoing that edit restores the old archive too, while the current content is still 120; load gives it again,
	// so the plugin sees the change and stops the playback its editor started.
	waitForTransport(song, [](const Json& transport) { return transport.at("playing") == true; });
	const size_t edits = editJobs(song);
	song.call("history.undo");
	waitForTransport(
		song, [](const Json& transport) { return transport.at("playing") == false && transport.at("cycle") == false; });
	song.call("extension.update");
	CHECK(editJobs(song) == edits);
	song.close(song.clip);
}

namespace
{
	// Three clips of files of their own, one after the other on a track, each with the extension.
	struct Takes : Song
	{
		Takes() : plugin(scan("ara"))
		{
			clips = {clip};
			events = {event};
			for (int i = 1; i < 3; ++i)
			{
				const std::filesystem::path file = dir.path() / ("take" + std::to_string(i) + ".wav");
				test::writeWav(file, audioOf(i));
				const Json media = call("media.add",
					{{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", g_frames}});
				clips.push_back(
					call("clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id").get<int64_t>());
				events.push_back(call("audioEvent.add",
					{{"track", track}, {"clip", clips.back()}, {"position", i * time::g_ticksPerQuarter}, {"offset", 0},
						{"length", g_frames}})
						.at("event")
						.at("id")
						.get<int64_t>());
			}
			for (const int64_t each : clips)
				run("extension.set", {{"clip", each}, {"plugin", plugin}});
		}

		test::Audio audioOf(int i) const { return times(audio, 1.0F + static_cast<float>(i)); }

		void checkLevels(const std::vector<float>& gains)
		{
			for (size_t i = 0; i < gains.size(); ++i)
			{
				CAPTURE(i);
				CHECK(same(played(clips.at(i)), times(audioOf(static_cast<int>(i)), gains[i])));
			}
		}

		std::string plugin;
		std::vector<int64_t> clips;
		std::vector<int64_t> events;
	};
}

TEST_CASE("an extension's editor edits several clips together as one undo step", "[integration]")
{
	Takes takes;
	const auto steps = takes.call("history.get").at("steps").size();
	const Json opened = takes.run("extension.openEditor",
		{{"event", takes.events[0]}, {"events", {takes.events[1], takes.events[2], takes.events[1]}}});
	CHECK(opened.at("clip") == takes.clips[0]);
	CHECK(opened.at("clips") == Json(takes.clips));
	// The test plugin edits the first two files.
	const Json done = takes.editEnded();
	INFO(done.dump());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("result").at("clips").size() == 2);
	takes.checkLevels({0.5F, 0.5F, 1.0F});
	CHECK(takes.call("history.get").at("steps").size() == steps + 1);

	// Undo and redo give the plugin the edits of both back, so that closing the editor finds nothing new.
	takes.call("history.undo");
	takes.checkLevels({1.0F, 1.0F, 1.0F});
	takes.call("history.redo");
	takes.call("history.undo");
	takes.close(takes.clips[0]);
	takes.checkLevels({1.0F, 1.0F, 1.0F});
	takes.call("history.redo");
	takes.checkLevels({0.5F, 0.5F, 1.0F});

	// The edits are each clip's own: another editor has them too, alone or with others in another order.
	const EditorCounts editors(takes.engine);
	const auto closed = [&editors](int count)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (editors.closed < count && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return editors.closed == count;
	};
	takes.edit(takes.clips[1]);
	takes.checkLevels({0.5F, 0.25F, 1.0F});
	const Json other =
		takes.run("extension.openEditor", {{"event", takes.events[2]}, {"events", {takes.events[1], takes.events[0]}}});
	CHECK(other.at("clip") == takes.clips[2]);
	REQUIRE(takes.editEnded().at("state") == "done");
	takes.checkLevels({0.5F, 0.125F, 0.5F});

	// It closes as soon as one of its clips loses the extension.
	CHECK(closed(1)); // the one before it
	takes.run("extension.remove", {{"clip", takes.clips[0]}});
	CHECK(closed(2));
	CHECK_THAT(takes.fails("extension.openEditor", {{"event", takes.events[1]}, {"events", {takes.events[0]}}}),
		ContainsSubstring("doesn't have the extension"));
}

TEST_CASE("an extension's editor hears where the transport is, and its previews are heard", "[integration]")
{
	Takes takes;
	takes.call("channel.set", {{"channel", takes.item("tracks", takes.track).at("channel")}, {"mute", true}});
	// Waits until a block plays the level, which the test plugin says what it got with.
	const auto heard = [&](float level)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto position = takes.call("audio.get").at("position").get<int64_t>();
			if (position > 64)
			{
				const Json samples =
					takes.call("audio.capture", {{"channel", 1}, {"start", position - 64}, {"frames", 64}})
						.at("samples");
				if (std::any_of(samples.begin(), samples.end(),
						[level](const Json& sample) { return std::abs(sample.get<float>() - level) < 1e-4F; }))
					return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return false;
	};
	// Stopped: what the plugin plays as the user edits, here the gain it set last. The editor is open before the device
	// runs, and stays open while that gets another block size, each time with a new capture.
	takes.run("extension.openEditor", {{"event", takes.events[0]}, {"events", {takes.events[1]}}});
	REQUIRE(takes.editEnded().at("state") == "done");
	takes.call("audio.setDevice", {{"blockSize", 512}, {"inputChannels", 0}, {"captureSeconds", 120}});
	takes.call("audio.start");
	CHECK(heard(0.5F));
	takes.call("audio.setDevice", {{"blockSize", 1024}, {"inputChannels", 0}, {"captureSeconds", 120}});
	CHECK(heard(0.5F));

	// Playing around the second clip, at its place in the project, whatever the clip's file plays.
	takes.call("transport.set", {{"cycle", true}, {"left", 24000}, {"right", 24000 + g_frames}});
	takes.call("transport.locate", {{"position", 24000}});
	takes.call("transport.play");
	CHECK(heard(0.25F));
	takes.call("transport.set", {{"left", 0}, {"right", g_frames}});
	takes.call("transport.locate", {{"position", 0}});
	CHECK(heard(0.125F));
	// A clip that moves takes its place in the editor along.
	takes.call("audioEvent.set", {{"event", takes.events[1]}, {"position", 0}});
	CHECK(heard(0.375F));
	takes.call("transport.stop");
	CHECK(heard(0.5F));
	takes.close(takes.clips[0]);
	CHECK(heard(0.0F));
}
