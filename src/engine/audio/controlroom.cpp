// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/controlroom.h"

#include "engine/audio/downmix.h"

#include "engine/document/channelformat.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/settings/store.h"
#include "engine/settings/usersettings.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr const char* g_setting = "audio.controlRoom";
		// The user's own presets of the control room's channels (reference manual p. 40), which save their insert
		// slots too once the channels have some.
		constexpr const char* g_presetsSetting = "audio.controlRoomPresets";

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// The channel types a user adds (reference manual pp. 521-522): the state's list of them, how many there can
		// be, the name of the first, and the only format they have, if they have only one.
		struct ChannelType
		{
			const char* type;
			const char* list;
			size_t most;
			const char* name;
			const char* format;
			bool input;
		};
		constexpr std::array<ChannelType, 4> g_types = {
			{{"monitor", "monitors", ControlRoomRouting::g_monitors, "Monitor", nullptr, false},
				{"phones", "phones", 1, "Phones", "stereo", false},
				{"external", "externals", ControlRoomRouting::g_externals, "External", nullptr, true},
				{"talkback", "talkbacks", 1, "Talkback", "mono", true}}};

		ChannelType typeOf(const std::string& name)
		{
			const auto* const found = std::find_if(g_types.data(), g_types.data() + g_types.size(),
				[&name](const ChannelType& type) { return name == type.type; });
			if (found == g_types.data() + g_types.size())
				throw CommandError("there is no control room channel type " + name); // the schema refuses it before
			return *found;
		}

		// What an output that listens to a source has: the control room channel, the phones and each cue channel.
		Json playDefaults(const std::string& source)
		{
			return {{"on", true}, {"source", source}, {"level", 0.0}, {"click", false}, {"clickLevel", 0.0},
				{"clickPan", 0.0}};
		}

		Json cueDefaults(const std::string& slot)
		{
			Json cue = playDefaults("cue" + slot);
			cue.update({{"talkback", true}, {"talkbackLevel", 0.0}});
			return cue;
		}

		constexpr std::array<const char*, 6> g_soloFields = {
			"soloLeftRight", "soloFront", "soloSurround", "soloLfe", "soloCenter", "soloSurroundFront"};

		bool isSoloField(const std::string& key)
		{
			return std::find(g_soloFields.begin(), g_soloFields.end(), key) != g_soloFields.end();
		}

		Json downmixDefaults()
		{
			return {{"centerLevel", 0.0}, {"lfeLevel", 0.0}, {"surroundLevel", 0.0}, {"sideLevel", 0.0},
				{"topLevel", 0.0}, {"gain", 0.0}, {"lfeLowPass", false}, {"ltRt", false}, {"ltRtPhaseShift", false}};
		}

		Json defaults()
		{
			Json state = playDefaults("mix");
			state.update({{"enabled", false}, {"dim", false}, {"dimLevel", -30.0}, {"referenceLevel", 0.0},
				{"reference", false}, {"listen", true}, {"listenMode", "afl"}, {"monitor", 1}, {"talkDim", -20.0},
				{"dimCues", false}, {"autoDisableTalkback", "off"}, {"cues", Json::object()}});
			for (const ChannelType& type : g_types)
				state[type.list] = Json::array();
			for (size_t slot = 1; slot <= g_maxCueMixes; ++slot)
				state["cues"][std::to_string(slot)] = cueDefaults(std::to_string(slot));
			return state;
		}

		Json channelDefaults(const ChannelType& type)
		{
			Json channel = {{"ports", Json::array()}, {"gain", 0.0}, {"phase", false}};
			if (std::string(type.type) == "phones")
			{
				channel.update(playDefaults("mix"));
				channel["listen"] = false;
			}
			else if (std::string(type.type) == "monitor")
			{
				channel["downmixPresets"] = Json::array({downmixDefaults()});
				channel["downmixPreset"] = 1;
			}
			return channel;
		}

		// The setting with every member, since one written by hand or by an older GNUbase may lack some.
		Json complete(const Json& saved)
		{
			Json state = defaults();
			const Json cues = saved.value("cues", Json::object());
			for (const auto& [key, value] : saved.items())
				if (key != "cues" && !isSoloField(key))
					state[key] = value;
			for (const auto& [slot, cue] : cues.items())
				if (state["cues"].contains(slot))
					state["cues"][slot].update(cue);
			for (const ChannelType& type : g_types)
				for (Json& channel : state[type.list])
				{
					Json whole = channelDefaults(type);
					if (whole.contains("downmixPresets"))
					{
						// A monitor's downmix presets: the ones it saved, or a downmix saved on its own, before a
						// monitor kept several, which is its first one.
						Json presets = Json::array();
						const Json presetsGiven =
							channel.contains("downmixPresets") ? channel.at("downmixPresets") : Json::array();
						if (presetsGiven.is_array())
							for (const Json& one : presetsGiven)
							{
								Json preset = downmixDefaults();
								if (one.is_object())
									preset.update(one);
								presets.push_back(std::move(preset));
							}
						if (presets.empty())
						{
							Json preset = downmixDefaults();
							if (channel.contains("downmix") && channel.at("downmix").is_object())
							{
								const Json& downmix = channel.at("downmix");
								preset.update(downmix);
								// Its surroundLevel reached the side and top channels too, which had levels of
								// their own only later.
								if (!downmix.contains("sideLevel"))
									preset["sideLevel"] = preset.at("surroundLevel");
								if (!downmix.contains("topLevel"))
									preset["topLevel"] = preset.at("surroundLevel");
							}
							presets.push_back(std::move(preset));
						}
						if (!channel.contains("format") || !channel.at("format").is_string())
							whole["format"] = "stereo";
						whole.update(channel);
						whole.erase("downmix");
						whole["downmixPresets"] = std::move(presets);
						const bool chosen =
							channel.contains("downmixPreset") && channel.at("downmixPreset").is_number_integer();
						const auto selected = chosen ? channel.at("downmixPreset").get<size_t>() : size_t{1};
						whole["downmixPreset"] = std::clamp(selected, size_t{1}, whole.at("downmixPresets").size());
					}
					else
					{
						whole.update(channel);
					}
					channel = std::move(whole);
				}
			return state;
		}

		// A source's name (mix, cue1 to cue8, external1 to external6) as an index into ControlRoomRouting::sources.
		size_t sourceIndex(const std::string& name)
		{
			const size_t digits = name.find_first_of("0123456789");
			if (digits == std::string::npos)
				return 0;
			const size_t number = std::stoul(name.substr(digits));
			return name[0] == 'c' ? number : g_maxCueMixes + number;
		}

		Json sourceSchema()
		{
			Json names = {"mix"};
			for (size_t cue = 1; cue <= g_maxCueMixes; ++cue)
				names.push_back("cue" + std::to_string(cue));
			for (size_t external = 1; external <= ControlRoomRouting::g_externals; ++external)
				names.push_back("external" + std::to_string(external));
			return {{"type", "string"}, {"enum", std::move(names)}};
		}

		Json range(double from, double to)
		{
			return {{"type", "number"}, {"minimum", from}, {"maximum", to}};
		}

		Json boolean()
		{
			return {{"type", "boolean"}};
		}

		Json playSchema()
		{
			Json properties = {{"on", boolean()}, {"source", sourceSchema()}, {"level", range(-144, 6)},
				{"click", boolean()}, {"clickLevel", range(-144, 6)}, {"clickPan", range(-1, 1)}};
			return properties;
		}

		// The members controlRoom.set changes.
		Json roomSchema()
		{
			Json properties = playSchema();
			properties.update({{"enabled", boolean()}, {"dim", boolean()}, {"dimLevel", range(-144, 0)},
				{"referenceLevel", range(-144, 6)}, {"reference", boolean()}, {"listen", boolean()},
				{"listenMode", {{"type", "string"}, {"enum", {"afl", "pfl"}}}},
				{"monitor",
					{{"type", "integer"}, {"minimum", 1},
						{"maximum", static_cast<int>(ControlRoomRouting::g_monitors)}}},
				{"talkDim", range(-144, 0)}, {"dimCues", boolean()},
				{"autoDisableTalkback", {{"type", "string"}, {"enum", {"off", "recording", "playback"}}}},
				{"soloLeftRight", boolean()}, {"soloFront", boolean()}, {"soloSurround", boolean()},
				{"soloLfe", boolean()}, {"soloCenter", boolean()}, {"soloSurroundFront", boolean()}});
			return properties;
		}

		Json cueSchema()
		{
			Json properties = playSchema();
			properties.update({{"talkback", boolean()}, {"talkbackLevel", range(-144, 6)}});
			return properties;
		}

		Json downmixSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"format", {{"type", "string"}, {"enum", formatNames()}}}, {"centerLevel", range(-144, 12)},
						{"lfeLevel", range(-144, 12)}, {"surroundLevel", range(-144, 12)},
						{"sideLevel", range(-144, 12)}, {"topLevel", range(-144, 12)}, {"gain", range(-144, 12)},
						{"lfeLowPass", boolean()}, {"ltRt", boolean()}, {"ltRtPhaseShift", boolean()}}},
				{"additionalProperties", false}};
		}

		Json channelSchema()
		{
			Json properties = playSchema();
			properties.update({{"name", {{"type", "string"}, {"minLength", 1}}},
				{"format", {{"type", "string"}, {"enum", formatNames()}}},
				{"ports", {{"type", "array"}, {"items", {{"type", "string"}}}}}, {"gain", range(-24, 24)},
				{"phase", boolean()}, {"listen", boolean()}, {"downmix", downmixSchema()},
				{"downmixPreset", {{"type", "integer"}, {"minimum", 1}}}});
			return properties;
		}

		// What the state of a channel also has, which no command sets of its own: a monitor's downmix presets. The
		// downmix of controlRoom.setChannel is no member of the state, the presets holding their levels.
		Json channelResultSchema()
		{
			Json properties = channelSchema();
			properties.erase("downmix");
			properties["downmixPresets"] = {{"type", "array"}, {"items", downmixSchema()}};
			return properties;
		}

		// Copies the members of properties that a command gives.
		void take(Json& to, const Json& parameters, const Json& properties)
		{
			for (const auto& property : properties.items())
				if (const auto given = parameters.find(property.key()); given != parameters.end())
					to[property.key()] = *given;
		}

		// The channels of a state as one of the user's own presets keeps them (reference manual pp. 40, 528-530):
		// what the Control Room page sets up, each channel with its name, format, device ports, input gain and phase
		// and, a monitor, its downmix presets. What a channel plays, its level and its switches are the user's, as on
		// the Main tab, and the cue mixes aren't the control room's.
		Json presetChannels(const Json& state)
		{
			Json preset = Json::object();
			for (const ChannelType& type : g_types)
			{
				preset[type.list] = Json::array();
				for (const Json& channel : state.at(type.list))
				{
					Json kept = {{"name", channel.at("name")}, {"format", channel.at("format")},
						{"ports", channel.at("ports")}, {"gain", channel.at("gain")}, {"phase", channel.at("phase")}};
					if (channel.contains("downmixPresets"))
					{
						kept["downmixPresets"] = channel.at("downmixPresets");
						kept["downmixPreset"] = channel.at("downmixPreset");
					}
					preset[type.list].push_back(std::move(kept));
				}
			}
			return preset;
		}

		// A channel of a preset: what presetChannels keeps of one.
		Json presetChannelSchema()
		{
			Json properties = {{"name", {{"type", "string"}, {"minLength", 1}}},
				{"format", {{"type", "string"}, {"enum", formatNames()}}},
				{"ports", {{"type", "array"}, {"items", {{"type", "string"}}}}}, {"gain", range(-24, 24)},
				{"phase", boolean()}, {"downmixPresets", {{"type", "array"}, {"items", downmixSchema()}}},
				{"downmixPreset", {{"type", "integer"}, {"minimum", 1}}}};
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", {"name", "format"}}};
		}

		// The parameters of controlRoom.applyPreset, controlRoom.savePreset and controlRoom.removePreset: the name
		// of one of the user's own presets.
		Json presetParameters()
		{
			return {{"type", "object"}, {"additionalProperties", false},
				{"properties", {{"name", {{"type", "string"}}}}}, {"required", {"name"}}};
		}

		// What controlRoom.presets, controlRoom.savePreset and controlRoom.removePreset return.
		Json presetsResult()
		{
			Json properties = {{"name", {{"type", "string"}}}, {"exclusiveMonitorPorts", boolean()}};
			for (const ChannelType& type : g_types)
				properties[type.list] = {{"type", "array"}, {"items", presetChannelSchema()}};
			Json preset = {{"type", "object"}, {"properties", std::move(properties)}};
			return {{"type", "object"},
				{"properties", {{"presets", {{"type", "array"}, {"items", std::move(preset)}}}}},
				{"required", {"presets"}}};
		}

		float gainOf(const Json& decibels)
		{
			return static_cast<float>(volumeGain(decibels.get<double>()));
		}

		float inputGain(const Json& channel)
		{
			return gainOf(channel.at("gain")) * (channel.at("phase").get<bool>() ? -1.0f : 1.0f);
		}

		ChannelFormat formatOf(const Json& channel)
		{
			return formatFromName(channel.at("format").get<std::string>()).value_or(ChannelFormat::Stereo);
		}

		// A monitor's downmix preset that plays: the one it selected (reference manual pp. 527-528).
		Json& selectedDownmixPreset(Json& channel)
		{
			Json& presets = channel.at("downmixPresets");
			const auto selected = channel.value("downmixPreset", size_t{1});
			return presets.at(std::clamp(selected, size_t{1}, presets.size()) - 1);
		}

		const Json& selectedDownmixPreset(const Json& channel)
		{
			const Json& presets = channel.at("downmixPresets");
			const auto selected = channel.value("downmixPreset", size_t{1});
			return presets.at(std::clamp(selected, size_t{1}, presets.size()) - 1);
		}

		// A monitor's downmix preset format: the one chosen, or the monitor's own until one is chosen.
		std::string downmixFormatName(const Json& channel)
		{
			const Json& downmix = selectedDownmixPreset(channel);
			if (downmix.contains("format") && downmix.at("format").is_string())
				return downmix.at("format").get<std::string>();
			return channel.at("format").get<std::string>();
		}

		// The Channels section's speaker solos (reference manual pp. 524-525, 834).
		using SoloMatrix = std::array<float, g_maxFormatSpeakers * g_maxFormatSpeakers>;

		bool isLeftRight(Speaker speaker)
		{
			return speaker == Speaker::L || speaker == Speaker::R;
		}

		bool isFront(Speaker speaker)
		{
			return speaker == Speaker::M || speaker == Speaker::L || speaker == Speaker::R || speaker == Speaker::C;
		}

		bool isSurround(Speaker speaker)
		{
			switch (speaker)
			{
			case Speaker::Ls:
			case Speaker::Rs:
			case Speaker::Cs:
			case Speaker::Sl:
			case Speaker::Sr:
			case Speaker::Tfl:
			case Speaker::Tfr:
			case Speaker::Tbl:
			case Speaker::Tbr:
			case Speaker::Tsl:
			case Speaker::Tsr:
				return true;
			default:
				return false;
			}
		}

		bool isSoloed(Speaker speaker, const ControlRoomSolo& solo)
		{
			return (solo.leftRight && isLeftRight(speaker)) || (solo.front && isFront(speaker)) ||
				((solo.surround || solo.surroundFront) && isSurround(speaker)) || (solo.lfe && speaker == Speaker::Lfe);
		}

		// The gains of the control room channel's main mix input while the speaker solos are on: the soloed speakers
		// alone, all of them in the center, or the surround ones on the front speakers. The surround channels fold onto
		// the front speaker on their side at -6.02 dB (reference manual pp. 524-525, 834). Solos whose speakers the
		// main mix does not have are left out, so that they cannot silence it.
		void soloGains(SoloMatrix& gains, ChannelFormat format, const ControlRoomSolo& solo)
		{
			gains.fill(0.0f);
			const std::vector<Speaker>& layout = speakers(format);
			const size_t count = layout.size();
			if (count == 0 || count > g_maxFormatSpeakers)
				return;
			if (ambisonicsOrder(format) > 0)
			{
				for (size_t c = 0; c < count; ++c)
					gains[(c * count) + c] = 1.0f;
				return;
			}
			const auto present = [&layout](auto matches) { return std::any_of(layout.begin(), layout.end(), matches); };
			const bool hasSurround = present(isSurround);
			ControlRoomSolo active = solo;
			active.leftRight = solo.leftRight && present(isLeftRight);
			active.front = solo.front && present(isFront);
			active.surround = solo.surround && hasSurround;
			active.surroundFront = solo.surroundFront && hasSurround;
			active.lfe = solo.lfe && present([](Speaker speaker) { return speaker == Speaker::Lfe; });
			if (!active.leftRight && !active.front && !active.surround && !active.lfe && !active.surroundFront)
			{
				for (size_t c = 0; c < count; ++c)
					gains[(c * count) + c] = 1.0f;
				return;
			}
			constexpr auto none = static_cast<size_t>(-1);
			const auto indexOf = [&layout](Speaker speaker)
			{
				const auto found = std::find(layout.begin(), layout.end(), speaker);
				return found == layout.end() ? none : static_cast<size_t>(found - layout.begin());
			};
			const size_t center = indexOf(Speaker::C);
			const size_t left = indexOf(Speaker::L);
			const size_t right = indexOf(Speaker::R);
			const auto minus3 = static_cast<float>(std::sqrt(0.5));
			for (size_t c = 0; c < count; ++c)
			{
				const Speaker speaker = layout[c];
				if (!isSoloed(speaker, active))
					continue;
				if (active.center)
				{
					if (center != none)
					{
						gains[(center * count) + c] += 1.0f;
					}
					else if (left != none && right != none)
					{
						gains[(left * count) + c] += minus3;
						gains[(right * count) + c] += minus3;
					}
					else
					{
						gains[(c * count) + c] += 1.0f;
					}
				}
				else if (active.surroundFront && isSurround(speaker))
				{
					const bool leftSide = speaker == Speaker::Ls || speaker == Speaker::Sl || speaker == Speaker::Tfl ||
						speaker == Speaker::Tbl || speaker == Speaker::Tsl;
					const bool rightSide = speaker == Speaker::Rs || speaker == Speaker::Sr ||
						speaker == Speaker::Tfr || speaker == Speaker::Tbr || speaker == Speaker::Tsr;
					if (leftSide && left != none)
					{
						gains[(left * count) + c] += 0.5f;
					}
					else if (rightSide && right != none)
					{
						gains[(right * count) + c] += 0.5f;
					}
					else if (speaker == Speaker::Cs && left != none && right != none)
					{
						gains[(left * count) + c] += 0.5f * minus3;
						gains[(right * count) + c] += 0.5f * minus3;
					}
					else
					{
						gains[(c * count) + c] += 1.0f;
					}
				}
				else
				{
					gains[(c * count) + c] += 1.0f;
				}
			}
		}

		// The gains of a monitor's conversion from the main mix's format to its downmix preset's format and from that
		// to the monitor's format, converted twice with conversionGains (reference manual pp. 526, 834-835): speakers
		// of the same name stay as they are, the others fold as on the busses. The preset's levels scale them while
		// mixing, as they change without a new graph. encoding: the preset's Lt/Rt encoding replaces the surround
		// channels' plain fold with the matrix encoding above (p. 835).
		std::vector<float> monitorGains(
			ChannelFormat room, ChannelFormat downmix, ChannelFormat monitor, double centerGain, bool encoding = false)
		{
			const auto sources = static_cast<size_t>(channelCount(room));
			const auto folded = static_cast<size_t>(channelCount(downmix));
			const auto targets = static_cast<size_t>(channelCount(monitor));
			std::vector<float> gains(targets * sources, 0.0f);
			if (sources == 0 || folded == 0 || targets == 0)
				return gains;
			std::vector<float> toDownmix = conversionGains(room, downmix, centerGain);
			if (encoding)
				downmix::encodeLtRt(toDownmix, room, downmix);
			const std::vector<float> toMonitor = conversionGains(downmix, monitor, centerGain);
			for (size_t t = 0; t < targets; ++t)
				for (size_t d = 0; d < folded; ++d)
				{
					const float fold = toMonitor[(t * folded) + d];
					if (fold == 0.0f)
						continue;
					for (size_t c = 0; c < sources; ++c)
						gains[(t * sources) + c] += fold * toDownmix[(d * sources) + c];
				}
			return gains;
		}

		// out += in, at a gain that glides over the block.
		void add(float* out, const float* in, uint32_t frames, float from, float to) noexcept
		{
			const float step = (to - from) / static_cast<float>(frames);
			for (uint32_t i = 0; i < frames; ++i)
				out[i] += in[i] * (from + (step * static_cast<float>(i + 1)));
		}

		// The Lt/Rt encoding of a downmix preset, its low-pass on the LFE channel and its phase shift (reference
		// manual p. 835) come from downmix.h, which the format converter uses too (#188).
		static_assert(downmix::g_frontTurnCorners.size() == ControlRoomRouting::g_turnSections);
	}

	Json controlRoomSchema()
	{
		Json properties = roomSchema();
		Json channel = {{"type", "object"}, {"properties", channelResultSchema()}, {"required", {"name", "format"}}};
		for (const ChannelType& type : g_types)
			properties[type.list] = {{"type", "array"}, {"maxItems", type.most}, {"items", channel}};
		properties["cues"] = {
			{"type", "object"}, {"additionalProperties", {{"type", "object"}, {"properties", cueSchema()}}}};
		return {{"type", "object"}, {"properties", std::move(properties)}};
	}

	ControlRoom::ControlRoom(const settings::Store& settings) : m_settings(settings), m_saved(settings.value(g_setting))
	{
		m_phonesPreview = m_settings.get(settings::g_audioControlRoomPhonesPreview);
		apply(complete(m_saved));
	}

	Json ControlRoom::state() const
	{
		Json state = m_state;
		state["talk"] = m_talking;
		state["soloLeftRight"] = m_solo.leftRight;
		state["soloFront"] = m_solo.front;
		state["soloSurround"] = m_solo.surround;
		state["soloLfe"] = m_solo.lfe;
		state["soloCenter"] = m_solo.center;
		state["soloSurroundFront"] = m_solo.surroundFront;
		for (const ChannelType& type : g_types)
			for (Json& channel : state[type.list])
				channel["channels"] = channelCount(formatOf(channel));
		return state;
	}

	void ControlRoom::apply(Json next)
	{
		m_state = std::move(next);
		// Use Reference Level (p. 527): while the switch is on, the control room channel's level is the reference
		// level, so a change of that one is the level it plays, and what its field shows.
		if (m_state.value("reference", false))
			m_state["level"] = m_state.at("referenceLevel");
		m_talking = m_talking && !m_state.at("talkbacks").empty();
		m_enabled.store(m_state.at("enabled").get<bool>(), std::memory_order_relaxed);
		m_preFader.store(m_state.at("listenMode") == "pfl", std::memory_order_relaxed);
		Json routed = {{"enabled", m_state.at("enabled")}, {"listenMode", m_state.at("listenMode")},
			{"phonesPreview", m_phonesPreview}};
		for (const ChannelType& type : g_types)
			for (const Json& channel : m_state.at(type.list))
			{
				Json entry = {{"format", channel.at("format")}, {"ports", channel.at("ports")}};
				if (std::string(type.type) == "monitor")
				{
					// The preset's output configuration and its filters and encoding shape the routing, so that a
					// change of them builds the graph again, as a change of the preset selected does.
					entry["downmixFormat"] = downmixFormatName(channel);
					const Json& preset = selectedDownmixPreset(channel);
					entry["downmixLfeLowPass"] = preset.value("lfeLowPass", false);
					entry["downmixLtRt"] = preset.value("ltRt", false);
					entry["downmixLtRtPhaseShift"] = preset.value("ltRtPhaseShift", false);
				}
				routed[type.list].push_back(std::move(entry));
			}
		if (routed != m_routed)
		{
			m_routed = std::move(routed);
			++m_number;
		}
		const auto play = [](const Json& from)
		{
			Play result;
			result.source = sourceIndex(from.at("source").get<std::string>());
			result.gain = from.at("on").get<bool>() ? gainOf(from.at("level")) : 0.0f;
			result.listen = from.value("listen", false);
			result.click = from.value("click", false) ? gainOf(from.at("clickLevel")) : 0.0f;
			result.clickPan = static_cast<float>(from.value("clickPan", 0.0));
			return result;
		};
		Levels levels;
		levels.number = m_number;
		levels.channel = play(m_state);
		if (m_state.at("dim").get<bool>())
			levels.channel.gain *= gainOf(m_state.at("dimLevel"));
		if (const Json& phones = m_state.at("phones"); !phones.empty())
		{
			levels.phones = play(phones[0]);
			levels.phones.gain *= inputGain(phones[0]);
		}
		for (size_t slot = 0; slot < g_maxCueMixes; ++slot)
		{
			const Json& cue = m_state.at("cues").at(std::to_string(slot + 1));
			levels.cues[slot] = play(cue);
			if (cue.at("on").get<bool>() && cue.at("talkback").get<bool>())
				levels.cues[slot].talkback = gainOf(cue.at("talkbackLevel"));
		}
		const Json& externals = m_state.at("externals");
		for (size_t external = 0; external < std::min(externals.size(), levels.externals.size()); ++external)
			levels.externals[external] = inputGain(externals[external]);
		// The same gains for the tracks that record the channels (input()).
		for (size_t external = 0; external < m_externalGains.size(); ++external)
			m_externalGains[external].store(
				external < externals.size() ? inputGain(externals[external]) : 1.0f, std::memory_order_relaxed);
		m_talkbackGain.store(
			m_state.at("talkbacks").empty() ? 1.0f : inputGain(m_state.at("talkbacks")[0]), std::memory_order_relaxed);
		const Json& monitors = m_state.at("monitors");
		if (const auto selected = m_state.at("monitor").get<size_t>(); selected >= 1 && selected <= monitors.size())
			levels.monitors.at(selected - 1) = inputGain(monitors[selected - 1]);
		for (size_t m = 0; m < monitors.size() && m < levels.downmix.size(); ++m)
		{
			const Json& preset = selectedDownmixPreset(monitors[m]);
			const float global = gainOf(preset.at("gain"));
			levels.downmix[m] = {global, global * gainOf(preset.at("centerLevel")),
				global * gainOf(preset.at("lfeLevel")), global * gainOf(preset.at("surroundLevel")),
				global * gainOf(preset.at("sideLevel")), global * gainOf(preset.at("topLevel"))};
		}
		levels.solo = m_solo;
		if (const Json& talkbacks = m_state.at("talkbacks"); m_talking && !talkbacks.empty())
			levels.talkback = inputGain(talkbacks[0]);
		levels.talkDim = gainOf(m_state.at("talkDim"));
		levels.dimCues = m_state.at("dimCues").get<bool>();
		const Json& disable = m_state.at("autoDisableTalkback");
		if (disable != "off")
			levels.autoDisable = disable == "recording" ? AutoDisable::Recording : AutoDisable::Playback;
		m_levels.writeBuffer() = levels;
		m_levels.publish();
	}

	bool ControlRoom::sync(Engine* engine)
	{
		if (const Json& saved = m_settings.value(g_setting); saved != m_saved)
		{
			m_saved = saved;
			apply(complete(saved));
			if (engine != nullptr)
				engine->broadcast("controlRoom.changed", state());
		}
		if (const bool preview = m_settings.get(settings::g_audioControlRoomPhonesPreview); preview != m_phonesPreview)
		{
			m_phonesPreview = preview;
			m_routed["phonesPreview"] = preview;
			++m_number;
		}
		return std::exchange(m_synced, m_number) != m_number;
	}

	bool ControlRoom::input(const ControlRoomInput& which, const std::vector<std::string>& deviceInputs,
		ChannelFormat& format, std::vector<int>& ports) const
	{
		format = ChannelFormat::None;
		ports.clear();
		const Json* channel = nullptr;
		switch (which.kind)
		{
		case ControlRoomInput::Kind::External:
			if (const Json& externals = m_state.at("externals"); which.number >= 1 && which.number <= externals.size())
				channel = &externals[static_cast<size_t>(which.number) - 1];
			break;
		case ControlRoomInput::Kind::Talkback:
			if (const Json& talkbacks = m_state.at("talkbacks"); !talkbacks.empty())
				channel = &talkbacks[0];
			break;
		case ControlRoomInput::Kind::None:
			break;
		}
		if (channel == nullptr)
			return false;
		format = formatOf(*channel);
		ports.assign(static_cast<size_t>(channelCount(format)), -1);
		const Json& wanted = channel->at("ports");
		for (size_t c = 0; c < std::min(ports.size(), wanted.size()); ++c)
			if (const auto at = std::find(deviceInputs.begin(), deviceInputs.end(), wanted[c]);
				at != deviceInputs.end())
				ports[c] = static_cast<int>(at - deviceInputs.begin());
		return true;
	}

	float ControlRoom::inputControl(const ControlRoomInput& which) const noexcept
	{
		switch (which.kind)
		{
		case ControlRoomInput::Kind::External:
			if (which.number >= 1 && which.number <= m_externalGains.size())
				return m_externalGains[which.number - 1].load(std::memory_order_relaxed);
			return 1.0f;
		case ControlRoomInput::Kind::Talkback:
			return m_talkbackGain.load(std::memory_order_relaxed);
		case ControlRoomInput::Kind::None:
			break;
		}
		return 1.0f;
	}

	Json ControlRoom::users(const std::string& port, bool input) const
	{
		Json users = Json::array();
		if (m_state.at("enabled").get<bool>())
			for (const ChannelType& type : g_types)
				for (const Json& channel : m_state.at(type.list))
					if (const Json& ports = channel.at("ports");
						type.input == input && std::find(ports.begin(), ports.end(), port) != ports.end())
						users.push_back(channel.at("name"));
		return users;
	}

	Json ControlRoom::meters() const
	{
		if (!enabled())
			return {};
		const auto decibels = [](float level)
		{
			const std::optional<double> db = analysis::decibels(level);
			return db ? Json(*db) : Json(nullptr);
		};
		const auto levels = [&decibels](const LevelReading& reading)
		{
			const auto channel = [&](const std::array<float, g_maxMeterChannels>& values)
			{
				Json result = Json::array();
				for (int c = 0; c < reading.channels; ++c)
					result.push_back(decibels(values[static_cast<size_t>(c)]));
				return result;
			};
			return Json{{"peak", channel(reading.peak)}, {"rms", channel(reading.rms)},
				{"peakMax", channel(reading.peakMax)}, {"rmsMax", channel(reading.rmsMax)}};
		};
		Json sources = Json::array();
		for (size_t s = 0; s < ControlRoomRouting::g_sources; ++s)
		{
			std::string name = "mix";
			if (s > 0)
			{
				const bool cue = s <= g_maxCueMixes;
				name = cue ? "cue" : "external";
				name += std::to_string(cue ? s : s - g_maxCueMixes);
			}
			sources.push_back(
				{{"source", std::move(name)}, {"peak", decibels(m_sourcePeak[s].load(std::memory_order_relaxed))}});
		}
		return {{"channel", levels(m_roomMeter.read())}, {"sources", std::move(sources)}};
	}

	void ControlRoom::resetMeters()
	{
		m_roomMeter.reset();
		m_sourceResets.fetch_add(1, std::memory_order_relaxed);
	}

	std::unique_ptr<const ControlRoomRouting> ControlRoom::routing(const RenderSnapshot& snapshot, double centerGain,
		PanLaw panLaw, const std::vector<std::string>& inputs, const std::vector<std::string>& outputs,
		uint32_t blockSize, int clickNode, double sampleRate)
	{
		if (!m_state.at("enabled").get<bool>())
			return nullptr;
		auto routing = std::make_unique<ControlRoomRouting>();
		routing->number = m_number;
		routing->panLaw = panLaw;
		routing->clickNode = clickNode;
		routing->phonesPreview = m_phonesPreview && !m_state.at("phones").empty();
		// Device channels by port name, -1 for none; a channel without ports is silent.
		const auto ports = [](const Json& channel, const std::vector<std::string>& names)
		{
			std::vector<int> found(static_cast<size_t>(channelCount(formatOf(channel))), -1);
			const Json& wanted = channel.at("ports");
			for (size_t c = 0; c < std::min(found.size(), wanted.size()); ++c)
				if (const auto at = std::find(names.begin(), names.end(), wanted[c]); at != names.end())
					found[c] = static_cast<int>(at - names.begin());
			return found;
		};
		std::array<ChannelFormat, ControlRoomRouting::g_sources> formats;
		formats.fill(ChannelFormat::None);
		formats[0] = ChannelFormat::Stereo;
		for (size_t b = 0; b < snapshot.busses.size(); ++b) // a bus's node has its index (graph::describe)
		{
			const RenderBus& bus = snapshot.busses[b];
			if (!bus.mainMix && !bus.cue)
				continue;
			const auto source = static_cast<size_t>(bus.cueSlot);
			formats.at(source) = bus.format;
			routing->sources.at(source).node = static_cast<int>(b);
		}
		routing->mainFormat = formats[0];
		const Json& externals = m_state.at("externals");
		for (size_t external = 0; external < std::min(externals.size(), ControlRoomRouting::g_externals); ++external)
		{
			const size_t source = 1 + g_maxCueMixes + external;
			formats.at(source) = formatOf(externals[external]);
			routing->sources.at(source).ports = ports(externals[external], inputs);
		}
		if (const Json& talkbacks = m_state.at("talkbacks"); !talkbacks.empty())
			routing->talkback = ports(talkbacks[0], inputs);
		const auto output = [&formats, centerGain](std::vector<int> to, ChannelFormat format)
		{
			ControlRoomRouting::Output result;
			result.ports = std::move(to);
			for (size_t source = 0; source < formats.size(); ++source)
				result.sources.at(source) = conversionGains(formats.at(source), format, centerGain);
			result.listen = conversionGains(formats[0], format, centerGain);
			result.talkback = conversionGains(ChannelFormat::Mono, format, centerGain);
			result.click = conversionGains(ChannelFormat::Mono, format, centerGain);
			return result;
		};
		routing->taken.assign(outputs.size(), false);
		const auto taking = [&routing](const std::vector<int>& used)
		{
			for (const int port : used)
				if (port >= 0)
					routing->taken[static_cast<size_t>(port)] = true;
		};
		const auto room = static_cast<size_t>(channelCount(formats[0]));
		std::vector<int> channels(room);
		for (size_t c = 0; c < room; ++c)
			channels[c] = static_cast<int>(c);
		routing->channel = output(std::move(channels), formats[0]);
		routing->room.resize(room * blockSize);
		for (size_t c = 0; c < room; ++c)
			routing->roomAudio.push_back(routing->room.data() + (c * blockSize));
		for (const Json& monitor : m_state.at("monitors"))
		{
			const ChannelFormat downmix = formatFromName(downmixFormatName(monitor)).value_or(formatOf(monitor));
			const Json& preset = selectedDownmixPreset(monitor);
			ControlRoomRouting::Monitor built;
			built.ports = ports(monitor, outputs);
			built.gains = monitorGains(formats[0], downmix, formatOf(monitor), centerGain);
			const std::vector<Speaker> roomSpeakers = speakers(formats[0]);
			const auto roomChannels = static_cast<size_t>(channelCount(formats[0]));
			built.lfe = roomChannels; // the room's size while it has no LFE channel
			for (size_t c = 0; c < roomChannels && c < roomSpeakers.size(); ++c)
				if (roomSpeakers[c] == Speaker::Lfe)
					built.lfe = c;
			// The Lt/Rt encoding of a 5.1 main mix that the preset downmixes to stereo, and its phase shift (p. 835).
			const bool encoding = preset.value("ltRt", false) && formats[0] == ChannelFormat::Surround51 &&
				downmix == ChannelFormat::Stereo;
			if (encoding)
				built.encoded = monitorGains(formats[0], downmix, formatOf(monitor), centerGain, true);
			if (preset.value("lfeLowPass", false) && built.lfe < roomChannels)
			{
				built.lfeFilter = dsp::Biquad::lowPass(sampleRate, downmix::g_lfeLowPassFrequency, std::sqrt(0.5));
				built.lowPassed.assign(blockSize, 0.0f);
			}
			if (encoding && preset.value("ltRtPhaseShift", false))
			{
				for (const double corner : downmix::g_frontTurnCorners)
					built.front.push_back(dsp::Biquad::allPass1(sampleRate, corner));
				for (const double corner : downmix::g_surroundTurnCorners)
					built.surround.push_back(dsp::Biquad::allPass1(sampleRate, corner));
				built.branch.assign(roomChannels, 0);
				for (size_t c = 0; c < roomChannels && c < roomSpeakers.size(); ++c)
					built.branch[c] = downmix::isSurroundSpeaker(roomSpeakers[c]) ? 1 : 0;
				built.filtered.assign(roomChannels * blockSize, 0.0f);
			}
			taking(built.ports);
			routing->monitors.push_back(std::move(built));
			routing->monitoring = true;
		}
		if (const Json& phones = m_state.at("phones"); !phones.empty())
		{
			routing->phones = output(ports(phones[0], outputs), formatOf(phones[0]));
			taking(routing->phones.ports);
		}
		for (const RenderBus& bus : snapshot.busses)
			if (bus.cue)
			{
				std::vector<int> to = ports({{"format", formatName(bus.format)}, {"ports", bus.ports}}, outputs);
				for (int& port : to)
					if (port >= 0 && routing->taken[static_cast<size_t>(port)])
						port = -1;
				routing->cues.at(static_cast<size_t>(bus.cueSlot) - 1) = output(std::move(to), bus.format);
			}
		return routing;
	}

	void ControlRoom::mix(const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block,
		const ControlRoomRouting::Output& output, float* const* to, int channels, const Play& play, float dim,
		float talking, Playing& playing, const float* soloFrom, const float* soloTo) noexcept
	{
		// Adds an input's channels, converted to the output's, while its gain or the one it glides from is audible.
		const auto play1 =
			[&](const std::vector<float>& gains, size_t inputs, const auto& input, float& now, float next)
		{
			const float from = now;
			now = next;
			if ((from == 0.0f && next == 0.0f) || inputs == 0)
				return;
			for (size_t c = 0; c < output.ports.size(); ++c)
			{
				const int port = output.ports[c];
				if (port < 0 || port >= channels)
					continue;
				for (size_t i = 0; i < inputs; ++i)
					if (const float gain = gains[(c * inputs) + i]; gain != 0.0f)
						if (const float* audio = input(i))
							add(to[port], audio, device.frames, from * gain, next * gain);
			}
		};
		for (size_t s = 0; s < ControlRoomRouting::g_sources; ++s)
		{
			const ControlRoomRouting::Source& source = routing.sources[s];
			float next = s == play.source ? play.gain * dim : 0.0f;
			if (s == 0 && play.listen)
				next *= block.listenDim;
			if (s > g_maxCueMixes)
				next *= m_current.externals[s - g_maxCueMixes - 1];
			if (s == 0 && soloFrom != nullptr && soloTo != nullptr)
			{
				// The control room channel's main mix input: a solo matrix that glides from the last block's to this
				// one's, so that changing the solos fades instead of jumping.
				const float from = playing.sources[0];
				playing.sources[0] = next;
				if (source.node < 0 || (from == 0.0f && next == 0.0f) || routing.roomAudio.empty())
					continue;
				const size_t room = routing.roomAudio.size();
				const auto inputs = static_cast<size_t>(block.graph.outputChannels(source.node));
				const float* const* audio = block.graph.audio(source.node);
				const size_t outputs = std::min(output.ports.size(), room);
				for (size_t c = 0; c < outputs; ++c)
				{
					const int port = output.ports[c];
					if (port < 0 || port >= channels)
						continue;
					for (size_t i = 0; i < inputs && i < room; ++i)
					{
						const float gainFrom = soloFrom[(c * room) + i];
						const float gainTo = soloTo[(c * room) + i];
						if ((gainFrom == 0.0f && gainTo == 0.0f) || audio[i] == nullptr)
							continue;
						add(to[port], audio[i], device.frames, from * gainFrom, next * gainTo);
					}
				}
				continue;
			}
			const auto audio = [&](size_t i) -> const float*
			{
				if (source.node >= 0)
					return block.graph.audio(source.node)[i];
				return source.ports[i] >= 0 ? device.inputs[source.ports[i]] : nullptr;
			};
			play1(output.sources[s],
				source.node >= 0 ? static_cast<size_t>(block.graph.outputChannels(source.node)) : source.ports.size(),
				audio, playing.sources[s], next);
		}
		play1(
			output.listen, static_cast<size_t>(block.listenChannels), [&](size_t i) { return block.listen[i]; },
			playing.listen, play.listen ? play.gain * dim : 0.0f);
		play1(
			output.talkback, routing.talkback.size(),
			[&](size_t i) { return routing.talkback[i] >= 0 ? device.inputs[routing.talkback[i]] : nullptr; },
			playing.talkback, talking * play.talkback);
	}

	void ControlRoom::click(const audio::DeviceBlock& device, const ControlRoomRouting& routing,
		const ControlRoomRouting::Output& output, float* const* to, int channels, const Block& block, const Play& play,
		Playing& playing) noexcept
	{
		// The click glides over the block like any other gain, so switching it, its level or its pan doesn't click.
		const float from = playing.click;
		const float next = play.click;
		const auto [left, right] = panGains(routing.panLaw, play.clickPan);
		const float panFrom0 = playing.clickPan[0];
		const float panFrom1 = playing.clickPan[1];
		playing.click = next;
		playing.clickPan[0] = static_cast<float>(left);
		playing.clickPan[1] = static_cast<float>(right);
		if ((from == 0.0f && next == 0.0f) || block.clickNode < 0)
			return;
		const float* audio = block.graph.audio(block.clickNode)[0];
		for (size_t c = 0; c < output.ports.size(); ++c)
		{
			const int port = output.ports[c];
			if (port < 0 || port >= channels)
				continue;
			// On a stereo output the pan places the mono click; wider ones carry it centered, mono as it is.
			float gain = output.click[c];
			float gainFrom = output.click[c];
			if (output.ports.size() == 2)
			{
				gain = c == 0 ? static_cast<float>(left) : static_cast<float>(right);
				gainFrom = c == 0 ? panFrom0 : panFrom1;
			}
			if (gain == 0.0f && gainFrom == 0.0f)
				continue;
			add(to[port], audio, device.frames, gainFrom * from, gain * next);
		}
	}

	void ControlRoom::measure(
		const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block) noexcept
	{
		m_roomMeter.process(
			routing.roomAudio.data(), static_cast<int>(routing.roomAudio.size()), device.frames, block.sampleRate);
		if (uint32_t resets = m_sourceResets.load(std::memory_order_relaxed); resets != 0)
		{
			if (m_sourceResets.compare_exchange_strong(resets, 0, std::memory_order_relaxed))
			{
				m_sourceWindow.fill(0.0f);
				for (auto& peak : m_sourcePeak)
					peak.store(0.0f, std::memory_order_relaxed);
			}
		}
		for (size_t s = 0; s < ControlRoomRouting::g_sources; ++s)
		{
			const ControlRoomRouting::Source& source = routing.sources[s];
			float peak = 0.0f;
			if (source.node >= 0)
			{
				const float* const* audio = block.graph.audio(source.node);
				const int channels = block.graph.outputChannels(source.node);
				for (int c = 0; c < channels; ++c)
					for (uint32_t i = 0; i < device.frames; ++i)
						peak = std::max(peak, std::abs(audio[c][i]));
			}
			else
			{
				for (const int port : source.ports)
					if (port >= 0)
						for (uint32_t i = 0; i < device.frames; ++i)
							peak = std::max(peak, std::abs(device.inputs[static_cast<size_t>(port)][i]));
			}
			m_sourceWindow[s] = std::max(m_sourceWindow[s], peak);
		}
		m_sourceFrames += device.frames;
		if (const uint64_t window = static_cast<uint64_t>(std::max(1.0, block.sampleRate * 0.1));
			m_sourceFrames >= window)
		{
			m_sourceFrames = 0;
			for (size_t s = 0; s < m_sourceWindow.size(); ++s)
			{
				m_sourcePeak[s].store(m_sourceWindow[s], std::memory_order_relaxed);
				m_sourceWindow[s] = 0.0f;
			}
		}
	}

	void ControlRoom::process(
		const audio::DeviceBlock& device, const ControlRoomRouting& routing, const Block& block) noexcept
	{
		m_levels.update();
		if (m_levels.readBuffer().number <= routing.number)
			m_current = m_levels.readBuffer();
		const Levels& levels = m_current;
		const bool disabled = (levels.autoDisable != AutoDisable::Off && block.recording) ||
			(levels.autoDisable == AutoDisable::Playback && block.playing);
		const float talking = disabled ? 0.0f : levels.talkback;
		const float dim = talking != 0.0f ? levels.talkDim : 1.0f;
		const int outputs = static_cast<int>(routing.taken.size());
		for (float* channel : routing.roomAudio)
			std::fill_n(channel, device.frames, 0.0f);
		SoloMatrix soloTarget;
		soloGains(soloTarget, routing.mainFormat, levels.solo);
		if (m_soloChannels != routing.roomAudio.size() || m_soloFormat != routing.mainFormat)
		{
			m_soloMatrix = soloTarget;
			m_soloChannels = routing.roomAudio.size();
			m_soloFormat = routing.mainFormat;
		}
		mix(device, routing, block, routing.channel, routing.roomAudio.data(),
			static_cast<int>(routing.roomAudio.size()), levels.channel, dim, 0.0f, m_channel, m_soloMatrix.data(),
			soloTarget.data());
		m_soloMatrix = soloTarget;
		click(device, routing, routing.channel, routing.roomAudio.data(), static_cast<int>(routing.roomAudio.size()),
			block, levels.channel, m_channel);
		mix(device, routing, block, routing.phones, device.outputs, outputs, levels.phones, dim, 0.0f, m_phones);
		{
			const float from = m_phones.audition;
			const float next = routing.phonesPreview && block.audition != nullptr ? levels.phones.gain * dim : 0.0f;
			m_phones.audition = next;
			if ((from != 0.0f || next != 0.0f) && block.audition != nullptr && block.auditionChannels > 0)
				for (size_t c = 0; c < routing.phones.ports.size(); ++c)
				{
					const int port = routing.phones.ports[c];
					if (port < 0 || port >= outputs)
						continue;
					for (size_t i = 0; i < static_cast<size_t>(block.auditionChannels); ++i)
						if (const float gain =
								routing.phones.listen[(c * static_cast<size_t>(block.auditionChannels)) + i];
							gain != 0.0f && block.audition[i] != nullptr)
							add(device.outputs[port], block.audition[i], device.frames, from * gain, next * gain);
				}
		}
		click(device, routing, routing.phones, device.outputs, outputs, block, levels.phones, m_phones);
		for (size_t cue = 0; cue < g_maxCueMixes; ++cue)
		{
			mix(device, routing, block, routing.cues[cue], device.outputs, outputs, levels.cues[cue],
				levels.dimCues ? dim : 1.0f, talking, m_cues[cue]);
			click(device, routing, routing.cues[cue], device.outputs, outputs, block, levels.cues[cue], m_cues[cue]);
		}
		// The monitor selected plays the control room channel; another one glides out as it glides in (p. 521). Its
		// downmix preset's levels scale the main mix's center, LFE, surround, side and top channels as they glide too.
		const std::vector<Speaker>& roomSpeakers = speakers(routing.mainFormat);
		const auto category = [](Speaker speaker)
		{
			if (speaker == Speaker::C)
				return 1;
			if (speaker == Speaker::Lfe)
				return 2;
			if (speaker == Speaker::Ls || speaker == Speaker::Rs || speaker == Speaker::Cs)
				return 3;
			if (speaker == Speaker::Sl || speaker == Speaker::Sr)
				return 4;
			if (speaker == Speaker::Tfl || speaker == Speaker::Tfr || speaker == Speaker::Tbl ||
				speaker == Speaker::Tbr || speaker == Speaker::Tsl || speaker == Speaker::Tsr)
				return 5;
			return 0;
		};
		const auto factorOf = [](const DownmixLevels& downmix, int kind)
		{
			switch (kind)
			{
			case 1:
				return downmix.center;
			case 2:
				return downmix.lfe;
			case 3:
				return downmix.surround;
			case 4:
				return downmix.side;
			case 5:
				return downmix.top;
			default:
				return downmix.global;
			}
		};
		for (size_t m = 0; m < routing.monitors.size() && m < m_monitors.size(); ++m)
		{
			const ControlRoomRouting::Monitor& monitor = routing.monitors[m];
			const float from = m_monitors[m];
			const float to = levels.monitors[m];
			m_monitors[m] = to;
			const DownmixLevels downFrom = m_monitorDownmix[m];
			const DownmixLevels downTo = levels.downmix[m];
			m_monitorDownmix[m] = downTo;
			const size_t room = routing.roomAudio.size();
			const uint32_t frames = device.frames;
			// The preset's low-pass on the LFE channel and the phase shift's branches (pp. 834-835) run on every block,
			// so that a monitor that comes back finds them settled. Their states stay with the control room while the
			// filters, the main mix's format and the sample rate stay as they are: a graph built during playback
			// changes none of them, and states that started over would cut those channels to zero, a click.
			MonitorFilters& filters = m_monitorFilters[m];
			if (filters.room != routing.mainFormat || filters.sampleRate != block.sampleRate ||
				filters.lowPass != !monitor.lowPassed.empty() || filters.phaseShift != !monitor.filtered.empty())
			{
				filters = MonitorFilters{};
				filters.room = routing.mainFormat;
				filters.sampleRate = block.sampleRate;
				filters.lowPass = !monitor.lowPassed.empty();
				filters.phaseShift = !monitor.filtered.empty();
			}
			if (!monitor.lowPassed.empty())
			{
				const float* in = routing.roomAudio[monitor.lfe];
				float* out = monitor.lowPassed.data();
				for (uint32_t i = 0; i < frames; ++i)
					out[i] = static_cast<float>(filters.lfe.process(monitor.lfeFilter, in[i]));
				filters.lfe.flush();
			}
			if (!monitor.filtered.empty())
				for (size_t i = 0; i < room; ++i)
				{
					const float* in = routing.roomAudio[i];
					if (i == monitor.lfe && !monitor.lowPassed.empty())
						in = monitor.lowPassed.data(); // the branches follow the low-pass
					float* out = monitor.filtered.data() + (i * frames);
					std::copy_n(in, frames, out);
					const std::vector<dsp::Biquad>& sections = monitor.sectionsOf(i);
					for (size_t s = 0; s < sections.size(); ++s)
					{
						dsp::BiquadState& state = filters.states[(i * ControlRoomRouting::g_turnSections) + s];
						for (uint32_t f = 0; f < frames; ++f)
							out[f] = static_cast<float>(state.process(sections[s], out[f]));
						state.flush();
					}
				}
			if (from == 0.0f && to == 0.0f)
				continue;
			// The encoding's gains where the preset encodes, the plain ones otherwise.
			const std::vector<float>& gains = monitor.encoded.empty() ? monitor.gains : monitor.encoded;
			for (size_t c = 0; c < monitor.ports.size(); ++c)
			{
				const int port = monitor.ports[c];
				if (port < 0 || port >= outputs)
					continue;
				for (size_t i = 0; i < room; ++i)
				{
					const float gain = gains[(c * room) + i];
					if (gain == 0.0f)
						continue;
					const float* audio = routing.roomAudio[i];
					if (!monitor.filtered.empty())
						audio = monitor.filtered.data() + (i * frames);
					else if (i == monitor.lfe && !monitor.lowPassed.empty())
						audio = monitor.lowPassed.data();
					const int kind = i < roomSpeakers.size() ? category(roomSpeakers[i]) : 0;
					const float start = from * factorOf(downFrom, kind) * gain;
					const float end = to * factorOf(downTo, kind) * gain;
					if (start == 0.0f && end == 0.0f)
						continue;
					add(device.outputs[port], audio, device.frames, start, end);
				}
			}
		}
		measure(device, routing, block);
	}

	Json ControlRoom::change(Engine& engine, CommandContext& context, const Json& next)
	{
		if (context.parameters().value("save", true))
			engine.modifySetting(context, g_setting, [&next](const Json&) { return next; });
		m_saved = m_settings.value(g_setting);
		apply(next);
		context.emit("controlRoom.changed", state());
		return state();
	}

	Json ControlRoom::presets() const
	{
		const Json stored = m_settings.value(g_presetsSetting);
		Json presets = Json::array();
		if (!stored.is_object())
			return presets;
		std::vector<std::string> names;
		names.reserve(stored.size());
		for (const auto& item : stored.items())
			names.push_back(item.key());
		std::sort(names.begin(), names.end());
		for (const std::string& name : names)
		{
			if (!stored.at(name).is_object())
				continue;
			Json preset = stored.at(name);
			preset["name"] = name;
			presets.push_back(std::move(preset));
		}
		return presets;
	}

	Json ControlRoom::appliedPreset(const std::string& name)
	{
		const Json stored = m_settings.value(g_presetsSetting);
		if (!stored.is_object() || !stored.contains(name) || !stored.at(name).is_object())
			throw CommandError("there is no control room preset " + name);
		const Json& preset = stored.at(name);
		Json next = m_state;
		for (const ChannelType& type : g_types)
		{
			// A channel of the preset goes over the one that is there, which keeps every member the preset leaves
			// out: what a channel plays, its level and its switches are the Main tab's, not a preset's (p. 521).
			const Json& saved =
				preset.contains(type.list) && preset.at(type.list).is_array() ? preset.at(type.list) : Json::array();
			const Json& present = m_state.at(type.list);
			Json channels = Json::array();
			for (size_t c = 0; c < saved.size(); ++c)
			{
				Json channel = c < present.size() ? present.at(c) : channelDefaults(type);
				if (saved.at(c).is_object())
					channel.update(saved.at(c));
				channels.push_back(std::move(channel));
			}
			next[type.list] = std::move(channels);
		}
		next = complete(next);
		// The monitor that plays stays the one selected, as far as the preset has monitors.
		const auto monitors = next.at("monitors").size();
		next["monitor"] = monitors == 0 ? 1 : std::min(next.at("monitor").get<size_t>(), monitors);
		return next;
	}

	void ControlRoom::registerCommands(Engine& engine)
	{
		const Json result = {{"type", "object"}, {"properties", controlRoomSchema().at("properties")}};
		const auto schema = [](Json properties, Json required)
		{
			properties["save"] = boolean();
			return Json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
				{"required", std::move(required)}};
		};
		Json types = Json::array();
		for (const ChannelType& type : g_types)
			types.push_back(type.type);
		engine.registerCommand(
			{"controlRoom.get", 1,
				"The control room (reference manual pp. 520-532, docs/features/control-room.md): what controlRoom.set, "
				"controlRoom.addChannel and controlRoom.setChannel set, with its channels by type (monitors, phones, "
				"externals, talkbacks), the cue channels' settings by the cue mix's slot (cues), and talk, whether the "
				"talkback is on.",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return state(); });
		Json room = roomSchema();
		room["talk"] = boolean();
		engine.registerCommand(
			{"controlRoom.set", 1,
				"Changes the control room, which belongs to the user (the setting audio.controlRoom), not to the "
				"project: enabled, whether it takes over the monitoring; and the control room channel's on, source "
				"(the main mix, mix, a cue mix, cue1 to cue8, or an external input, external1 to external6), level in "
				"dB, dim, which turns it down by dimLevel, listen (whether it plays the listening channels and turns "
				"the mix down for them, by audio.listenLevel and audio.listenDim), listenMode (afl: the listening "
				"channels are heard after their fader and pan, pfl: before them) and the monitor channel it plays on, "
				"by number. reference, Use Reference Level (reference manual p. 527), sets the level to "
				"referenceLevel and keeps it there, so that a change of referenceLevel moves the level while it is "
				"on; a level of its own switches it off. referenceLevel is the level that the Reference Level field "
				"sets. click, with clickLevel "
				"in dB and clickPan from -1 to 1, plays the metronome's click on the control room channel. talk "
				"switches the talkback on, for this session only: the talkback channel plays on the cue channels that "
				"have it, and the control room channel and the phones are turned down by talkDim, with dimCues the "
				"cue channels too. autoDisableTalkback silences it during recording, or during playback and recording "
				"(playback). soloLeftRight, soloFront, soloSurround and soloLfe solo those speakers of the main mix; "
				"soloCenter puts the soloed speakers on the center channel (or equally on left and right), and "
				"soloSurroundFront folds the surround channels onto the front speakers (reference manual "
				"pp. 524-525); solos whose speakers the main mix does not have are left out. The solos last for this "
				"session only, as talk does. With save false the change is not written to the user settings yet, for "
				"the "
				"steps of a "
				"drag, whose last one saves. Returns the control room and announces it as controlRoom.changed.",
				schema(std::move(room), Json::array()), result, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				if (parameters.value("talk", false) && m_state.at("talkbacks").empty())
					throw CommandError("the control room has no talkback channel");
				if (parameters.contains("monitor") &&
					parameters.at("monitor").get<size_t>() > m_state.at("monitors").size())
					throw CommandError("the control room has no monitor channel " + parameters.at("monitor").dump());
				Json next = m_state;
				Json changes = roomSchema();
				for (const char* field : g_soloFields)
					changes.erase(field);
				take(next, parameters, changes);
				// Use Reference Level (p. 527): a level of its own switches the reference level off, and the
				// switch itself leaves the reference level the one that plays and the setting saves, until it is
				// switched off.
				if (!parameters.contains("reference") && parameters.contains("level"))
					next["reference"] = false;
				if (next.value("reference", false))
					next["level"] = next.at("referenceLevel");
				if (parameters.contains("soloLeftRight"))
					m_solo.leftRight = parameters.at("soloLeftRight").get<bool>();
				if (parameters.contains("soloFront"))
					m_solo.front = parameters.at("soloFront").get<bool>();
				if (parameters.contains("soloSurround"))
					m_solo.surround = parameters.at("soloSurround").get<bool>();
				if (parameters.contains("soloLfe"))
					m_solo.lfe = parameters.at("soloLfe").get<bool>();
				if (parameters.contains("soloCenter"))
					m_solo.center = parameters.at("soloCenter").get<bool>();
				if (parameters.contains("soloSurroundFront"))
					m_solo.surroundFront = parameters.at("soloSurroundFront").get<bool>();
				m_talking = parameters.value("talk", m_talking);
				return change(engine, context, next);
			});
		const Json channel = channelSchema();
		engine.registerCommand(
			{"controlRoom.addChannel", 1,
				"Adds a channel to the control room (reference manual pp. 520-522): a monitor, a set of speakers (up "
				"to 4), the phones (one, stereo), an external input (up to 6) or the talkback (one, mono). ports are "
				"the device ports of its channels, by name; without them it is silent. A port that another of the "
				"control room's channels uses is taken from it, but monitors can share ports, unless the user "
				"setting audio.controlRoomExclusiveMonitorPorts is on. Cue channels are the project's cue mixes "
				"(cue.add). Returns the control room, with the channel last of its type.",
				schema({{"type", {{"type", "string"}, {"enum", types}}}, {"name", channel.at("name")},
						   {"format", channel.at("format")}, {"ports", channel.at("ports")}},
					{"type"}),
				result, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ChannelType type = typeOf(parameters.at("type").get<std::string>());
				Json next = m_state;
				Json& list = next[type.list];
				if (list.size() >= type.most)
					throw CommandError(
						std::string("the control room can't have more channels of the type ") + type.type);
				Json added = channelDefaults(type);
				added["name"] = type.most == 1 ? type.name : type.name + (" " + std::to_string(list.size() + 1));
				added["format"] = type.format != nullptr ? type.format : "stereo";
				list.push_back(std::move(added));
				setChannel(next, type.type, list.size(), parameters);
				return change(engine, context, next);
			});
		Json changes = channel;
		changes.update(cueSchema());
		changes["type"] = {{"type", "string"}, {"enum", types}};
		changes["type"]["enum"].push_back("cue");
		changes["number"] = {{"type", "integer"}, {"minimum", 1}, {"maximum", static_cast<int>(g_maxCueMixes)}};
		engine.registerCommand(
			{"controlRoom.setChannel", 1,
				"Changes a channel of the control room, by its type and its number in it (1 if left out): name, "
				"format, ports (see controlRoom.addChannel), gain, its input gain in dB, and phase, which inverts it "
				"(reference manual pp. 529-530). The phones also have on, source, level (as in controlRoom.set), "
				"listen, whether they play the listening channels, and click with clickLevel and clickPan, which play "
				"the metronome's click on them. type cue changes how the cue mix in the slot number is heard: on, "
				"source (its cue mix by default), level, talkback, whether the talkback plays there, and "
				"talkbackLevel, "
				"as well as click with clickLevel and clickPan. A monitor also has downmix, its selected downmix "
				"preset: its format, the output configuration the main mix is converted to (the monitor's format by "
				"default and while it is not set), which is then converted to the monitor's format as on the busses; "
				"centerLevel, lfeLevel, surroundLevel, sideLevel and topLevel in dB on those channels of the main "
				"mix, and gain over all of them; lfeLowPass, which low-passes the LFE channel of the main mix at "
				"120 Hz on its way into the monitor; ltRt, which encodes the surround channels of a 5.1 main mix "
				"downmixed to stereo as Lt/Rt, a matrix that puts each of them in both outputs, at 0.872 and 0.490 "
				"with opposite signs (reference manual p. 835), and sets surroundLevel to -1.2 dB, the level those "
				"0.872 are, when it is switched on; and ltRtPhaseShift, which turns the surround channels by 90 "
				"degrees from the front ones before they are encoded (reference manual p. 835). downmixPreset "
				"selects another "
				"of the monitor's downmix presets "
				"(controlRoom.addDownmixPreset). A format with another number of channels clears the ports. save is "
				"as in controlRoom.set.",
				schema(std::move(changes), {"type"}), result, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json next = m_state;
				setChannel(
					next, parameters.at("type").get<std::string>(), parameters.value("number", size_t{1}), parameters);
				return change(engine, context, next);
			});
		const Json monitor = {{"number", {{"type", "integer"}, {"minimum", 1}}}};
		engine.registerCommand(
			{"controlRoom.addDownmixPreset", 1,
				"Adds a downmix preset to a monitor channel, after the ones it has, and selects it (reference manual "
				"pp. 527-528, 834-835). It starts at 0 dB in the monitor's own output configuration, so that the main "
				"mix plays on it as it is, without the LFE low-pass, the Lt/Rt encoding and its phase shift. "
				"controlRoom.setChannel changes the selected preset and selects another. "
				"Returns the control room.",
				schema(monitor, Json::array()), result, false},
			[this, &engine](CommandContext& context)
			{
				Json next = m_state;
				Json& monitors = next["monitors"];
				const auto number = context.parameters().value("number", size_t{1});
				if (number < 1 || number > monitors.size())
					throw CommandError("the control room has no monitor channel " + std::to_string(number));
				Json& channel = monitors[number - 1];
				Json& presets = channel["downmixPresets"];
				presets.push_back(downmixDefaults());
				channel["downmixPreset"] = presets.size();
				return change(engine, context, next);
			});
		Json removal = monitor;
		removal["preset"] = {{"type", "integer"}, {"minimum", 1}};
		engine.registerCommand(
			{"controlRoom.removeDownmixPreset", 1,
				"Removes a downmix preset of a monitor channel, which keeps its last one. The presets after it move "
				"up, and the selected one stays selected; if it is the one removed, the next one is, or the last. "
				"Returns the control room.",
				schema(std::move(removal), Json::array()), result, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json next = m_state;
				Json& monitors = next["monitors"];
				const auto number = parameters.value("number", size_t{1});
				if (number < 1 || number > monitors.size())
					throw CommandError("the control room has no monitor channel " + std::to_string(number));
				Json& channel = monitors[number - 1];
				Json& presets = channel["downmixPresets"];
				const auto preset = parameters.value("preset", size_t{1});
				if (preset < 1 || preset > presets.size())
					throw CommandError("a monitor channel has no downmix preset " + std::to_string(preset));
				if (presets.size() == 1)
					throw CommandError("a monitor channel keeps one downmix preset");
				presets.erase(preset - 1);
				const auto selected = channel.value("downmixPreset", size_t{1});
				channel["downmixPreset"] =
					std::clamp(selected > preset ? selected - 1 : selected, size_t{1}, presets.size());
				return change(engine, context, next);
			});
		engine.registerCommand(
			{"controlRoom.removeChannel", 1,
				"Removes a channel from the control room, by its type and its number in it (1 if left out). The later "
				"ones of its type move up, and what played a removed external input plays the main mix.",
				schema({{"type", {{"type", "string"}, {"enum", types}}},
						   {"number", {{"type", "integer"}, {"minimum", 1}}}},
					{"type"}),
				result, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ChannelType type = typeOf(parameters.at("type").get<std::string>());
				const auto number = parameters.value("number", size_t{1});
				Json next = m_state;
				Json& list = next[type.list];
				if (number > list.size())
					throw CommandError(
						std::string("the control room has no ") + type.type + " " + std::to_string(number));
				list.erase(number - 1);
				const std::string kind = type.type;
				if (kind == "monitor")
				{
					const auto selected = next.at("monitor").get<size_t>();
					next["monitor"] =
						std::max(size_t{1}, std::min(selected > number ? selected - 1 : selected, list.size()));
				}
				if (kind == "talkback")
					m_talking = false;
				if (kind == "external")
				{
					const auto moved = [number](Json& play)
					{
						const size_t source = sourceIndex(play.at("source").get<std::string>());
						if (source <= g_maxCueMixes || source < g_maxCueMixes + number)
							return;
						const size_t external = source - g_maxCueMixes;
						play["source"] = external == number ? "mix" : "external" + std::to_string(external - 1);
					};
					moved(next);
					for (Json& phones : next["phones"])
						moved(phones);
					for (Json& cue : next["cues"])
						moved(cue);
				}
				return change(engine, context, next);
			});
		engine.registerCommand(
			{"controlRoom.meters", 1,
				"The control room's meters (reference manual pp. 524, 526-527, meter.get's controlRoom): the signal "
				"meter of the control room channel and each source's signal indicator, null while the control room "
				"is disabled; announces them as the event controlRoom.meters, for the Control Room window's meter "
				"and indicators. The engine runs it itself, at most ten times a second, while the control room is "
				"enabled and an audio device processes blocks; its runs stay out of engine.commandLog.",
				CommandInfo{}.parameters,
				Json::parse(R"({"type": ["object", "null"], "required": ["channel", "sources"], "properties": {
					"channel": {"type": "object", "required": ["peak", "rms", "peakMax", "rmsMax"]},
					"sources": {"type": "array", "items": {"type": "object", "required": ["source", "peak"],
						"properties": {"source": {"type": "string"}, "peak": {"type": ["number", "null"]}}}}}})"),
				false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog();
				const Json readings = meters();
				if (!readings.is_null())
					context.emit("controlRoom.meters", readings);
				return readings;
			});
		engine.registerCommand(
			{"controlRoom.presets", 1,
				"The control room presets of the user's own (controlRoom.savePreset), by name: each with the "
				"monitors, phones, external inputs and talkbacks that it brings back, their names, formats, device "
				"ports, input gains and phases and a monitor's downmix presets, and the state of Exclusive Device "
				"Ports for Monitor Channels it saves (reference manual pp. 40, 521, 528-530).",
				CommandInfo{}.parameters, presetsResult(), true},
			[this](CommandContext&) { return Json{{"presets", presets()}}; });
		engine.registerCommand(
			{"controlRoom.applyPreset", 1,
				"Applies one of the user's own control room presets (controlRoom.presets): its monitors, phones, "
				"external inputs and talkbacks replace the control room's, with their names, formats, device ports, "
				"input gains, phases and downmix presets (reference manual pp. 40, 520-521, 528-530). What the "
				"channels play, their levels and switches stay as they are, and so do the cue mixes. Exclusive Device "
				"Ports for Monitor Channels comes back with it, as p. 521 has it: the user setting "
				"audio.controlRoomExclusiveMonitorPorts. Returns the control room and announces it as "
				"controlRoom.changed.",
				presetParameters(), result, false},
			[this, &engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				Json next = appliedPreset(name);
				Json values = {{g_setting, next}};
				// The state of Exclusive Device Ports for Monitor Channels comes with the preset (p. 521).
				if (const Json& preset = m_settings.value(g_presetsSetting).at(name);
					preset.contains("exclusiveMonitorPorts") && preset.at("exclusiveMonitorPorts").is_boolean())
					values[std::string(settings::g_audioControlRoomExclusiveMonitorPorts.name)] =
						preset.at("exclusiveMonitorPorts");
				engine.setSettings(context, values);
				m_saved = m_settings.value(g_setting);
				apply(std::move(next));
				context.emit("controlRoom.changed", state());
				return state();
			});
		engine.registerCommand(
			{"controlRoom.savePreset", 1,
				"Saves the control room's monitors, phones, external inputs and talkbacks as one of the user's own "
				"presets, in the user setting audio.controlRoomPresets, replacing one of the same name: each "
				"channel's name, format, device ports, input gain and phase, a monitor's downmix presets, and the "
				"state of Exclusive Device Ports for Monitor Channels (reference manual pp. 40, 521, 528-530). What "
				"the channels play is not saved, nor are the cue mixes. Returns the presets.",
				presetParameters(), presetsResult(), false},
			[this, &engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				require(!name.empty(), "name must not be empty");
				Json preset = presetChannels(m_state);
				preset["exclusiveMonitorPorts"] = m_settings.get(settings::g_audioControlRoomExclusiveMonitorPorts);
				// From the presets in the settings file, so that those another GNUbase process saved stay.
				engine.modifySetting(context, g_presetsSetting,
					[&name, &preset](const Json& value)
					{
						Json presets = value.is_object() ? value : Json::object();
						presets[name] = preset;
						return presets;
					});
				return Json{{"presets", presets()}};
			});
		engine.registerCommand(
			{"controlRoom.removePreset", 1,
				"Removes one of the user's own control room presets (controlRoom.savePreset): the user setting "
				"audio.controlRoomPresets keeps the others. Returns the presets.",
				presetParameters(), presetsResult(), false},
			[this, &engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				const Json stored = m_settings.value(g_presetsSetting);
				const bool listed = stored.is_object() && stored.contains(name);
				// One that another GNUbase process removed from the settings file is still in this process's copy
				// until it takes the file's value, which removing it here does.
				engine.modifySetting(context, g_presetsSetting,
					[&name, listed](const Json& value)
					{
						Json presets = value;
						if (presets.is_object() && presets.erase(name) == 1)
							return presets;
						require(listed, "there is no control room preset " + name);
						return value;
					});
				return Json{{"presets", presets()}};
			});
	}

	void ControlRoom::setChannel(Json& next, const std::string& kind, size_t number, const Json& parameters) const
	{
		if (kind == "cue")
		{
			const Json cue = cueSchema();
			const Json channel = channelSchema();
			for (const auto& given : channel.items())
				if (const std::string& key = given.key(); parameters.contains(key) && !cue.contains(key))
					throw CommandError(key == "name" || key == "format" || key == "ports"
							? "a cue channel's " + key + " is its cue mix's (cue.set)"
							: "a cue channel has no " + key);
			take(next["cues"][std::to_string(number)], parameters, cue);
			return;
		}
		const ChannelType type = typeOf(kind);
		if (number > next.at(type.list).size())
			throw CommandError("the control room has no " + kind + " " + std::to_string(number));
		Json& channel = next[type.list][number - 1];
		const Json cue = cueSchema();
		for (const auto& given : cue.items())
			if (parameters.contains(given.key()) && !channel.contains(given.key()))
				throw CommandError("a " + kind + " channel has no " + given.key());
		if (parameters.contains("listen") && !channel.contains("listen"))
			throw CommandError("a " + kind + " channel has no listen");
		if (type.format != nullptr && parameters.value("format", std::string(type.format)) != type.format)
			throw CommandError(std::string("the ").append(kind).append(" channel is ").append(type.format));
		if (parameters.contains("downmix") && kind != "monitor")
			throw CommandError("a " + kind + " channel has no downmix");
		if (parameters.contains("downmixPreset") && kind != "monitor")
			throw CommandError("a " + kind + " channel has no downmix preset");
		Json given = parameters;
		given.erase("downmix");
		given.erase("downmixPreset");
		take(channel, given, channelSchema());
		if (parameters.contains("downmixPreset"))
		{
			const auto selected = parameters.at("downmixPreset").get<size_t>();
			if (selected < 1 || selected > channel.at("downmixPresets").size())
				throw CommandError("a monitor channel has no downmix preset " + std::to_string(selected));
			channel["downmixPreset"] = selected;
		}
		if (parameters.contains("downmix"))
		{
			Json& downmix = selectedDownmixPreset(channel);
			const Json members = downmixSchema().at("properties");
			const Json& preset = parameters.at("downmix");
			for (const auto& item : preset.items())
				if (!members.contains(item.key()))
					throw CommandError("a monitor channel's downmix has no " + item.key());
			const bool encoded = downmix.value("ltRt", false);
			for (const auto& item : preset.items())
				downmix[item.key()] = item.value();
			// Switching the Lt/Rt encoding on sets the surround level, as the reference manual says (p. 835).
			if (preset.value("ltRt", false) && !encoded && !preset.contains("surroundLevel"))
				downmix["surroundLevel"] = downmix::g_ltRtSurroundLevel;
		}
		const auto channels = static_cast<size_t>(channelCount(formatOf(channel)));
		if (!parameters.contains("ports"))
		{
			if (channel.at("ports").size() != channels)
				channel["ports"] = Json::array(); // of another format
			return;
		}
		if (const Json& ports = channel.at("ports"); !ports.empty() && ports.size() != channels)
			throw CommandError("the channel needs a port for each of its " + std::to_string(channels) + " channels");
		// A port is one channel's: it leaves the others, but monitors can share theirs (p. 521), unless Exclusive
		// Device Ports for Monitor Channels is on (pp. 521, 1625).
		const Json ports = channel.at("ports");
		const bool sharing = kind == "monitor" && !m_settings.get(settings::g_audioControlRoomExclusiveMonitorPorts);
		for (const ChannelType& other : g_types)
			for (size_t c = 0; c < next.at(other.list).size() && other.input == type.input; ++c)
				if (other.type != kind || (!sharing && c != number - 1))
					for (Json& port : next[other.list][c]["ports"])
						if (std::find(ports.begin(), ports.end(), port) != ports.end())
							port = "";
	}
}
