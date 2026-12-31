// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/formatconverter.h"

#include "engine/audio/downmix.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>

namespace gnubase::engine
{
	namespace
	{
		const std::vector<Speaker>& layoutOf(ChannelFormat format)
		{
			return speakers(format);
		}

		// Whether the speaker is on the left or the right of the room: the listens fold it onto the front speaker of
		// its side (p. 834).
		bool isLeftSide(Speaker speaker)
		{
			switch (speaker)
			{
			case Speaker::Ls:
			case Speaker::Sl:
			case Speaker::Tfl:
			case Speaker::Tbl:
			case Speaker::Tsl:
				return true;
			default:
				return false;
			}
		}

		bool isRightSide(Speaker speaker)
		{
			switch (speaker)
			{
			case Speaker::Rs:
			case Speaker::Sr:
			case Speaker::Tfr:
			case Speaker::Tbr:
			case Speaker::Tsr:
				return true;
			default:
				return false;
			}
		}

		double levelFactor(ConverterKind kind, const FormatConverter& settings)
		{
			double decibels = 0.0;
			switch (kind)
			{
			case ConverterKind::Center:
				decibels = settings.centerLevel;
				break;
			case ConverterKind::Lfe:
				decibels = settings.lfeLevel;
				break;
			case ConverterKind::Surround:
				decibels = settings.surroundLevel;
				break;
			case ConverterKind::Side:
				decibels = settings.sideLevel;
				break;
			case ConverterKind::Top:
				decibels = settings.topLevel;
				break;
			case ConverterKind::Front:
				decibels = 0.0;
				break;
			}
			return decibels == 0.0 ? 1.0 : std::pow(10.0, decibels / 20.0);
		}

		// The channels of a format that play: not muted, and while any is soloed, only the soloed ones. The solo
		// buttons of a kind and the LFE channel's solo them all.
		std::vector<uint8_t> played(
			const std::vector<Speaker>& layout, const SpeakerStates& states, const FormatConverter& settings)
		{
			const auto likedKind = [&settings](Speaker speaker)
			{
				switch (converterKind(speaker))
				{
				case ConverterKind::Front:
				case ConverterKind::Center:
					return settings.soloFront;
				case ConverterKind::Lfe:
					return settings.soloLfe;
				case ConverterKind::Surround:
					return settings.soloSurround;
				case ConverterKind::Side:
					return settings.soloSide;
				case ConverterKind::Top:
					return settings.soloTop;
				}
				return false;
			};
			bool anySolo = false;
			for (const Speaker speaker : layout)
				anySolo = anySolo || (states.at(speaker) & SpeakerStates::Solo) != 0 || likedKind(speaker);
			std::vector<uint8_t> result(layout.size(), 1);
			for (size_t c = 0; c < layout.size(); ++c)
			{
				const Speaker speaker = layout[c];
				const uint8_t flags = states.at(speaker);
				const bool soloed = (flags & SpeakerStates::Solo) != 0 || likedKind(speaker);
				if ((flags & SpeakerStates::Mute) != 0 || (anySolo && !soloed))
					result[c] = 0;
			}
			return result;
		}

		void readFlag(const Json& json, const char* key, bool& value, const std::string& name)
		{
			if (!json.contains(key))
				return;
			const Json& given = json.at(key);
			if (!given.is_boolean())
				throw std::invalid_argument(name + "." + key + " must be true or false");
			value = given.get<bool>();
		}

		void readLevel(const Json& json, const char* key, double& value, const std::string& name)
		{
			if (!json.contains(key))
				return;
			const Json& given = json.at(key);
			if (!given.is_number())
				throw std::invalid_argument(name + "." + key + " must be a number");
			const double decibels = given.get<double>();
			if (decibels < -144.0 || decibels > 12.0)
				throw std::invalid_argument(name + "." + key + " must be from -144 to 12 dB");
			value = decibels;
		}

		// The solo and mute flags of a list of speaker names, e.g. ["Ls", "Rs"], built on fallback.
		SpeakerStates readStates(
			const Json& json, const char* key, const SpeakerStates& fallback, const std::string& name)
		{
			SpeakerStates states = fallback;
			if (!json.contains(key))
				return states;
			const Json& given = json.at(key);
			if (!given.is_object())
				throw std::invalid_argument(name + "." + key + " must be an object");
			for (const bool solo : {true, false})
			{
				const char* flag = solo ? "solo" : "mute";
				if (!given.contains(flag))
					continue;
				const Json& list = given.at(flag);
				if (!list.is_array())
					throw std::invalid_argument(name + "." + key + "." + flag + " must be an array of speakers");
				const uint8_t bit = solo ? SpeakerStates::Solo : SpeakerStates::Mute;
				for (size_t s = 0; s < g_speakerCount; ++s)
					states.flags[s] &= static_cast<uint8_t>(~bit);
				for (const Json& item : list)
				{
					if (!item.is_string())
						throw std::invalid_argument(name + "." + key + "." + flag + " must be an array of strings");
					const std::string speakerName = item.get<std::string>();
					const std::optional<Speaker> speaker = speakerFromName(speakerName);
					if (!speaker.has_value())
						throw std::invalid_argument(
							name + "." + key + "." + flag + " has no speaker named \"" + speakerName + "\"");
					states.at(*speaker) |= bit;
				}
			}
			return states;
		}

