// SPDX-License-Identifier: GPL-3.0-or-later
// MPE output (#1516, docs/features/note-expression.md): a MIDI output port's zone, which gives each sounding note a
// member channel of its own, by the MPE specification (M1-100-UM, version 1.1).
#include "engine/audio/miditap.h"
#include "engine/engine.h"
#include "engine/midi/mpeoutput.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/midi/dummyport.h"
#include "plugin/events.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using graph::ProcessEvent;
using midi::MpeOutput;
using midi::MpeOutputSetup;
using Type = ProcessEvent::Type;
using Lines = std::vector<std::string>;

namespace
{
	// A MIDI message as text, its channel from 1: "2 on 60", "2 off 60", "2 bend 8192", "2 press 0", "1 cc64=127".
	std::string text(int status, int data1, int data2)
	{
		const std::string channel = std::to_string((status & 0x0F) + 1) + " ";
		switch (status & 0xF0)
		{
		case 0x80:
			return channel + "off " + std::to_string(data1);
		case 0x90:
			return channel + "on " + std::to_string(data1);
		case 0xB0:
			return channel + "cc" + std::to_string(data1) + "=" + std::to_string(data2);
		case 0xC0:
			return channel + "program " + std::to_string(data1);
		case 0xD0:
			return channel + "press " + std::to_string(data1);
		case 0xE0:
			return channel + "bend " + std::to_string((data2 * 128) + data1);
		default:
			return channel + "? " + std::to_string(status);
		}
	}

	// Keeps what a zone plays, until it has no room.
	struct Port final : MpeOutput::Sink
	{
		bool play(const ProcessEvent& event) noexcept override
		{
			if (room == 0)
			{
				room = roomLater;
				return false;
			}
			--room;
			std::array<gnubase::audio::MidiMessage, 3> messages;
			const size_t count = MidiTap::toMidi1(event, messages);
			for (size_t i = 0; i < count; ++i)
				lines.push_back(text(messages.at(i).bytes[0], messages.at(i).bytes[1], messages.at(i).bytes[2]));
			offsets.push_back(event.offset);
			return true;
		}
		// What came since the last call.
		Lines take()
		{
			offsets.clear();
			return std::exchange(lines, {});
		}

		size_t room = 100000;
		size_t roomLater = 0; // once a message had none
		Lines lines;
		std::vector<uint32_t> offsets;
	};

	ProcessEvent note(Type type, uint8_t key, uint32_t offset = 0, uint8_t channel = 0)
	{
		ProcessEvent event;
		event.type = type;
		event.key = key;
		event.offset = offset;
		event.channel = channel;
		event.velocity = 0x8000;
		return event;
	}
	ProcessEvent on(uint8_t key, uint32_t offset = 0, uint8_t channel = 0)
	{
		return note(Type::NoteOn, key, offset, channel);
	}
	ProcessEvent off(uint8_t key, uint32_t offset = 0, uint8_t channel = 0)
	{
		return note(Type::NoteOff, key, offset, channel);
	}
	ProcessEvent expression(
		gnubase::plugin::NoteExpression type, double value, uint8_t key, uint32_t offset = 0, uint8_t channel = 0)
	{
		ProcessEvent event = note(Type::NoteExpression, key, offset, channel);
		event.parameter = gnubase::plugin::expressionId(type);
		event.parameterValue = value;
		return event;
	}
	ProcessEvent tuning(double semitones, uint8_t key, uint32_t offset = 0, uint8_t channel = 0)
	{
		return expression(gnubase::plugin::NoteExpression::Tuning, semitones, key, offset, channel);
	}

	// A zone, configured, with what plays to it.
	struct Zone
	{
		explicit Zone(int channels = 15, int pitchRange = 48, MpeOutputSetup::Mode mode = MpeOutputSetup::Mode::Lower)
		{
			set(channels, pitchRange, mode);
			port.take();
		}
		void set(int channels, int pitchRange = 48, MpeOutputSetup::Mode mode = MpeOutputSetup::Mode::Lower,
			int upperChannels = 7)
		{
			MpeOutputSetup setup;
			setup.mode = mode;
			setup.channels = channels;
			setup.upperChannels = upperChannels;
			setup.pitchRange = pitchRange;
			output->set(setup);
			follow();
		}
		void follow()
		{
			output->takeSetup();
			output->follow(port);
		}
		// Plays a block with a list of events from each source, and returns the messages.
		Lines play(const std::vector<std::vector<ProcessEvent>>& from)
		{
			std::vector<graph::EventBuffer> buffers;
			std::vector<MpeOutput::Source> sources;
			buffers.reserve(from.size());
			sources.reserve(from.size());
			for (const std::vector<ProcessEvent>& events : from)
			{
				buffers.emplace_back(events.size());
				for (const ProcessEvent& event : events)
					buffers.back().add(event);
			}
			for (size_t i = 0; i < buffers.size(); ++i)
				sources.push_back({&buffers[i], &ids.at(i), -1, 0});
			output->process(sources, port);
			offsets = port.offsets;
			return port.take();
		}
		// The channels, from 1, of the note-ons and note-offs of a block of one source.
		std::vector<int> channels(const std::vector<ProcessEvent>& events)
		{
			std::vector<int> result;
			for (const std::string& line : play({events}))
				if (line.find(" on ") != std::string::npos || line.find(" off ") != std::string::npos)
					result.push_back(std::stoi(line));
			return result;
		}

		std::unique_ptr<MpeOutput> output = std::make_unique<MpeOutput>();
		std::array<int, 4> ids{};
		Port port;
		std::vector<uint32_t> offsets; // of the last play's messages
	};
}

