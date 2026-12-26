// SPDX-License-Identifier: GPL-3.0-or-later
// Ableton Link (#1853, docs/features/link.md): the project's tempo, the beats and the transport's start and stop shared
// with peers. All but the last test use a network in memory (testutils/fakelink.h).
#include "engine/audio/linksync.h"
#include "engine/audio/transport.h"
#include "engine/engine.h"
#include "testutils/fakelink.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using gnubase::HostTime;
using gnubase::test::FakeLinkNetwork;
using gnubase::time::Samples;
using gnubase::time::SignatureMap;
using gnubase::time::TempoMap;

namespace
{
	constexpr uint32_t g_block = 480; // 10 ms
	constexpr double g_rate = 48000.0;
	constexpr HostTime g_second = 1000000000;

	// A tempo as a peer sends it, in whole microseconds per beat.
	double sentTempo(double bpm)
	{
		return 60e6 / static_cast<double>(std::llround(60e6 / bpm));
	}
	constexpr double g_tolerance = LinkFollower::g_tolerance + 0.0005; // seconds; and the audio blocks' rounding

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		if (command == "mixdown.export")
			return gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
		return result.value;
	}

	// Waits until a query's answer passes: what a peer did reaches the project over several commands.
	Json eventually(Client& client, const std::string& query, const std::function<bool(const Json&)>& passes)
	{
		const auto deadline = std::chrono::steady_clock::now() + g_callTimeout;
		Json answer = run(client, query);
		while (!passes(answer) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			answer = run(client, query);
		}
		INFO(query << ": " << answer.dump());
		REQUIRE(passes(answer));
		return answer;
	}

	std::function<bool(const Json&)> playingIs(bool playing)
	{
		return [playing](const Json& transport) { return transport.at("playing") == playing; };
	}

	std::function<bool(const Json&)> tempoIs(double bpm)
	{
		return [bpm](const Json& project)
		{ return project.at("fixedTempo") == bpm && !project.at("tempoTrackActive"); };
	}

	// A transport that a LinkSync keeps with a session, in blocks at exact host times, as the audio thread runs them.
	struct Player
	{
		explicit Player(FakeLinkNetwork& network, double bpm = 120.0) : tempo(bpm)
		{
			link.setFactory(network.factory());
			link.apply(true, true);
		}

		// Plays blocks; the cue side answers after each one. drift is how much faster the audio clock runs.
		void play(int blocks, double drift = 0.0)
		{
			for (int i = 0; i < blocks; ++i)
			{
				const gnubase::audio::DeviceBlock block{nullptr, nullptr, g_block, frame, now, midiIn, midiOut};
				link.process(block, g_rate, latency, transport, tempo, signatures, g_rate, nullptr, program, false);
				played = transport.advance(g_block, nullptr, program);
				if (played.playing && started < 0)
					started = now + std::llround(played.segments[0].offset * 1e9 / g_rate) + heardAfter();
				for (size_t s = 0; s < played.segmentCount && recordedFrom < 0; ++s)
					if (played.segments[s].recording)
						recordedFrom = played.segments[s].position;
				if (const auto [target, sequence] = link.chase().target(); sequence != 0)
					link.chase().acknowledge(sequence, target);
				frame += g_block;
				now += std::llround(g_block * 1e9 / g_rate / (1.0 + drift));
			}
		}

		HostTime heardAfter() const { return std::llround(latency * 1e9 / g_rate); }

		// How far the next block is heard from the session's beat, in seconds.
		double off(const LinkSession& session) const
		{
			const BarPhase bar = barPhase(tempo.toTicks(transport.position(), g_rate), signatures);
			return std::remainder(session.phaseAt(now + heardAfter(), bar.quantum) - bar.phase, bar.quantum) * 60.0 /
				tempo.bpmAt(0);
		}

		LinkSync link;
		Transport transport;
		TempoMap tempo;
		SignatureMap signatures;
		uint32_t latency = 960;
		uint64_t program = 1; // the generation of the program that the blocks play
		uint64_t frame = 0;
		HostTime now = 100 * g_second;
		HostTime started = -1; // when the first frame that played was heard
		Samples recordedFrom = -1;
		gnubase::engine::graph::TransportBlock played;
		gnubase::audio::MidiBuffer midiIn;
		gnubase::audio::MidiBuffer midiOut;
	};
}