		Json statesToJson(const SpeakerStates& states)
		{
			Json solo = Json::array();
			Json mute = Json::array();
			for (size_t s = 0; s < g_speakerCount; ++s)
			{
				const uint8_t flags = states.flags[s];
				if ((flags & SpeakerStates::Solo) != 0)
					solo.push_back(speakerName(static_cast<Speaker>(s)));
				if ((flags & SpeakerStates::Mute) != 0)
					mute.push_back(speakerName(static_cast<Speaker>(s)));
			}
			return Json{{"solo", std::move(solo)}, {"mute", std::move(mute)}};
		}
	}

	bool ltRtConversion(ChannelFormat from, ChannelFormat to) noexcept
	{
		return from == ChannelFormat::Surround51 && to == ChannelFormat::Stereo;
	}

	ConverterKind converterKind(Speaker speaker) noexcept
	{
		switch (speaker)
		{
		case Speaker::C:
			return ConverterKind::Center;
		case Speaker::Lfe:
			return ConverterKind::Lfe;
		case Speaker::Ls:
		case Speaker::Rs:
		case Speaker::Cs:
			return ConverterKind::Surround;
		case Speaker::Sl:
		case Speaker::Sr:
			return ConverterKind::Side;
		case Speaker::Tfl:
		case Speaker::Tfr:
		case Speaker::Tbl:
		case Speaker::Tbr:
		case Speaker::Tsl:
		case Speaker::Tsr:
			return ConverterKind::Top;
		default:
			return ConverterKind::Front;
		}
	}

	bool operator==(const FormatConverter& a, const FormatConverter& b)
	{
		return std::tie(a.centerLevel, a.lfeLevel, a.surroundLevel, a.sideLevel, a.topLevel, a.globalGain, a.soloFront,
				   a.soloSurround, a.soloSide, a.soloTop, a.soloLfe, a.listenToCenter, a.listenSurroundFront,
				   a.lfeLowPass, a.ltRt, a.ltRtPhaseShift) ==
			std::tie(b.centerLevel, b.lfeLevel, b.surroundLevel, b.sideLevel, b.topLevel, b.globalGain, b.soloFront,
				b.soloSurround, b.soloSide, b.soloTop, b.soloLfe, b.listenToCenter, b.listenSurroundFront, b.lfeLowPass,
				b.ltRt, b.ltRtPhaseShift) &&
			a.inputs.flags == b.inputs.flags && a.outputs.flags == b.outputs.flags;
	}

	std::vector<float> formatConverterGains(
		ChannelFormat from, ChannelFormat to, const FormatConverter& settings, double centerGain)
	{
		const std::vector<Speaker>& sources = layoutOf(from);
		const std::vector<Speaker>& targets = layoutOf(to);
		std::vector<float> gains(sources.size() * targets.size(), 0.0f);
		if (gains.empty())
			return gains;
		const std::vector<uint8_t> playedInputs = played(sources, settings.inputs, settings);
		const std::vector<uint8_t> playedOutputs = played(targets, settings.outputs, settings);
		const auto placeOf = [](const std::vector<Speaker>& layout, Speaker speaker)
		{
			const auto found = std::find(layout.begin(), layout.end(), speaker);
			return found == layout.end() ? layout.size() : static_cast<size_t>(found - layout.begin());
		};
		const auto anyPlayed = [](const std::vector<uint8_t>& channels)
		{ return std::any_of(channels.begin(), channels.end(), [](uint8_t on) { return on != 0; }); };
		if (!anyPlayed(playedInputs) || !anyPlayed(playedOutputs))
			return gains;
		const size_t center = placeOf(targets, Speaker::C);
		const size_t left = placeOf(targets, Speaker::L);
		const size_t right = placeOf(targets, Speaker::R);
		const double minus3 = std::sqrt(0.5);
		if (settings.listenToCenter)
		{
			// Listen to Solo Channels on Center Channel (p. 834): every channel that plays goes to the center one, or
			// in equal parts to the left and right speakers where the destination has no center channel.
			for (size_t c = 0; c < sources.size(); ++c)
			{
				if (playedInputs[c] == 0)
					continue;
				const double level = levelFactor(converterKind(sources[c]), settings);
				if (center < targets.size())
					gains[(center * sources.size()) + c] = static_cast<float>(level);
				else
				{
					if (left < targets.size())
						gains[(left * sources.size()) + c] = static_cast<float>(level * minus3);
					if (right < targets.size())
						gains[(right * sources.size()) + c] = static_cast<float>(level * minus3);
				}
			}
		}
		else if (settings.listenSurroundFront)
		{
			// Listen to Surround Channels on Front Channels (p. 834): the surround and side channels alone, each one on
			// the front speaker of its side at -6.02 dB, as the Control Room's listen folds them (soloGains), and the
			// center surround channel in equal parts to the left and the right one. Where the destination has no front
			// speaker on its side, the channel goes to the center speaker, and to the first one where it has none.
			const auto frontOf = [&](bool leftSide)
			{
				const size_t side = leftSide ? left : right;
				return side < targets.size() ? side : (center < targets.size() ? center : 0);
			};
			const auto add = [&gains, columns = sources.size()](size_t to, size_t from, double gain)
			{ gains[(to * columns) + from] += static_cast<float>(gain); };
			constexpr double minus6 = 0.5;
			for (size_t c = 0; c < sources.size(); ++c)
			{
				if (playedInputs[c] == 0)
					continue;
				const Speaker source = sources[c];
				const ConverterKind kind = converterKind(source);
				if (kind != ConverterKind::Surround && kind != ConverterKind::Side)
					continue;
				const double level = minus6 * levelFactor(kind, settings);
				if (source == Speaker::Cs && left < targets.size() && right < targets.size())
				{
					add(left, c, level * minus3);
					add(right, c, level * minus3);
				}
				else if (isLeftSide(source) || source == Speaker::Cs)
					add(frontOf(true), c, level);
				else
					add(frontOf(false), c, level);
			}
			for (size_t t = 0; t < targets.size(); ++t)
				if (playedOutputs[t] == 0)
					std::fill_n(gains.begin() + static_cast<std::ptrdiff_t>(t * sources.size()), sources.size(), 0.0f);
		}
		else
		{
			gains = conversionGains(from, to, centerGain);
			if (settings.ltRt && ltRtConversion(from, to))
				downmix::encodeLtRt(gains, from, to);
			for (size_t t = 0; t < targets.size(); ++t)
			{
				for (size_t c = 0; c < sources.size(); ++c)
				{
					float& gain = gains[(t * sources.size()) + c];
					if (playedInputs[c] == 0 || playedOutputs[t] == 0)
						gain = 0.0f;
					else if (gain != 0.0f)
						gain = static_cast<float>(gain * levelFactor(converterKind(sources[c]), settings));
				}
			}
		}
		if (settings.globalGain != 0.0)
		{
			const float factor = static_cast<float>(std::pow(10.0, settings.globalGain / 20.0));
			for (float& gain : gains)
				gain *= factor;
		}
		return gains;
	}