TEST_CASE("an MPE zone gives each note a channel, which its expression alone moves", "[unit]")
{
	using gnubase::plugin::NoteExpression;
	Zone zone;
	// Two notes of one channel: their expression at their start comes before the note-on, the other values at rest.
	CHECK(zone.play({{on(60), tuning(12, 60), on(64), expression(NoteExpression::Pressure, 1.0, 64)}}) ==
		Lines{
			"2 bend 10240", "2 press 0", "2 cc74=64", "2 on 60", "3 bend 8192", "3 press 127", "3 cc74=64", "3 on 64"});
	ProcessEvent poly = note(Type::PolyPressure, 60, 40);
	poly.value = 0xFFFFFFFFU;
	// Afterwards each on its own channel, poly pressure as channel pressure. Volume has no message.
	CHECK(zone.play({{tuning(-48, 64, 10), expression(NoteExpression::Brightness, 0.0, 60, 20),
			  expression(NoteExpression::Volume, 2.0, 60, 30), poly}}) == Lines{"3 bend 0", "2 cc74=0", "2 press 127"});
	CHECK(zone.offsets == std::vector<uint32_t>{10, 20, 40});
	// Its note-off ends a note's expression. A note that isn't there has none, nor a note-off.
	CHECK(zone.play({{off(60), tuning(1, 60, 5), tuning(1, 61, 5), off(61, 6), tuning(1, 64, 7)}}) ==
		Lines{"2 off 60", "3 bend 8362"});
}

TEST_CASE("messages for a whole channel go to an MPE zone's manager channel", "[unit]")
{
	const bool upper = GENERATE(false, true);
	Zone zone(3, 48, upper ? MpeOutputSetup::Mode::Upper : MpeOutputSetup::Mode::Lower);
	const std::string manager = upper ? "16 " : "1 ";
	std::vector<ProcessEvent> events;
	for (const Type type : {Type::Controller, Type::PitchBend, Type::ChannelPressure, Type::Program})
	{
		ProcessEvent event = note(type, type == Type::PitchBend ? 0 : 7, 0, 4);
		event.value = type == Type::Program ? 0xFFFFFFFFU : 0x80000000U; // no bank
		events.push_back(event);
	}
	CHECK(zone.play({events}) ==
		Lines{manager + "cc7=64", manager + "bend 8192", manager + "press 64", manager + "program 7"});
	// The upper zone's notes are on channels 15 and down.
	CHECK(zone.channels({on(60), on(61), on(62)}) == (upper ? std::vector{15, 14, 13} : std::vector{2, 3, 4}));
}

TEST_CASE(
	"both MPE zones of a port play the MIDI channels that are theirs, the lower one also those of neither", "[unit]")
{
	Zone zone;
	zone.set(2, 48, MpeOutputSetup::Mode::Both, 3); // the notes on 2 and 3, and on 15, 14 and 13
	zone.port.take();
	CHECK(zone.channels({on(60, 0, 0), on(60, 0, 11), on(60, 0, 12), on(61, 0, 14), on(62, 0, 15)}) ==
		std::vector{2, 3, 15, 14, 13});
	// Each zone shares its own channels only, though the other one has fewer notes.
	CHECK(zone.play({{off(60, 0, 12), off(61, 0, 14)}}) == Lines{"15 off 60", "14 off 61"});
	CHECK(zone.play({{on(64, 0, 4)}}).back() == "2 on 64");
	CHECK(zone.play({{tuning(12, 64, 0, 4), tuning(12, 62, 0, 15)}}) == Lines{"2 bend 10240", "13 bend 10240"});
	// What is for a whole channel goes to its zone's manager channel.
	std::vector<ProcessEvent> pedals;
	for (const int channel : {0, 11, 12, 15})
	{
		ProcessEvent pedal = note(Type::Controller, 64, 0, static_cast<uint8_t>(channel));
		pedal.value = 0xFFFFFFFFU;
		pedals.push_back(pedal);
	}
	CHECK(zone.play({pedals}) == Lines{"1 cc64=127", "1 cc64=127", "16 cc64=127", "16 cc64=127"});
}

TEST_CASE("an MPE zone gives a note the channel that was free for longest, or that played its key last", "[unit]")
{
	Zone zone(3);
	CHECK(zone.channels({on(60), on(61), off(61), off(60)}) == std::vector{2, 3, 3, 2});
	CHECK(zone.channels({on(70), off(70)}) == std::vector{4, 4}); // the unused one
	CHECK(zone.channels({on(71), off(71)}) == std::vector{3, 3}); // then the one that ended first
	CHECK(zone.channels({on(72), off(72)}) == std::vector{2, 2});
	CHECK(zone.channels({on(71), off(71)}) == std::vector{3, 3}); // a repeated note doesn't stack on another channel
	CHECK(zone.channels({on(70), on(70, 0, 1)}) == std::vector{4, 2}); // but two that sound at once are two notes
	// One that starts again without a note-off stays on its channel, though another one had its key too.
	Zone again(3);
	again.play({{on(60), off(60), on(61), off(61), on(62), off(62)}});
	CHECK(again.channels({on(70), on(70, 0, 1), off(70, 0, 1)}) == std::vector{2, 3, 3});
	CHECK(again.channels({on(70)}) == std::vector{2, 2});
}

