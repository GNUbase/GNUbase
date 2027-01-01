// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/drumscore.h"

#include <string_view>
#include <utility>

namespace gnubase::engine::midi
{
	namespace
	{
		// A name with both words (at the start of a word each) has the settings; the first rule that fits counts.
		struct Rule
		{
			std::string_view word;
			std::string_view also;
			const char* instrumentType;
			uint8_t displayNote;
			const char* notehead = "default";
			const char* voice = "up1";
			const char* technique = "none";
		};

		constexpr std::array<Rule, 63> g_rules = {{
			{" hi hat", " pedal", "hiHat", 62, "x", "down1", "foot"},
			{" hi hat", " foot", "hiHat", 62, "x", "down1", "foot"},
			{" hi hat", " half", "hiHat", 79, "x", "up1", "halfOpen"},
			{" hi hat", " open", "hiHat", 79, "x", "up1", "open"},
			{" hi hat", "", "hiHat", 79, "x"},
			{" side stick", "", "snareDrum", 72, "x", "up1", "sideStick"},
			{" rim", " click", "snareDrum", 72, "x", "up1", "sideStick"},
			{" rim", "", "snareDrum", 72, "x", "up1", "rimShot"},
			{" snare", "", "snareDrum", 72},
			{" bass drum", "", "bassDrum", 65, "default", "down1"},
			{" floor", " high", "floorTom", 69},
			{" floor", "", "floorTom", 67},
			{" tom", " low mid", "tom", 74},
			{" tom", " hi mid", "tom", 76},
			{" tom", " high mid", "tom", 76},
			{" tom", " low", "tom", 71},
			{" tom", " mid", "tom", 74},
			{" tom", " high", "tom", 77},
			{" tom", "", "tom", 76},
			{" ride", " bell", "rideCymbal", 77, "diamond", "up1", "bell"},
			{" ride", "", "rideCymbal", 77, "x"},
			{" crash", " 2", "crashCymbal", 83, "x"},
			{" crash", "", "crashCymbal", 81, "x"},
			{" chin", "", "chinaCymbal", 84, "circleX"},
			{" splash", "", "splashCymbal", 84, "x"},
			{" clap", "", "handClap", 74, "x"},
			{" snap", "", "fingerSnap", 74, "x"},
			{" tambourine", "", "tambourine", 79, "triangleUp"},
			{" cowbell", "", "cowbell", 76, "triangleUp"},
			{" vibraslap", "", "vibraslap", 81, "diamond"},
			{" bongo", " low", "bongos", 74},
			{" bongo", "", "bongos", 76},
			{" conga", " mute", "congas", 74, "x", "up1", "mute"},
			{" conga", " low", "congas", 71},
			{" conga", " open", "congas", 74, "default", "up1", "open"},
			{" conga", "", "congas", 74},
			{" timbale", " low", "timbales", 74},
			{" timbale", "", "timbales", 76},
			{" agogo", " low", "agogo", 77, "triangleUp"},
			{" agogo", "", "agogo", 79, "triangleUp"},
			{" cabasa", "", "cabasa", 79, "x"},
			{" maraca", "", "maracas", 79, "x"},
			{" shaker", "", "shaker", 79, "x"},
			{" whistle", "", "whistle", 81, "triangleDown"},
			{" guiro", "", "guiro", 72, "slash", "up1", "scrape"},
			{" clave", "", "claves", 76, "x"},
			{" wood block", " low", "woodBlock", 74, "triangleDown"},
			{" wood block", "", "woodBlock", 76, "triangleDown"},
			{" cuica", " mute", "cuica", 74, "x", "up1", "mute"},
			{" cuica", " open", "cuica", 74, "default", "up1", "open"},
			{" cuica", "", "cuica", 74},
			{" triangle", " mute", "triangle", 81, "triangleUp", "up1", "mute"},
			{" triangle", " open", "triangle", 81, "triangleUp", "up1", "open"},
			{" triangle", "", "triangle", 81, "triangleUp"},
			{" castanet", "", "castanets", 76, "x"},
			{" sleigh", "", "sleighBells", 79, "x"},
			{" jingle", "", "sleighBells", 79, "x"},
			{" surdo", " mute", "surdo", 65, "x", "down1", "mute"},
			{" surdo", "", "surdo", 65, "default", "down1"},
			{" sticks", "", "sticks", 72, "x"},
			{" gong", "", "gong", 84, "circled"},
			{" tam tam", "", "gong", 84, "circled"},
			{" cymbal", "", "crashCymbal", 81, "x"},
		}};

		// The name in lower case, its words after one space each, with one spelling for the common ones.
		std::string words(const std::string& name)
		{
			std::string text = " ";
			for (const char character : name)
			{
				if ((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9'))
					text += character;
				else if (character >= 'A' && character <= 'Z')
					text += static_cast<char>(character - 'A' + 'a');
				else if (text.back() != ' ')
					text += ' ';
			}
			constexpr std::array<std::pair<std::string_view, std::string_view>, 9> spellings = {
				{{" hihat", " hi hat"}, {" kick", " bass drum"}, {" bassdrum", " bass drum"},
					{" cross stick", " side stick"}, {" sidestick", " side stick"}, {" hand clap", " clap"},
					{" handclap", " clap"}, {" woodblock", " wood block"}, {" tomtom", " tom"}}};
			for (const auto& [from, to] : spellings)
				if (const size_t at = text.find(from); at != std::string::npos)
					text.replace(at, from.size(), to);
			return text;
		}
	}

	DrumScore drumScoreFor(const std::string& name, uint8_t fallback)
	{
		const std::string text = words(name);
		const auto has = [&text](std::string_view word) { return text.find(word) != std::string::npos; };
		for (const Rule& rule : g_rules)
			if (has(rule.word) && has(rule.also))
				return {rule.displayNote, rule.notehead, rule.voice, rule.instrumentType, rule.technique};
		DrumScore score;
		score.displayNote = fallback;
		return score;
	}

	void setDrumScore(DrumMap& map, int pitch)
	{
		DrumSound& sound = map.sounds.at(static_cast<size_t>(pitch));
		sound.score = drumScoreFor(sound.name, static_cast<uint8_t>(pitch));
	}
}
