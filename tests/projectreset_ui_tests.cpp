// SPDX-License-Identifier: GPL-3.0-or-later
// Ids start at 1 in every project, so another project's objects can have the ids of those selected in the one before
// (#2960): after project.reset nothing stays selected, and Delete changes nothing.
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/signaturetrack.h"
#include "ui/tempotrack.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	// Two project files whose objects have the same ids: the first with the name One, 100 bpm and 3/4 where the second
	// has Two, 90 bpm and 5/4, which tell when a view shows which.
	struct Songs
	{
		explicit Songs(test::UiApp& app) : app(app), display(app.appUi().showProject())
		{
			const auto id = [](const Json& result, const char* what)
			{ return result.at(what).at("id").get<uint64_t>(); };
			app.call("track.add", {{"type", "arranger"}});
			app.call("track.add", {{"type", "marker"}});
			app.call("track.add", {{"type", "tempo"}});
			app.call("track.add", {{"type", "signature"}});
			const Json audio = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
			audioTrack = id(audio, "track");
			audioChannel = id(audio, "channel");
			const Json midi = app.call("track.add", {{"type", "midi"}});
			midiTrack = id(midi, "track");
			const std::filesystem::path take = dir.path() / "take.wav";
			test::writeWav(take, {std::vector<float>(48000, 0.25F), 1, 48000});
			const uint64_t media = id(app.call("media.add", {{"path", take.u8string()}}), "media");
			const uint64_t clip = id(app.call("clip.add", {{"media", media}}), "clip");
			event =
				id(app.call("audioEvent.add", {{"track", audioTrack}, {"clip", clip}, {"position", 48000}}), "event");
			part = id(
				app.call("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", 4 * g_quarter}}), "part");
			lastChannel = id(app.call("track.add", {{"type", "audio"}}), "channel");
			const uint64_t arranged =
				id(app.call("arranger.add", {{"position", 0}, {"end", 4 * g_quarter}, {"name", "One"}}), "event");
			marker = id(app.call("marker.add", {{"position", 2 * g_quarter}, {"name", "One"}}), "marker");
			app.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 100.0}, {"ramp", false}});
			app.call("signature.add", {{"bar", 2}, {"numerator", 3}, {"denominator", 4}});
			app.call("track.set", {{"track", audioTrack}, {"name", "One"}});
			app.call("project.save", {{"path", file("One")}, {"embedMedia", false}});
			app.call("track.set", {{"track", audioTrack}, {"name", "Two"}});
			app.call("arranger.set", {{"event", arranged}, {"name", "Two"}});
			app.call("marker.set", {{"marker", marker}, {"name", "Two"}});
			app.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 90.0}, {"ramp", false}});
			app.call("signature.add", {{"bar", 2}, {"numerator", 5}, {"denominator", 4}});
			app.call("project.save", {{"path", file("Two")}, {"embedMedia", false}});
			open("One");
		}

		std::string file(const std::string& name) const { return (dir.path() / (name + ".dawproject")).u8string(); }

		// Opens a song and waits until every view in the project window shows it.
		void open(const std::string& name)
		{
			app.call("project.load", {{"path", file(name)}});
			const auto one = [&name](const std::string& found) { return found.find(name) != std::string::npos; };
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json& markers = display.project().at("markers");
					const Json labels = elements(app, ".marker-label");
					const Json arranger = elements(app, ".arranger-lane-event");
					return markers.size() == 1 && markers[0].at("name") == name && labels.size() == 1 &&
						one(labels[0].value("text", "")) && arranger.size() == 1 &&
						one(arranger[0].value("text", "")) && tempoShown(app.appUi().tempoLane()->curve(), name) &&
						signatureShown(app.appUi().signatureLane()->row(), name);
				}));
		}

		static bool tempoShown(const ui::TempoCurve& curve, const std::string& name)
		{
			const std::vector<time::TempoPoint>& points = curve.tempo().tempoTrack.points();
			return points.size() == 2 && points[1].bpm == (name == "One" ? 100.0 : 90.0);
		}

		static bool signatureShown(const ui::SignatureRow& row, const std::string& name)
		{
			const std::vector<time::SignatureChange> changes = row.time().signatures.changes();
			return changes.size() == 2 && changes[1].signature.numerator == (name == "One" ? 3 : 5);
		}

		// Delete changes nothing in the project just opened.
		void checkDelete()
		{
			const Json before = app.call("project.get");
			app.keys().run("edit.delete", Json::object(), app.main(), nullptr);
			app.shell().step(std::chrono::milliseconds(0));
			CHECK(app.call("project.get") == before);
			CHECK(app.call("history.get").at("steps").empty());
		}

		test::TempDir dir;
		test::UiApp& app;
		ui::EventDisplay& display;
		uint64_t audioTrack = 0;
		uint64_t audioChannel = 0;
		uint64_t midiTrack = 0;
		uint64_t lastChannel = 0; // of an audio track below them
		uint64_t event = 0;
		uint64_t part = 0;
		uint64_t marker = 0;
	};
}