TEST_CASE("notes share an MPE zone's channels once more sound than it has", "[unit]")
{
	Zone zone(2);
	CHECK(zone.channels({on(60), on(61)}) == std::vector{2, 3});
	CHECK(zone.play({{tuning(12, 60), on(62)}}) ==
		Lines{"2 bend 10240", "2 bend 8192", "2 press 0", "2 cc74=64", "2 on 62"});
	// The last note that started on the channel has its expression; when it ends the other one gets it back, with
	// what it was told meanwhile.
	CHECK(zone.play({{tuning(24, 60), tuning(-12, 62)}}) == Lines{"2 bend 6144"});
	CHECK(zone.play({{on(63)}}).back() == "3 on 63"); // the fewest notes
	CHECK(zone.play({{off(62)}}) == Lines{"2 off 62", "2 bend 12288", "2 press 0", "2 cc74=64"});
	// The end of one that doesn't have it changes nothing for the last.
	CHECK(zone.play({{off(61)}}) == Lines{"3 off 61"});
	CHECK(zone.play({{tuning(12, 63)}}) == Lines{"3 bend 10240"});
}

TEST_CASE("an MPE zone's channel never holds a key twice", "[unit]")
{
	Zone zone(2);
	// Channel 3 has more notes, but channel 2 has the key.
	CHECK(zone.channels({on(60), on(61), on(62, 0, 1), off(62, 0, 1)}) == std::vector{2, 3, 2, 2});
	CHECK(zone.channels({on(63), on(64)}).size() == 2);
	CHECK(zone.channels({on(60, 0, 1)}) == std::vector{3});
	// Both have it: the first ends for the third.
	CHECK(zone.channels({on(60, 0, 2)}).size() == 2);
	// A note-on without a note-off before it starts the note again.
	Zone again;
	CHECK(again.channels({on(60)}) == std::vector{2});
	CHECK(again.channels({on(60)}) == std::vector{2, 2});
	CHECK(again.channels({off(60), off(60)}) == std::vector{2});
}

TEST_CASE("an MPE zone plays its sources in the order of time, each with its own notes", "[unit]")
{
	Zone zone(2);
	zone.play({{on(60)}, {}});
	// The second source's note starts after the first's ended, though it comes later in the list; both have key 60.
	const Lines lines = zone.play({{off(60, 100), on(62, 100)}, {on(60, 50), off(60, 100)}});
	CHECK(lines ==
		Lines{"3 bend 8192", "3 press 0", "3 cc74=64", "3 on 60", "2 off 60", "3 off 60", "2 bend 8192", "2 press 0",
			"2 cc74=64", "2 on 62"});
	CHECK(std::is_sorted(zone.offsets.begin(), zone.offsets.end()));
	// A source that leaves takes its notes with it, and no other's.
	zone.play({{}, {on(62)}});
	zone.output->release(&zone.ids.at(0), zone.port);
	CHECK(zone.port.take() == Lines{"2 off 62"});
	CHECK(zone.play({{off(62)}, {off(62)}}) == Lines{"3 off 62"});
}

TEST_CASE("an MPE zone plays only a drum sound's own output of a track", "[unit]")
{
	Zone zone;
	std::vector<ProcessEvent> notes = {on(60), on(60), tuning(12, 60), tuning(-12, 60)};
	graph::EventBuffer events(notes.size());
	for (size_t i = 0; i < notes.size(); ++i)
	{
		notes[i].output = static_cast<uint32_t>(1 + (i % 2)); // the other sound's, then its own
		events.add(notes[i]);
	}
	std::vector<MpeOutput::Source> sources = {{&events, &zone.ids.at(0), 2, 0}};
	zone.output->process(sources, zone.port);
	CHECK(zone.port.take() == Lines{"2 bend 6144", "2 press 0", "2 cc74=64", "2 on 60"});
}

TEST_CASE("an MPE zone is configured by its message and a pitch bend range on every member channel", "[unit]")
{
	Zone zone;
	const Lines none = {"1 cc101=127", "1 cc100=127"}; // so that a track's data entry leaves the zone alone
	const auto configured = [&none](const Lines& before, int channels, const Lines& ranges = {})
	{
		Lines lines = before;
		lines.insert(lines.end(), {"1 cc101=0", "1 cc100=6", "1 cc6=" + std::to_string(channels)});
		lines.insert(lines.end(), none.begin(), none.end());
		lines.insert(lines.end(), ranges.begin(), ranges.end());
		return lines;
	};
	const Lines ranges = {"2 cc101=0", "2 cc100=0", "2 cc6=24", "3 cc101=0", "3 cc100=0", "3 cc6=24"};

	zone.follow();
	CHECK(zone.port.take().empty()); // nothing changed
	zone.set(2, 24);
	CHECK(zone.port.take() == configured({}, 2, ranges));
	// The range scales the tuning, which ends at it.
	CHECK(zone.play({{on(60), tuning(12, 60)}}).front() == "2 bend 12288");
	CHECK(zone.play({{tuning(-30, 60)}}) == Lines{"2 bend 0"});

	// Another setup ends the notes and takes their expression back first.
	const Lines ended = {"2 off 60", "2 bend 8192", "2 press 0", "2 cc74=64"};
	SECTION("a device that comes back")
	{
		zone.output->configureAgain();
		zone.follow();
		CHECK(zone.port.take() == configured(ended, 2, ranges));
	}
	SECTION("a MIDI reset")
	{
		zone.output->midiReset();
		zone.follow();
		CHECK(zone.port.take() == configured(ended, 2, ranges));
	}
	SECTION("MPE's own range, which a device may not take from the message alone")
	{
		zone.set(1);
		CHECK(zone.port.take() == configured(ended, 1, {"2 cc101=0", "2 cc100=0", "2 cc6=48"}));
	}
	SECTION("off")
	{
		zone.set(2, 24, MpeOutputSetup::Mode::Off);
		CHECK(zone.port.take() == configured(ended, 0));
		CHECK(!zone.output->on());
	}
	SECTION("the other zone")
	{
		zone.set(1, 48, MpeOutputSetup::Mode::Upper);
		Lines expected = configured(ended, 0);
		expected.insert(expected.end(),
			{"16 cc101=0", "16 cc100=6", "16 cc6=1", "16 cc101=127", "16 cc100=127", "15 cc101=0", "15 cc100=0",
				"15 cc6=48"});
		CHECK(zone.port.take() == expected);
	}
	CHECK(zone.play({{off(60)}}).empty()); // it has ended
}