TEST_CASE("a phase in a bar counts quarter notes in the bar's signature", "[unit]")
{
	const SignatureMap signatures({{0, {4, 4}}, {2, {7, 8}}});
	constexpr gnubase::time::Ticks quarter = gnubase::time::g_ticksPerQuarter;
	CHECK(barPhase(5 * quarter, signatures).phase == 1.0);
	CHECK(barPhase(5 * quarter, signatures).quantum == 4.0);
	CHECK(barPhase((8 * quarter) + (4 * quarter), signatures).phase == 0.5);
	CHECK(barPhase(8 * quarter, signatures).quantum == 3.5);
}

TEST_CASE("a Link tempo gets the fewest decimals that mean the same to Link", "[unit]")
{
	for (const double bpm : {120.0, 120.5, 128.123, 33.3, 999.0})
	{
		const double sent = sentTempo(bpm);
		CHECK(sameLinkTempo(sent, bpm));
		CHECK(readableLinkTempo(sent) == Catch::Approx(bpm).margin(0.001));
	}
	CHECK(readableLinkTempo(sentTempo(120.5)) == 120.5);
	CHECK_FALSE(sameLinkTempo(120.0, 120.01));
}

TEST_CASE("a held start plays its first frame after the hold", "[unit]")
{
	const uint32_t hold = GENERATE(0U, 100U, 480U, 1100U);
	Transport transport;
	REQUIRE(transport.locate(5000));
	REQUIRE(transport.play(-1, -1, 42));
	transport.update();
	CHECK(transport.takeStartAt() == 42);
	CHECK(transport.takeStartAt() == 0);
	transport.hold(hold);
	CHECK(transport.playing());
	uint32_t silent = 0;
	const graph::TransportBlock* block = &transport.advance(g_block);
	while (!block->playing)
	{
		silent += g_block;
		CHECK(transport.position() == 5000);
		if (transport.holding())
			CHECK(transport.countInStart() == 5000); // the place to cue
		block = &transport.advance(g_block);
	}
	REQUIRE(block->segmentCount == 1);
	CHECK(silent + block->segments[0].offset == hold);
	CHECK(block->segments[0].position == 5000);
	CHECK(block->segments[0].frames == g_block - block->segments[0].offset);
	CHECK_FALSE(transport.holding());
}

TEST_CASE("a stop ends a held start, and a count-in waits so that playback starts on time", "[unit]")
{
	Transport transport;
	REQUIRE(transport.play(-1, -1, 42));
	transport.update();
	transport.hold(1000);
	REQUIRE(transport.stop());
	CHECK_FALSE(transport.advance(g_block).playing);
	CHECK_FALSE(transport.holding());
	REQUIRE(transport.play());
	CHECK(transport.advance(g_block).playing);
	REQUIRE(transport.stop());

	graph::CountIn countIn;
	countIn.length = 960;
	REQUIRE(transport.record(true, countIn, -1, 42));
	transport.update();
	CHECK(transport.takeStartAt() == 42);
	transport.hold(1000); // two whole blocks before the count-in, 40 frames after it
	uint32_t frame = 0;
	const graph::TransportBlock* block = &transport.advance(g_block);
	CHECK(block->countInFrames == 0);
	while (!block->playing)
	{
		frame += g_block;
		REQUIRE(frame < 10000);
		block = &transport.advance(g_block);
	}
	CHECK(frame + block->segments[0].offset == 1960);
	CHECK(block->segments[0].recording);
}