TEST_CASE("opening another project selects none of its events, and no range on its tracks", "[ui]")
{
	test::UiApp app({1000, 600});
	Songs songs(app);

	songs.display.select({songs.event, songs.part});
	REQUIRE(songs.display.selection().size() == 2);
	songs.open("Two");
	CHECK(songs.display.selection().empty());
	songs.checkDelete();

	songs.display.setRange(ui::RangeSelection{48000, 72000, {songs.audioTrack, songs.midiTrack}});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(songs.display.range().has_value());
	songs.open("One");
	CHECK(!songs.display.range().has_value());
	songs.checkDelete();
}

TEST_CASE("opening another project selects none of its markers, arranger, tempo and time signature events", "[ui]")
{
	test::UiApp app({1000, 600});
	Songs songs(app);

	app.appUi().markerLines()->pick({songs.marker});
	REQUIRE(app.appUi().markerLines()->selection().size() == 1);
	songs.open("Two");
	CHECK(app.appUi().markerLines()->selection().empty());
	songs.checkDelete();

	app.ui().click(std::nullopt, {".arranger-lane-event", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(elements(app, ".arranger-lane-event.selected").size() == 1);
	songs.open("One");
	CHECK(elements(app, ".arranger-lane-event.selected").empty());
	songs.checkDelete();

	app.appUi().tempoLane()->curve().setSelection({4 * g_quarter});
	REQUIRE(app.appUi().tempoLane()->curve().selection().size() == 1);
	songs.open("Two");
	CHECK(app.appUi().tempoLane()->curve().selection().empty());
	songs.checkDelete();

	app.appUi().signatureLane()->row().setSelection({2});
	songs.open("One");
	CHECK(app.appUi().signatureLane()->row().selection().empty());
	songs.checkDelete();
}

TEST_CASE("opening another project selects nothing in the markers window and the tempo track editor", "[ui]")
{
	test::UiApp app({1000, 600});
	Songs songs(app);
	ui::MarkersWindow* markers = app.appUi().toggleMarkers();
	ui::TempoEditor* tempo = app.appUi().toggleTempoEditor();
	REQUIRE(markers != nullptr);
	REQUIRE(tempo != nullptr);
	const auto shows = [&](const std::string& name)
	{
		return app.waitUntil(
			[&]
			{
				return markers->markers().size() == 1 && markers->markers()[0].name == name &&
					Songs::tempoShown(*tempo->curve(), name) && Songs::signatureShown(*tempo->signatures(), name);
			});
	};
	REQUIRE(shows("One"));

	markers->setSelection({songs.marker});
	REQUIRE(markers->selection() == std::vector<uint64_t>{songs.marker});
	tempo->curve()->setSelection({4 * g_quarter});
	songs.open("Two");
	REQUIRE(shows("Two"));
	CHECK(markers->selection().empty());
	CHECK(tempo->curve()->selection().empty());

	tempo->signatures()->setSelection({2});
	songs.open("One");
	REQUIRE(shows("One"));
	CHECK(tempo->signatures()->selection().empty());
}

TEST_CASE("opening another project selects and locks none of its mixer channels", "[ui]")
{
	test::UiApp app({1000, 600});
	Songs songs(app);
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId window = app.appUi().mixerWindow(1);
	const auto strip = [](uint64_t channel) { return ".mixer-channel[channel=" + std::to_string(channel) + "]"; };
	const auto shows = [&](const std::string& name)
	{
		return app.waitUntil(
			[&]
			{
				const Json names = elements(app, strip(songs.audioChannel) + " .mixer-channel-name", window);
				return names.size() == 1 && names[0].dump().find(name) != std::string::npos;
			});
	};
	const auto click = [&](uint64_t channel, const std::vector<std::string>& modifiers)
	{
		app.ui().click(
			window, {strip(channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	REQUIRE(shows("One"));

	// The channel of the first project's audio track is locked and selected, which makes it the selection's anchor.
	app.call("mixer.set", {{"mixer", "window1"}, {"lockedLeft", {songs.audioChannel}}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".mixer-locked-zone .mixer-channel", window).size() == 1; }));
	click(songs.audioChannel, {});
	REQUIRE(elements(app, ".mixer-channel.selected", window).size() == 1);
	songs.open("Two");
	REQUIRE(shows("Two"));
	CHECK(elements(app, ".mixer-channel.selected", window).empty());
	CHECK(app.waitUntil([&] { return elements(app, ".mixer-locked-zone .mixer-channel", window).empty(); }));

	// Without an anchor, a Shift-click selects the channel alone, not a range from the old project's.
	click(songs.lastChannel, {"shift"});
	const Json selected = elements(app, ".mixer-channel.selected", window);
	REQUIRE(selected.size() == 1);
	CHECK(selected[0].at("attributes").at("channel") == std::to_string(songs.lastChannel));
}

TEST_CASE("opening another project selects none of its chord pads", "[ui]")
{
	test::UiApp app({1200, 700});
	Songs songs(app);
	app.keys().run("window.chordPads", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, ".chord-pad").size() == 12; }));
	app.ui().click(std::nullopt, {".chord-pad", 1, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(elements(app, ".chord-pad.selected").size() == 1);
	songs.open("Two");
	CHECK(app.waitUntil([&app] { return elements(app, ".chord-pad.selected").empty(); }));

	const Json before = app.call("chordPads.get");
	REQUIRE(!before.at("pads")[1].at("chord").get<std::string>().empty());
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("chordPads.get") == before);
}