TEST_CASE("both MPE zones of a port are configured one after the other, the lower one first", "[unit]")
{
	using Mode = MpeOutputSetup::Mode;
	const auto message = [](const std::string& manager, int channels)
	{
		return Lines{manager + " cc101=0", manager + " cc100=6", manager + " cc6=" + std::to_string(channels),
			manager + " cc101=127", manager + " cc100=127"};
	};
	const auto range = [](const std::string& member)
	{ return Lines{member + " cc101=0", member + " cc100=0", member + " cc6=48"}; };
	const auto joined = [](const std::vector<Lines>& parts)
	{
		Lines lines;
		for (const Lines& part : parts)
			lines.insert(lines.end(), part.begin(), part.end());
		return lines;
	};
	Zone zone(1);
	zone.play({{on(60)}});
	zone.set(1, 48, Mode::Both, 2);
	CHECK(zone.port.take() ==
		joined({{"2 off 60", "2 bend 8192", "2 press 0", "2 cc74=64"}, message("1", 1), range("2"), message("16", 2),
			range("15"), range("14")}));
	// A zone that grows takes channels from the other one at the device (2.1), which then hears its own number too.
	zone.set(2, 48, Mode::Both, 1);
	CHECK(zone.port.take() == joined({message("1", 2), range("2"), range("3"), message("16", 1), range("15")}));
	// The zone that goes is turned off before the other one takes its channels.
	SECTION("the lower one stays")
	{
		zone.set(1, 48, Mode::Lower);
		CHECK(zone.port.take() == joined({message("16", 0), message("1", 1), range("2")}));
	}
	SECTION("the upper one stays, with channels as its number")
	{
		zone.set(1, 48, Mode::Upper);
		CHECK(zone.port.take() == joined({message("1", 0), message("16", 1), range("15")}));
	}
	SECTION("neither")
	{
		zone.set(1, 48, Mode::Off);
		CHECK(zone.port.take() == joined({message("1", 0), message("16", 0)}));
	}
}

TEST_CASE("an MPE zone's messages without room leave no note hanging", "[unit]")
{
	Zone zone;
	zone.play({{on(60), on(61)}});
	zone.port.room = 1;
	CHECK(zone.play({{off(60), off(61)}}) == Lines{"2 off 60"});
	zone.port.room = 100;
	CHECK(zone.play({{}}) == Lines{"3 off 61"}); // in the next block

	// A note doesn't start without its expression, also when there is room again just before its note-on. What had
	// started ends.
	const size_t room = GENERATE(0, 1, 2, 3);
	zone.port.room = room;
	zone.port.roomLater = 100;
	const Lines cut = zone.play({{on(62)}});
	CHECK(std::count(cut.begin(), cut.end(), "4 on 62") == 0);
	CHECK(zone.play({{tuning(1, 62), off(62)}}) == Lines{"4 off 62"});
	zone.port.roomLater = 0;
	// Nor on a channel where the end of the same key found no room, which would end it.
	Zone one(1);
	one.play({{on(60)}});
	one.port.room = 0;
	one.port.roomLater = 100;
	CHECK(one.play({{}, {on(60)}}).empty());
	CHECK(one.play({{}}) == Lines{"2 off 60"});
	// On a shared channel the other note gets its expression back.
	one.port.roomLater = 0;
	one.play({{on(60), tuning(12, 60)}});
	one.port.room = 1;
	CHECK(one.play({{on(61)}}) == Lines{"2 bend 8192"});
	one.port.room = 100;
	CHECK(one.play({{}}) == Lines{"2 off 61", "2 bend 10240", "2 press 0", "2 cc74=64"});

	// A configuration that is cut short comes again whole, and nothing plays before.
	zone.play({{on(63)}});
	zone.port.room = 7;
	zone.set(4, 12);
	zone.port.take();
	CHECK(zone.play({{on(64)}}).empty());
	zone.port.room = 100;
	zone.follow();
	const Lines lines = zone.port.take();
	CHECK(std::count(lines.begin(), lines.end(), "1 cc6=4") == 1);
	CHECK(std::count(lines.begin(), lines.end(), "5 cc6=12") == 1);
	CHECK(zone.channels({on(64)}).size() == 1);
}

TEST_CASE("an MPE zone holds as many notes as it has voices, then ends the oldest", "[unit]")
{
	Zone zone;
	std::vector<ProcessEvent> events;
	events.reserve(MpeOutput::g_maxVoices);
	for (size_t i = 0; i < MpeOutput::g_maxVoices; ++i)
		events.push_back(on(static_cast<uint8_t>(i % 128), 0, static_cast<uint8_t>(i / 128)));
	const std::vector<int> all = zone.channels(events);
	CHECK(all.size() == MpeOutput::g_maxVoices);
	CHECK(zone.channels({on(0, 0, 2)}).size() == 2);
	std::vector<ProcessEvent> ends;
	ends.reserve(MpeOutput::g_maxVoices + 1);
	for (size_t i = 0; i < MpeOutput::g_maxVoices; ++i)
		ends.push_back(off(static_cast<uint8_t>(i % 128), 0, static_cast<uint8_t>(i / 128)));
	ends.push_back(off(0, 0, 2));
	CHECK(zone.channels(ends).size() == MpeOutput::g_maxVoices); // each once
}