TEST_CASE("playback out of the peers' phase moves to it and stays there while the clocks drift", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	if (GENERATE(false, true))
		player.signatures = SignatureMap(gnubase::time::TimeSignature{7, 8});
	peer->setTempo(120.0, player.now);
	REQUIRE(player.transport.locate(48000));
	REQUIRE(player.transport.play());
	player.play(1);
	REQUIRE(player.played.playing);
	const double before = std::abs(player.off(*peer));
	player.play(100);
	CHECK(std::abs(player.off(*peer)) < g_tolerance);
	CHECK(before > g_tolerance); // it wasn't there by chance

	// 200 ppm: 12 ms a minute.
	double worst = 0.0;
	for (int second = 0; second < 60; ++second)
	{
		player.play(100, 0.0002);
		worst = std::max(worst, std::abs(player.off(*peer)));
	}
	CHECK(worst < g_tolerance + 0.001); // while the move waits for its cue
}

TEST_CASE("a locate and a tempo change while playing keep the peers' phase", "[unit]")
{
	const bool retimed = GENERATE(false, true); // the transport keeps its bar, as it does in the engine
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	REQUIRE(player.transport.play());
	player.play(100);
	REQUIRE(std::abs(player.off(*peer)) < g_tolerance);

	REQUIRE(player.transport.locate(1234567));
	player.play(100);
	CHECK(std::abs(player.off(*peer)) < g_tolerance);

	// Playback goes on from the beat it had come to, not from the time.
	const double beat = player.tempo.toTicksExact(static_cast<double>(player.transport.position()) / g_rate) /
		gnubase::time::g_ticksPerQuarter;
	peer->setTempo(90.0, player.now + player.heardAfter());
	if (retimed)
		REQUIRE(player.transport.retime(std::make_shared<const Retiming>(
			Retiming{player.tempo, g_rate, TempoMap(90.0), g_rate, ++player.program})));
	player.tempo = TempoMap(90.0);
	player.play(100);
	CHECK(std::abs(player.off(*peer)) < g_tolerance);
	const double after = player.tempo.toTicksExact(static_cast<double>(player.transport.position()) / g_rate) /
		gnubase::time::g_ticksPerQuarter;
	CHECK(after - beat == Catch::Approx(1.5).margin(0.02)); // a second at 90 BPM
}

TEST_CASE("a new tempo waits for the program that brings it, also with Link", "[unit]")
{
	FakeLinkNetwork network;
	Player player(network);
	player.link.apply(GENERATE(false, true), false);
	REQUIRE(player.transport.play(48000));
	player.play(4);
	REQUIRE(player.transport.retime(
		std::make_shared<const Retiming>(Retiming{TempoMap(120.0), g_rate, TempoMap(60.0), g_rate, 2})));
	player.play(1);
	CHECK(player.played.segments[0].position == 48000 + (4 * g_block));
	player.program = 2;
	player.tempo = TempoMap(60.0);
	player.play(1);
	CHECK(player.played.segments[0].position == 2 * (48000 + (5 * g_block)));
}

TEST_CASE("a recording isn't moved, and alone playback gives the session its beats", "[unit]")
{
	FakeLinkNetwork network;
	Player player(network);
	REQUIRE(player.transport.locate(10000));
	REQUIRE(player.transport.play());
	player.play(10);
	CHECK(player.transport.position() == 10000 + (10 * g_block)); // nothing to follow
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	REQUIRE(std::abs(player.off(*peer)) > g_tolerance);
	REQUIRE(player.transport.record(true));
	player.play(100);
	CHECK(player.transport.position() == 10000 + (110 * g_block));
	REQUIRE(player.transport.record(false));
	player.play(100);
	CHECK(std::abs(player.off(*peer)) < g_tolerance);
}

TEST_CASE("playback started with peers starts at the session's beat, to the sample", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	player.play(200);
	const Samples start = GENERATE(0, 24000, 60123);
	REQUIRE(player.transport.locate(start));
	const HostTime at = peer->nextPhase(
		barPhase(player.tempo.toTicks(start, g_rate), player.signatures).phase, player.now + (g_second / 10), 4.0);
	REQUIRE(player.transport.play(-1, -1, at));
	player.play(250);
	CHECK(std::abs(player.started - at) < 30000); // 30 us: a sample is 21 us
	CHECK(player.transport.position() ==
		start + std::llround(static_cast<double>(player.now + player.heardAfter() - player.started) * g_rate / 1e9));
}