	Json formatConverterToJson(const FormatConverter& converter)
	{
		return Json{{"centerLevel", converter.centerLevel}, {"lfeLevel", converter.lfeLevel},
			{"surroundLevel", converter.surroundLevel}, {"sideLevel", converter.sideLevel},
			{"topLevel", converter.topLevel}, {"gain", converter.globalGain},
			{"inputs", statesToJson(converter.inputs)}, {"outputs", statesToJson(converter.outputs)},
			{"soloFront", converter.soloFront}, {"soloSurround", converter.soloSurround},
			{"soloSide", converter.soloSide}, {"soloTop", converter.soloTop}, {"soloLfe", converter.soloLfe},
			{"listenToCenter", converter.listenToCenter}, {"listenSurroundFront", converter.listenSurroundFront},
			{"lfeLowPass", converter.lfeLowPass}, {"ltRt", converter.ltRt},
			{"ltRtPhaseShift", converter.ltRtPhaseShift}};
	}

	FormatConverter formatConverterFromJson(const Json& json, const FormatConverter& fallback, const std::string& name)
	{
		if (!json.is_object())
			throw std::invalid_argument(name + " must be an object");
		FormatConverter converter = fallback;
		readLevel(json, "centerLevel", converter.centerLevel, name);
		readLevel(json, "lfeLevel", converter.lfeLevel, name);
		readLevel(json, "surroundLevel", converter.surroundLevel, name);
		readLevel(json, "sideLevel", converter.sideLevel, name);
		readLevel(json, "topLevel", converter.topLevel, name);
		readLevel(json, "gain", converter.globalGain, name);
		converter.inputs = readStates(json, "inputs", fallback.inputs, name);
		converter.outputs = readStates(json, "outputs", fallback.outputs, name);
		readFlag(json, "soloFront", converter.soloFront, name);
		readFlag(json, "soloSurround", converter.soloSurround, name);
		readFlag(json, "soloSide", converter.soloSide, name);
		readFlag(json, "soloTop", converter.soloTop, name);
		readFlag(json, "soloLfe", converter.soloLfe, name);
		readFlag(json, "listenToCenter", converter.listenToCenter, name);
		readFlag(json, "listenSurroundFront", converter.listenSurroundFront, name);
		readFlag(json, "lfeLowPass", converter.lfeLowPass, name);
		readFlag(json, "ltRt", converter.ltRt, name);
		readFlag(json, "ltRtPhaseShift", converter.ltRtPhaseShift, name);
		// Switching the Lt/Rt encoding on sets the surround level, as the reference manual says (p. 835), unless the
		// same change gives one; a project file that kept the encoding and its level keeps both.
		if (converter.ltRt && !fallback.ltRt && !json.contains("surroundLevel"))
			converter.surroundLevel = downmix::g_ltRtSurroundLevel;
		return converter;
	}
}