TEST_CASE("an MPE output setup reads, clamps and packs", "[unit]")
{
	const MpeOutputSetup setup =
		MpeOutputSetup::fromJson({{"mode", "upper"}, {"channels", 40}, {"pitchRange", 0}, {"later", 1}});
	CHECK(setup.toJson() == Json{{"mode", "upper"}, {"channels", 15}, {"upperChannels", 7}, {"pitchRange", 1}});
	CHECK(MpeOutputSetup::unpack(setup.pack()).toJson() == setup.toJson());
	const Json widest = {{"mode", "lower"}, {"channels", 1}, {"upperChannels", 13}, {"pitchRange", 96}};
	CHECK(MpeOutputSetup::unpack(MpeOutputSetup::fromJson(widest).pack()).toJson() == widest);
	CHECK(MpeOutputSetup::fromJson({{"mode", "later"}}).toJson() == MpeOutputSetup().toJson()); // a later GNUbase's
	// Both zones have 14 member channels together, of which the upper one keeps its own.
	for (const auto& [upper, kept, lower] : {std::array{7, 7, 7}, std::array{40, 13, 1}, std::array{0, 1, 13}})
	{
		const MpeOutputSetup both = MpeOutputSetup::fromJson({{"mode", "both"}, {"upperChannels", upper}});
		CHECK(
			both.toJson() == Json{{"mode", "both"}, {"channels", lower}, {"upperChannels", kept}, {"pitchRange", 48}});
		CHECK(MpeOutputSetup::unpack(both.pack()).toJson() == both.toJson());
	}
}

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter; // 24000 frames at 120 BPM and 48 kHz

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::vector<std::unique_ptr<gnubase::midi::Backend>> list(std::unique_ptr<gnubase::midi::Backend> backend)
	{
		std::vector<std::unique_ptr<gnubase::midi::Backend>> result;
		result.push_back(std::move(backend));
		return result;
	}

	std::unique_ptr<gnubase::midi::DummyBackend> synth()
	{
		auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
		dummy->addLoopback("Synth");
		return dummy;
	}

	// An engine with the MIDI output port "Synth" and what arrives there. The device renders offline, in the RT
	// checker's real-time context, which ends the test at an allocation.
	struct Song
	{
		explicit Song(int blockSize = 512, std::unique_ptr<gnubase::midi::DummyBackend> dummy = synth())
			: backend(*dummy), engine(gnubase::audio::makeBackends(), {}, list(std::move(dummy)))
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}});
			run(client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", false}});
			listen();
			marker = track({});
		}

		void listen()
		{
			input = backend.openInput("Synth",
				[this](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
				{
					const std::scoped_lock lock(mutex);
					arrived.push_back(text(message.bytes[0], message.bytes[1], message.bytes[2]));
				});
		}

		void zone(const Json& mpe)
		{
			run(client, "midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", false}, {"mpeOutput", mpe}});
		}

		// A MIDI track with a part of notes on MIDI channel 3, each {position, length, pitch, tuning}, the tuning
		// from its middle on, played to Synth.
		ObjectId track(const std::vector<std::vector<int64_t>>& notes)
		{
			const Json added = run(client, "track.add", {{"type", "midi"}});
			const auto channel = added.at("channel").at("id").get<ObjectId>();
			const Json part = run(client, "midiPart.add",
				{{"track", added.at("track").at("id")}, {"position", 0}, {"length", 4 * g_quarter}});
			lastPart = part.at("part").at("id").get<ObjectId>();
			Json all = Json::array();
			for (const std::vector<int64_t>& each : notes)
				all.push_back(
					{{"position", each[0]}, {"length", each[1]}, {"pitch", each[2]}, {"velocity", 0.5}, {"channel", 2},
						{"expressions", {{{"type", "tuning"}, {"position", each[1] / 2}, {"value", each[3]}}}}});
			run(client, "note.add", {{"part", part.at("part").at("id")}, {"notes", std::move(all)}});
			run(client, "channel.set", {{"channel", channel}, {"midiPort", "dummy/out/Synth"}});
			return channel;
		}

		void render(int64_t frames) { run(client, "audio.render", {{"frames", frames}}); }

		// A MIDI track with a part of controllers on a MIDI channel, as controller.add takes them.
		ObjectId track(uint8_t midiChannel, Json controllers)
		{
			const ObjectId channel = track({});
			for (Json& each : controllers)
				each["channel"] = midiChannel;
			run(client, "controller.add", {{"part", lastPart}, {"controllers", std::move(controllers)}});
			return channel;
		}
		void inject(ObjectId channel, const std::vector<std::vector<int>>& messages)
		{
			Json all = Json::array();
			for (const std::vector<int>& bytes : messages)
				all.push_back({{"position", 0}, {"bytes", bytes}});
			run(client, "midi.inject", {{"channel", channel}, {"messages", std::move(all)}});
		}
		void route(ObjectId channel, const std::string& port)
		{
			run(client, "channel.set", {{"channel", channel}, {"midiPort", port}});
		}

		// What arrived since the last call, up to a controller of the test's own on another track, for which it renders
		// a block: the port gets everything in order.
		Lines take()
		{
			const std::string end = "cc3=" + std::to_string(++marks);
			run(client, "midi.inject",
				{{"channel", marker}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 3, marks}}}}}});
			render(64);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (std::chrono::steady_clock::now() < deadline)
			{
				{
					const std::scoped_lock lock(mutex);
					const auto found = std::find_if(arrived.begin(), arrived.end(),
						[&end](const std::string& line) { return line.substr(line.find(' ') + 1) == end; });
					if (found != arrived.end())
					{
						const Lines result(arrived.begin(), found);
						arrived.erase(arrived.begin(), found + 1);
						return result;
					}
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			FAIL_CHECK("the port got no " << end);
			return {};
		}

		gnubase::midi::DummyBackend& backend;
		Engine engine;
		Client client{engine};
		std::mutex mutex;
		Lines arrived;
		ObjectId marker = 0;
		ObjectId lastPart = 0;
		int marks = 0;
		std::unique_ptr<gnubase::midi::Input> input; // closes before the engine's backend goes
	};

	// Follows what a port got: every note-on must be on a member channel without another note, right after its own
	// bend, and each note-off must end one. Returns the notes that still sound.
	std::map<std::string, int> soundingOf(const Lines& lines, std::map<std::string, int> sounding = {})
	{
		std::map<std::string, std::string> last; // each channel's messages since its note before
		for (const std::string& line : lines)
		{
			INFO(line);
			const std::string channel = line.substr(0, line.find(' '));
			const std::string what = line.substr(line.find(' ') + 1);
			if (what.rfind("on ", 0) == 0)
			{
				CHECK(channel != "1");
				CHECK(sounding[channel]++ == 0);
				CHECK(last[channel].find("bend") != std::string::npos);
			}
			else if (what.rfind("off ", 0) == 0)
			{
				CHECK(sounding[channel]-- == 1);
				last[channel].clear();
			}
			else
			{
				last[channel] += what;
			}
		}
		for (auto each = sounding.begin(); each != sounding.end();)
			each = each->second == 0 ? sounding.erase(each) : std::next(each);
		return sounding;
	}
}