TEST_CASE("starts and playback stay in phase after the device stood or the computer slept", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	const bool plays = GENERATE(false, true);
	if (plays)
		REQUIRE(player.transport.play());
	player.play(250);
	player.now += (5 * g_second) + 123456789; // the device's position counts on
	if (plays)
	{
		player.play(100);
		CHECK(std::abs(player.off(*peer)) < g_tolerance);
		return;
	}
	const HostTime at = peer->nextPhase(0.0, player.now + (g_second / 10), 4.0);
	REQUIRE(player.transport.play(-1, -1, at));
	player.play(250);
	CHECK(std::abs(player.started - at) < 30000);
	CHECK(player.transport.position() ==
		std::llround(static_cast<double>(player.now + player.heardAfter() - player.started) * g_rate / 1e9));
}

TEST_CASE("a move to the peers' phase keeps playback's start, end and record start", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	TransportSettings settings;
	SECTION("the start that a stop returns to")
	{
		settings.returnToStart = true;
		REQUIRE(player.transport.set(settings));
		REQUIRE(player.transport.locate(48000));
		REQUIRE(player.transport.play());
		player.play(1);
		REQUIRE(std::abs(player.off(*peer)) > g_tolerance);
		player.play(100);
		REQUIRE(std::abs(player.off(*peer)) < g_tolerance);
		REQUIRE(player.transport.stop());
		player.play(1);
		CHECK(player.transport.position() == 48000);
	}
	SECTION("the end")
	{
		REQUIRE(player.transport.play(48000, 288000));
		player.play(1);
		REQUIRE(std::abs(player.off(*peer)) > g_tolerance);
		player.play(100);
		REQUIRE(std::abs(player.off(*peer)) < g_tolerance);
		player.play(600);
		CHECK_FALSE(player.played.playing);
		CHECK(player.transport.position() == 288000);
	}
	SECTION("the record start after the pre-roll")
	{
		settings.preRoll = true;
		settings.preRollAmount = 192000;
		REQUIRE(player.transport.set(settings));
		REQUIRE(player.transport.locate(240000));
		REQUIRE(player.transport.record(true));
		player.play(1);
		REQUIRE(std::abs(player.off(*peer)) > g_tolerance);
		player.play(100);
		REQUIRE(std::abs(player.off(*peer)) < g_tolerance);
		player.play(600);
		CHECK(player.recordedFrom == 240000);
	}
	SECTION("the punch in, which it doesn't jump over")
	{
		settings.punchIn = true;
		settings.lockPunchToLocators = false;
		settings.punchInPosition = 196000;
		REQUIRE(player.transport.set(settings));
		REQUIRE(player.transport.play(156000)); // the move goes from about 180000 to about 217000
		player.play(100);
		CHECK(player.recordedFrom == 196000);
	}
}

TEST_CASE("a move to the peers' phase stays in the cycle", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	TransportSettings settings;
	settings.cycle = true;
	settings.left = 48000;
	settings.right = 144000; // a bar
	REQUIRE(player.transport.set(settings));
	REQUIRE(player.transport.locate(GENERATE(48000, 100000, 140000)));
	REQUIRE(player.transport.play());
	player.play(1);
	REQUIRE(std::abs(player.off(*peer)) > g_tolerance);
	for (int block = 0; block < 1000; ++block)
	{
		player.play(1);
		REQUIRE(player.transport.position() >= settings.left);
		REQUIRE(player.transport.position() < settings.right);
	}
	CHECK(std::abs(player.off(*peer)) < g_tolerance);
}

TEST_CASE("a move to the peers' phase doesn't go back over a point that playback has passed", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	REQUIRE(player.transport.play());
	player.play(100);
	// A place that the session is three quarters of a second behind: more than the half second until a move.
	const Samples point = 960000 + std::llround(peer->phaseAt(player.now + player.heardAfter(), 4.0) * 24000.0) + 36000;
	Samples from = point;
	TransportSettings settings;
	SECTION("the right locator, behind which playback has left the cycle")
	{
		settings.cycle = true;
		settings.left = point - 96000;
		settings.right = point;
		from += GENERATE(0, 100);
	}
	SECTION("the punch in")
	{
		settings.punchIn = true;
		settings.lockPunchToLocators = false;
		settings.punchInPosition = point;
		from += 1;
	}
	REQUIRE(player.transport.set(settings));
	REQUIRE(player.transport.locate(from));
	player.play(1);
	REQUIRE(player.off(*peer) < -0.7);
	for (int block = 0; block < 300; ++block)
	{
		player.play(1);
		REQUIRE(player.transport.position() >= point);
	}
	CHECK(player.recordedFrom == -1);
	CHECK(std::abs(player.off(*peer)) < g_tolerance);
}

TEST_CASE("a locate before a held start and a new count-in give the start another time", "[unit]")
{
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Player player(network);
	const HostTime first = player.now + g_second;
	const HostTime second = first + (g_second / 4);
	SECTION("a recording without a count-in")
	{
		REQUIRE(player.transport.record(true, {}, -1, first));
		if (GENERATE(false, true)) // else the audio thread takes both with one block
			player.play(10);
		REQUIRE(player.transport.locate(12000, second));
		player.play(200);
		CHECK(player.recordedFrom == 12000);
		CHECK(player.transport.recordedFrom() == 12000); // where Re-Record starts again
		CHECK(std::abs(player.started - second) < 30000);
	}
	SECTION("a count-in")
	{
		graph::CountIn countIn;
		countIn.length = 24000;
		REQUIRE(player.transport.record(true, countIn, -1, first));
		player.play(GENERATE(0, 10, 120));
		REQUIRE(player.transport.locate(12000));
		REQUIRE(player.transport.record(true, countIn, -1, second + g_second));
		player.play(400);
		CHECK(player.recordedFrom == 12000);
		CHECK(std::abs(player.started - (second + (3 * g_second / 2))) < 30000);
	}
	SECTION("playback that has started stays where the locate takes it")
	{
		REQUIRE(player.transport.play());
		player.play(1);
		REQUIRE(player.transport.locate(12000, second));
		player.play(1);
		CHECK(player.transport.position() == 12000 + g_block);
	}
}

TEST_CASE("Link shares the project's tempo with its peers", "[integration]")
{
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	CHECK(run(client, "link.get") ==
		Json{{"enabled", false}, {"startStopSync", false}, {"peers", 0}, {"tempo", nullptr}});

	// Alone, the project keeps its tempo; a tempo track goes back to a fixed tempo.
	run(client, "tempo.add", {{"position", 4 * gnubase::time::g_ticksPerQuarter}, {"bpm", 150}});
	run(client, "project.set", {{"tempo", 101.5}, {"tempoTrackActive", true}});
	run(client, "link.set", {{"enabled", true}});
	Json project = eventually(client, "project.get", tempoIs(run(client, "link.get").at("tempo").get<double>()));
	CHECK(project.at("tempoTrack").size() == 2);
	run(client, "project.set", {{"tempo", 98.5}});
	CHECK(run(client, "link.get").at("tempo") == 98.5);
	CHECK(run(client, "settings.get", {{"key", "link.enabled"}}).at("value") == true);

	// A peer joins and changes the tempo: no undo step.
	const std::unique_ptr<LinkSession> peer = network.join(140.0);
	CHECK(peer->state().tempo == 98.5);
	eventually(client, "link.get", [](const Json& link) { return link.at("peers") == 1; });
	const size_t steps = run(client, "history.get").at("steps").size();
	for (const double tempo : {99.0, 111.25, 87.3})
		peer->setTempo(sentTempo(tempo), gnubase::hostTime());
	eventually(client, "project.get", tempoIs(87.3));
	CHECK(run(client, "history.get").at("steps").size() == steps);

	// The project's changes go to the peer, undo's too.
	run(client, "project.set", {{"tempo", 133.0}});
	CHECK(peer->state().tempo == 133.0);
	run(client, "history.undo");
	CHECK(peer->state().tempo == 87.3);

	// A project opened with peers takes the session's tempo.
	run(client, "project.new");
	eventually(client, "project.get", tempoIs(87.3));
	CHECK(peer->state().tempo == 87.3);

	// Link has no tempo below 20 BPM: also when the session is there already, the project goes to it.
	for (int i = 0; i < 2; ++i)
	{
		run(client, "project.set", {{"tempo", 10.0}});
		eventually(client, "project.get", tempoIs(20.0));
	}
	CHECK(peer->state().tempo == 20.0);
	run(client, "project.set", {{"tempo", 87.3}});

	run(client, "link.set", {{"enabled", false}});
	CHECK(peer->peers() == 0);
	run(client, "project.set", {{"tempo", 70.0}});
	CHECK(peer->state().tempo == 87.3);
	const Result refused = client.call("tempo.follow", {{"bpm", 90}});
	CHECK_FALSE(refused.ok());
}