TEST_CASE("tracks that share an MPE output port get a channel for each note, bent in the port's range", "[integration]")
{
	Song song(GENERATE(64, 512, 4096));
	song.zone({{"mode", "lower"}, {"pitchRange", 24}, {"channels", 3}});
	// All on one MIDI channel: a chord in one track, the same key a bit later in the other.
	song.track({{0, g_quarter, 60, 12}, {0, g_quarter, 64, -12}});
	song.track({{g_quarter / 4, g_quarter, 60, 24}});
	song.render(64);
	const Lines setup = song.take();
	CHECK(std::count(setup.begin(), setup.end(), "1 cc6=3") == 1);
	CHECK(std::count(setup.begin(), setup.end(), "4 cc6=24") == 1);
	run(song.client, "transport.play");
	song.render(36864);
	run(song.client, "transport.stop");
	song.render(4096);
	const Lines lines = song.take();
	CHECK(lines ==
		Lines{"2 bend 8192", "2 press 0", "2 cc74=64", "2 on 60", "3 bend 8192", "3 press 0", "3 cc74=64", "3 on 64",
			"4 bend 8192", "4 press 0", "4 cc74=64", "4 on 60", "2 bend 12288", "3 bend 4096", "4 bend 16383",
			"2 off 60", "3 off 64", "4 off 60"});
}

TEST_CASE("jumps, cycles and stops leave no note hanging on an MPE output port", "[integration]")
{
	Song song(GENERATE(64, 512, 4096));
	song.zone({{"mode", "lower"}});
	song.track({{0, 2 * g_quarter, 60, 12}, {g_quarter, 2 * g_quarter, 60, 7}, {g_quarter / 2, g_quarter, 67, 1}});
	song.render(64);
	song.take();
	run(song.client, "transport.play");
	song.render(36864); // in all three notes, past the first one's bend
	std::map<std::string, int> sounding = soundingOf(song.take());
	CHECK(!sounding.empty());
	run(song.client, "transport.locate", {{"position", 30000}});
	song.render(4096);
	const Lines jumped = song.take();
	// The note on 67 is bent already where playback goes on, and has that before its note-on.
	const auto chased = std::find_if(
		jumped.begin(), jumped.end(), [](const std::string& line) { return line.find("on 67") != std::string::npos; });
	REQUIRE(chased - jumped.begin() >= 3);
	CHECK(*(chased - 3) == chased->substr(0, 2) + "bend 8362");
	sounding = soundingOf(jumped, sounding);
	run(song.client, "transport.set", {{"left", 12000}, {"right", 30000}, {"cycle", true}});
	run(song.client, "transport.locate", {{"position", 12000}});
	song.render(60000); // three passes
	sounding = soundingOf(song.take(), sounding);
	CHECK(!sounding.empty());
	run(song.client, "transport.stop");
	song.render(4096);
	CHECK(soundingOf(song.take(), sounding).empty());
}