TEST_CASE("a project opened with peers gives up its tempo track also when it starts at their tempo", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "track.dawproject").u8string();
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "tempo.add", {{"position", 4 * gnubase::time::g_ticksPerQuarter}, {"bpm", 150}});
	run(client, "project.set", {{"tempo", 120.0}, {"tempoTrackActive", true}});
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	run(client, "link.set", {{"enabled", true}});
	run(client, "project.load", {{"path", file}});
	const Json project = eventually(client, "project.get", tempoIs(120.0));
	CHECK(project.at("tempoTrack").size() == 2);
	CHECK(peer->state().tempo == 120.0);
}

TEST_CASE("Link starts and stops with its peers", "[integration]")
{
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}});
	run(client, "audio.start");
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	run(client, "link.set", {{"enabled", true}, {"startStopSync", true}});

	run(client, "transport.play");
	CHECK(peer->state().playing);
	CHECK(peer->state().playingAt > gnubase::hostTime() - (10 * g_second));
	run(client, "transport.stop");
	CHECK_FALSE(peer->state().playing);

	peer->setPlaying(true, gnubase::hostTime());
	eventually(client, "transport.get", playingIs(true));
	const Samples position = run(client, "transport.get").at("position").get<Samples>();
	eventually(client, "transport.get",
		[position](const Json& transport) { return transport.at("position").get<Samples>() > position; });
	peer->setPlaying(false, gnubase::hostTime());
	eventually(client, "transport.get", playingIs(false));

	// Without start/stop sync neither side takes the other along.
	run(client, "link.set", {{"startStopSync", false}});
	run(client, "transport.play");
	CHECK_FALSE(peer->state().playing);
	peer->setPlaying(true, gnubase::hostTime());
	peer->setPlaying(false, gnubase::hostTime());
	run(client, "link.get");
	CHECK(run(client, "transport.get").at("playing") == true);

	// Switched on while both play: a stop here stops the peers, one that finds nothing playing doesn't.
	peer->setPlaying(true, gnubase::hostTime());
	run(client, "link.set", {{"startStopSync", true}});
	run(client, "transport.stop");
	CHECK_FALSE(peer->state().playing);
	run(client, "link.set", {{"startStopSync", false}});
	peer->setPlaying(true, gnubase::hostTime());
	run(client, "link.set", {{"startStopSync", true}});
	run(client, "transport.stop");
	CHECK(peer->state().playing);
}

TEST_CASE("the peers start when playback does after a count-in", "[integration]")
{
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}});
	run(client, "audio.start");
	run(client, "project.set", {{"tempo", 20.0}});
	run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 4}}}}); // 48 s: it outlasts the test
	run(client, "link.set", {{"enabled", true}, {"startStopSync", true}});
	constexpr HostTime countIn = 48 * g_second;
	const bool alone = GENERATE(true, false);
	std::unique_ptr<LinkSession> peer = alone ? nullptr : network.join(20.0);
	// When the session starts, as a peer hears of it.
	const auto starts = [&]
	{
		if (alone)
			peer = network.join(20.0);
		const LinkSession::State state = peer->state();
		CHECK(state.playing);
		if (alone)
			peer.reset();
		return state.playingAt;
	};
	const HostTime before = gnubase::hostTime();
	run(client, "transport.record");
	REQUIRE(run(client, "transport.get").at("countingIn") == true);
	const HostTime first = starts();
	CHECK(first >= before + countIn);
	CHECK(first <= gnubase::hostTime() + countIn + (alone ? 0 : 13 * g_second)); // up to a bar later with peers
	// A beat and a half on: the count-in starts again.
	const HostTime located = gnubase::hostTime();
	run(client, "transport.locate", {{"position", 216000}});
	const HostTime second = starts();
	CHECK(second >= located + countIn);
	if (peer != nullptr)
	{
		CHECK(std::abs(std::remainder(peer->phaseAt(first, 4.0), 4.0)) < 0.001);
		CHECK(peer->phaseAt(second, 4.0) == Catch::Approx(1.5).margin(0.001));
	}
	run(client, "transport.record", {{"record", false}});
	CHECK(run(client, "transport.get").at("playing") == false);
	if (peer != nullptr)
		CHECK_FALSE(peer->state().playing);
}

TEST_CASE("a recording from the left locator and a Re-Record start in the peers' phase", "[integration]")
{
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}});
	run(client, "audio.start");
	run(client, "project.set", {{"tempo", 20.0}});
	const std::unique_ptr<LinkSession> peer = network.join(20.0);
	run(client, "link.set", {{"enabled", true}, {"startStopSync", true}});
	run(client, "transport.set",
		{{"left", 216000}, {"right", 432000}, {"recordStart", "leftLocator"}, {"recordMode", "reRecord"}});
	for (int recording = 0; recording < 2; ++recording)
	{
		run(client, "transport.record");
		CHECK(run(client, "transport.get").at("recording") == true);
		CHECK(peer->state().playing);
		CHECK(peer->phaseAt(peer->state().playingAt, 4.0) == Catch::Approx(1.5).margin(0.001));
	}
	run(client, "transport.stop");
	CHECK_FALSE(peer->state().playing);
}

TEST_CASE("playback alone in its session gives a peer that joins its beats", "[integration]")
{
	FakeLinkNetwork network;
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}});
	run(client, "audio.start");
	run(client, "link.set", {{"enabled", true}});
	run(client, "transport.locate", {{"position", 13000}});
	run(client, "transport.play");
	const auto deadline = std::chrono::steady_clock::now() + g_callTimeout;
	// Playback that is in the session's phase by chance has nothing to give it: after a locate it no longer is.
	while (network.phasesSet() == 0 && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		run(client, "transport.locate", {{"position", 13000}});
	}
	CHECK(network.phasesSet() > 0);
}

TEST_CASE("an offline render ignores Link", "[integration]")
{
	const auto render = [](FakeLinkNetwork* network)
	{
		Engine engine;
		if (network != nullptr)
			engine.setLinkFactory(network->factory());
		Client client(engine);
		run(client, "audio.setDevice", {{"captureSeconds", 3}});
		run(client, "project.set", {{"tempo", 97.0}});
		run(client, "transport.set", {{"metronome", true}});
		if (network != nullptr)
			run(client, "link.set", {{"enabled", true}, {"startStopSync", true}});
		run(client, "transport.locate", {{"position", 12345}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 96000}});
		CHECK(run(client, "transport.get").at("position") == 12345 + 96000);
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 96000}}).at("samples");
	};
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(97.0);
	const Json with = render(&network);
	CHECK(with == render(nullptr));
	CHECK(with != Json(std::vector<float>(96000, 0.0f)));
}