TEST_CASE("one track's control reset leaves what another track holds in an MPE zone", "[integration]")
{
	Song song(GENERATE(64, 512));
	const auto controls = [](int64_t position)
	{
		Json all = Json::array();
		for (const int number : {64, 66, 69, 1})
			all.push_back({{"position", position}, {"number", number}, {"value", 1.0}});
		all.push_back({{"position", position}, {"type", "pitchBend"}, {"value", 1.0}});
		return all;
	};
	const Lines down = {"1 cc64=127", "1 cc66=127", "1 cc69=127", "1 cc1=127", "1 bend 16383"};
	const auto count = [](const Lines& lines, const std::string& line)
	{ return std::count(lines.begin(), lines.end(), line); };
	SECTION("a jump, after which the other track has them down")
	{
		song.zone({{"mode", "lower"}});
		song.track(0, controls(g_quarter));
		song.track(1, controls(0));
		run(song.client, "transport.play");
		song.render(28672); // past both
		song.take();
		run(song.client, "transport.locate", {{"position", 12000}}); // between them
		song.render(4096);
		const Lines lines = song.take();
		for (const std::string& line : down)
		{
			INFO(line);
			CHECK(count(lines, line) >= 1);
		}
		CHECK(count(lines, "1 cc64=0") == 0);
		CHECK(count(lines, "1 bend 8192") == 0);
	}
	SECTION("a jump with both zones, where each track has a zone of its own")
	{
		song.zone({{"mode", "both"}});
		song.track(0, controls(g_quarter));
		song.track(15, controls(0));
		run(song.client, "transport.play");
		song.render(28672); // past both
		song.take();
		run(song.client, "transport.locate", {{"position", 12000}}); // between them
		song.render(4096);
		const Lines lines = song.take();
		for (const std::string& rest : Lines{"cc64=0", "cc66=0", "cc69=0", "bend 8192"})
		{
			INFO(rest);
			CHECK(count(lines, "1 " + rest) == 1);
			CHECK(count(lines, "16 " + rest) == 0);
		}
	}
	SECTION("a stop with both zones, with a pedal held live in the upper one")
	{
		song.zone({{"mode", "both"}});
		song.track(0, controls(0));
		song.track(15, controls(0));
		const ObjectId live = song.track({});
		run(song.client, "transport.play");
		song.inject(live, {{0xBE, 64, 127}}); // on one of the upper zone's member channels
		song.render(4096);
		song.take();
		run(song.client, "transport.stop");
		song.render(4096);
		const Lines lines = song.take();
		CHECK(count(lines, "1 cc64=0") == 1);
		CHECK(count(lines, "16 cc64=0") == 0);
		CHECK(count(lines, "16 cc66=0") == 1);
	}
	SECTION("the zones' border moved, after which a track's controls go to the other one")
	{
		song.zone({{"mode", "both"}});
		song.track(9, controls(0)); // channel 10, the upper zone's with 7 channels, but not with 3
		run(song.client, "transport.play");
		song.render(4096);
		song.take();
		song.zone({{"upperChannels", 3}});
		song.render(512);
		const Lines lines = song.take();
		REQUIRE(lines.size() > 5);
		CHECK(Lines(lines.begin(), lines.begin() + 5) ==
			Lines{"16 cc64=0", "16 cc66=0", "16 cc69=0", "16 cc1=0", "16 bend 8192"});
	}
	SECTION("a stop, with the other track's pedal held live")
	{
		song.zone({{"mode", "lower"}});
		song.track(0, controls(0));
		const ObjectId live = song.track({});
		run(song.client, "transport.play");
		song.inject(live, {{0xB1, 64, 127}});
		song.render(4096);
		song.take();
		run(song.client, "transport.stop");
		song.render(4096);
		const Lines lines = song.take();
		CHECK(count(lines, "1 cc64=0") == 0);
		CHECK(count(lines, "1 cc66=0") == 1); // which nothing holds
		song.inject(live, {{0xB1, 64, 0}});
		song.render(512);
		CHECK(song.take() == Lines{"1 cc64=0"});
	}
	SECTION("the zone turned on and off, after which they go to other channels")
	{
		song.track(4, controls(0));
		run(song.client, "transport.play");
		song.render(4096);
		song.take();
		song.zone({{"mode", "lower"}});
		song.render(512);
		const Lines on = song.take();
		REQUIRE(on.size() > 5);
		CHECK(Lines(on.begin(), on.begin() + 5) == Lines{"5 cc64=0", "5 cc66=0", "5 cc69=0", "5 cc1=0", "5 bend 8192"});
		run(song.client, "transport.stop");
		song.render(512);
		CHECK(song.take().empty()); // they rest already
		run(song.client, "transport.locate", {{"position", 0}});
		run(song.client, "transport.play");
		song.render(4096);
		CHECK(song.take() == down);
		song.zone({{"mode", "off"}});
		song.render(512);
		const Lines off = song.take();
		CHECK(count(off, "1 cc64=0") == 1);
		CHECK(count(off, "5 cc64=0") == 0);
	}
}

TEST_CASE(
	"an MPE output port that no track plays to any more still ends its notes and is set up again", "[integration]")
{
	Song song;
	song.zone({{"mode", "lower"}});
	const ObjectId channel = song.track({{0, 4 * g_quarter, 60, 12}});
	song.render(64);
	run(song.client, "transport.play");
	song.render(512);
	CHECK(soundingOf(song.take()).size() == 1);
	const auto leave = [&song, channel]
	{
		song.route(channel, "");
		song.route(song.marker, "");
		song.render(512);
	};
	SECTION("a note-off without room")
	{
		{
			// The port takes nothing, so the output queue fills up.
			const std::scoped_lock lock(song.mutex);
			for (int block = 0; block < 10; ++block)
			{
				song.inject(song.marker, std::vector<std::vector<int>>(500, {0xB0, 7, 1}));
				song.render(512);
			}
			leave();
		}
		// It comes once the queue has room.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		bool ended = false;
		while (!ended && std::chrono::steady_clock::now() < deadline)
		{
			song.render(64);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			const std::scoped_lock lock(song.mutex);
			ended = std::count(song.arrived.begin(), song.arrived.end(), "2 off 60") == 1;
		}
		CHECK(ended);
	}
	SECTION("a MIDI reset")
	{
		leave();
		run(song.client, "midi.reset");
		song.render(512);
		song.route(song.marker, "dummy/out/Synth");
		const Lines lines = song.take();
		CHECK(std::count(lines.begin(), lines.end(), "1 cc6=15") == 1);
	}
}

TEST_CASE("a MIDI 2.0 port gets an MPE zone's setup as registered controllers", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	dummy->addLoopback("Synth", true);
	Song song(512, std::move(dummy));
	song.zone({{"mode", "lower"}, {"channels", 1}, {"pitchRange", 96}});
	song.render(64);
	const Lines lines = song.take();
	// The port reads a registered controller as four control changes, the last of which nothing else sends.
	const auto has = [&lines](const Lines& wanted)
	{ return std::search(lines.begin(), lines.end(), wanted.begin(), wanted.end()) != lines.end(); };
	CHECK(has({"1 cc101=0", "1 cc100=6", "1 cc6=1", "1 cc38=0"}));
	CHECK(has({"2 cc101=0", "2 cc100=0", "2 cc6=96", "2 cc38=0"}));
}