TEST_CASE("an export and a preview don't start the peers", "[integration]")
{
	const gnubase::test::TempDir dir;
	FakeLinkNetwork network;
	const std::unique_ptr<LinkSession> peer = network.join(120.0);
	Engine engine;
	engine.setLinkFactory(network.factory());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}});
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples.assign(9600, 0.25f);
	gnubase::test::writeWav(dir.path() / "tone.wav", audio);
	const Json media = run(client, "media.add", {{"path", (dir.path() / "tone.wav").u8string()}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"channels", 2}});
	run(client, "audioEvent.add",
		{{"track", track.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", 0}, {"offset", 0},
			{"length", 4800}});
	run(client, "transport.set", {{"left", 0}, {"right", 4800}});
	run(client, "link.set", {{"enabled", true}, {"startStopSync", true}});
	const auto starts = [&peer] { return peer->state().playingAt; };
	const HostTime never = starts();
	run(client, "audio.start");
	const Json job = run(client, "mixdown.export", {{"folder", dir.path().u8string()}, {"name", "mix"}});
	INFO(job.dump());
	CHECK(job.at("state") == "done");
	CHECK(starts() == never);
	run(client, "project.createPreview");
	CHECK(starts() == never);

	// While it plays, which a preview goes on with: the peers play on.
	run(client, "transport.play");
	const HostTime started = starts();
	CHECK(started != never);
	run(client, "project.createPreview");
	CHECK(peer->state().playing);
	CHECK(starts() == started);
}

TEST_CASE("two sessions on the network share tempo, beats, start and stop", "[integration][realtime]")
{
#ifdef _WIN32
	// Listening on the network opens the firewall's question on a user's desktop.
	if (std::getenv("CI") == nullptr && std::getenv("GNUBASE_NETWORK_TESTS") == nullptr)
		SKIP("set GNUBASE_NETWORK_TESTS=1 to use the network");
#endif
	const auto wait = [](const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!condition() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return condition();
	};
	const std::unique_ptr<LinkSession> a = makeLinkSession(121.0, [] {});
	const std::unique_ptr<LinkSession> b = makeLinkSession(84.0, [] {});
	a->enable(true, true);
	b->enable(true, true);
	if (!wait([&] { return a->peers() == 1 && b->peers() == 1; }))
		SKIP("the sessions don't find each other, or others: " << a->peers() << " and " << b->peers()
															   << " peers; is multicast blocked?");
	CHECK(wait([&] { return sameLinkTempo(a->state().tempo, b->state().tempo); }));
	a->setTempo(133.5, gnubase::hostTime());
	CHECK(wait([&] { return readableLinkTempo(b->state().tempo) == 133.5; }));
	b->setTempo(90.0, gnubase::hostTime());
	CHECK(wait([&] { return readableLinkTempo(a->state().tempo) == 90.0; }));
	const auto apart = [&]
	{
		const HostTime now = gnubase::hostTime();
		return std::abs(std::remainder(a->phaseAt(now, 4.0) - b->phaseAt(now, 4.0), 4.0)) * 60.0 / 90.0;
	};
	CHECK(wait([&] { return apart() < LinkFollower::g_tolerance; }));
	a->setPlaying(true, gnubase::hostTime());
	CHECK(wait([&] { return b->state().playing; }));
	b->setPlaying(false, gnubase::hostTime());
	CHECK(wait([&] { return !a->state().playing; }));
	const HostTime now = gnubase::hostTime();
	const HostTime next = a->nextPhase(1.5, now, 4.0);
	CHECK(next >= now - 1000000);
	CHECK(a->phaseAt(next, 4.0) == Catch::Approx(1.5).margin(0.001));
	// More peers than the two would have made the checks meaningless: another test run on this network.
	if (a->peers() != 1)
		SKIP("another Link session joined");
}