TEST_CASE("an MPE output port changes its setup while notes sound", "[integration]")
{
	Song song;
	const ObjectId channel = song.track({{0, 4 * g_quarter, 60, 12}});
	song.render(64);
	run(song.client, "transport.play");
	song.render(4096);
	CHECK(song.take() == Lines{"3 on 60", "3 bend 8192"}); // plain: on its own channel
	song.zone({{"mode", "lower"}});
	song.render(512);
	const Lines on = song.take();
	REQUIRE(!on.empty());
	CHECK(on.front() == "3 off 60");
	CHECK(std::count(on.begin(), on.end(), "1 cc6=15") == 1);

	run(song.client, "transport.locate", {{"position", 24000}});
	song.render(512);
	CHECK(soundingOf(song.take()).size() == 1);
	SECTION("a new setup")
	{
		song.zone({{"channels", 7}});
		song.render(512);
		const Lines lines = song.take();
		REQUIRE(!lines.empty());
		CHECK(lines.front() == "2 off 60");
		CHECK(std::count(lines.begin(), lines.end(), "1 cc6=7") == 1);
	}
	SECTION("off")
	{
		song.zone({{"mode", "off"}});
		song.render(512);
		const Lines lines = song.take();
		REQUIRE(!lines.empty());
		CHECK(lines.front() == "2 off 60");
		CHECK(std::count(lines.begin(), lines.end(), "1 cc6=0") == 1);
	}
	SECTION("the track leaves")
	{
		run(song.client, "channel.set", {{"channel", channel}, {"midiPort", ""}});
		song.render(512);
		CHECK(song.take() == Lines{"2 off 60"});
	}
	SECTION("a MIDI reset")
	{
		run(song.client, "midi.reset");
		song.render(512);
		const Lines lines = song.take();
		CHECK(std::count(lines.begin(), lines.end(), "2 off 60") == 1);
		CHECK(std::count(lines.begin(), lines.end(), "1 cc6=15") == 1);
	}
	SECTION("the device is plugged in again")
	{
		song.input.reset();
		song.backend.removeLoopback("Synth");
		run(song.client, "midi.refresh");
		song.backend.addLoopback("Synth");
		song.listen();
		run(song.client, "midi.refresh");
		song.render(512);
		const Lines lines = song.take();
		CHECK(std::count(lines.begin(), lines.end(), "1 cc6=15") == 1);
	}
}

TEST_CASE("midi.setPort sets an output's MPE zone, which midi.ports lists", "[integration]")
{
	Song song;
	const auto output = [&song]
	{
		const Json ports = run(song.client, "midi.ports");
		for (const Json& port : ports.at("ports"))
			if (port.at("input") == false)
				return port;
		return Json();
	};
	const Json usual = {{"mode", "off"}, {"channels", 15}, {"upperChannels", 7}, {"pitchRange", 48}};
	CHECK(output().at("mpeOutput") == usual);
	CHECK(!output().contains("mpe"));
	song.zone({{"mode", "upper"}});
	song.zone({{"pitchRange", 12}}); // the rest stays
	const Json changed = {{"mode", "upper"}, {"channels", 15}, {"upperChannels", 7}, {"pitchRange", 12}};
	CHECK(output().at("mpeOutput") == changed);
	CHECK(run(song.client, "settings.get", {{"key", "midi.portSettings"}})
			  .at("value")
			  .at("dummy/out/Synth")
			  .at("mpeOutput") == changed);
	song.zone({{"mode", "both"}, {"upperChannels", 4}}); // the lower zone gets the rest of 14
	CHECK(
		output().at("mpeOutput") == Json{{"mode", "both"}, {"channels", 10}, {"upperChannels", 4}, {"pitchRange", 12}});
	// What an earlier GNUbase kept has no upperChannels.
	run(song.client, "settings.set",
		{{"key", "midi.portSettings"},
			{"value",
				{{"dummy/out/Synth", {{"mpeOutput", {{"mode", "upper"}, {"channels", 15}, {"pitchRange", 12}}}}}}}});
	CHECK(output().at("mpeOutput") == changed);
	song.zone(usual); // the default leaves no entry
	CHECK(!run(song.client, "settings.get", {{"key", "midi.portSettings"}}).at("value").contains("dummy/out/Synth"));

	for (const Json& refused : {Json{{"input", true}, {"mpeOutput", {{"mode", "lower"}}}},
			 Json{{"input", false}, {"mpeOutput", {{"mode", "rotation"}}}},
			 Json{{"input", false}, {"mpeOutput", {{"upperChannels", 14}}}},
			 Json{{"input", false}, {"mpeOutput", {{"channels", 16}}}},
			 Json{{"input", false}, {"mpeOutput", {{"pitchRange", 97}}}}})
	{
		Json parameters = refused;
		parameters["id"] = "Synth";
		CHECK(!song.client.call("midi.setPort", parameters).ok());
	}
}

TEST_CASE("the setting of a MIDI output port's MPE zone takes effect and forgives", "[integration]")
{
	Song song;
	song.track({{0, g_quarter, 60, 12}});
	run(song.client, "settings.set",
		{{"key", "midi.portSettings"},
			{"value",
				{{"dummy/out/Synth", {{"mpeOutput", {{"mode", "lower"}, {"channels", 99}, {"pitchRange", 200}}}}}}}});
	song.render(64);
	const Lines lines = song.take();
	CHECK(std::count(lines.begin(), lines.end(), "1 cc6=15") == 1);
	CHECK(std::count(lines.begin(), lines.end(), "16 cc6=96") == 1);
}
