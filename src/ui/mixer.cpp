// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mixer.h"

#include "engine/analysis/analysis.h"
#include "engine/document/channelformat.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "platform/log.h"
#include "platform/text.h"
#include "ui/canvas.h"
#include "ui/channelstrip.h"
#include "ui/docking.h"
#include "ui/eqdisplay.h"
#include "ui/insertrack.h"
#include "ui/localization.h"
#include "ui/metercolors.h"
#include "ui/pannerview.h"
#include "ui/stringtable.h"
#include "ui/trackpicture.h"
#include "ui/transport.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <locale>
#include <optional>
#include <sstream>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The channel type filter's types (reference manual p. 454), as mixer.set names them, and their string ids.
		constexpr std::array<std::pair<const char*, const char*>, 8> g_types = {{
			{"input", "mixer.channelType.input"},
			{"audio", "mixer.channelType.audio"},
			{"instrument", "mixer.channelType.instrument"},
			{"midi", "mixer.channelType.midi"},
			{"group", "mixer.channelType.group"},
			{"effect", "mixer.channelType.effect"},
			{"vca", "mixer.channelType.vca"},
			{"output", "mixer.channelType.output"},
		}};

		// The gain reduction that fills its bar, in dB, and the strip's modules in the order of engine::StripModule.
		constexpr float g_fullReduction = 30.0F;
		constexpr std::array<const char*, engine::StripModuleCount> g_modules = {
			"gate", "compressor", "limiter", "tools", "saturation"};
		// What a channel's meter strings (readMeters) end with: the peak level, the clipping and the reductions.
		constexpr size_t g_meterTail = 2 + engine::StripModuleCount;
		constexpr float g_meterEnd = 0.001f;             // -60 dB, where a channel meter's bar ends
		constexpr int64_t g_bridgeWaveMilliseconds = 50; // the Meter Bridge's Wave sample step
		constexpr double g_bridgeWaveSeconds = 2.0;      // how much of the past its Wave shows, in seconds
		constexpr int g_sends = 16;                      // engine::g_maxSends
		constexpr int g_cueSends = 8;                    // engine::g_maxCueMixes
		constexpr int g_directRoutes = 8;                // engine::g_maxDirectRoutes
		constexpr const char* g_addEffect = "add";       // a send destination list's Add Effect Track to Send
		// The channel meters' +3 dB digital scale (reference manual pp. 467-468, 1614): -60 to +3 dB, and the marks
		// beside its bars, each placed at its level's height on the bars.
		const MeterScale& channelScale()
		{
			static const MeterScale scale = meterScale("digital3");
			return scale;
		}

		// A linear level as the fraction of the channel meters' scale, 0 for silence.
		float meterFraction(float level)
		{
			const std::optional<double> db = engine::analysis::decibels(level);
			const float minimum = channelScale().min;
			const float maximum = channelScale().max;
			if (!db || maximum <= minimum)
				return 0.0F;
			return std::clamp((static_cast<float>(*db) - minimum) / (maximum - minimum), 0.0F, 1.0F);
		}

		std::string channelMeterScale()
		{
			return R"(<div class="mixer-meter-scale">)" + meterScaleMarks(channelScale()) + "</div>";
		}

		// The marks beside a fader, each where the fader's cap stands at its level (widgets::volumePosition).
		std::string faderMarks(float maximum)
		{
			std::vector<float> levels = {0.0F, -6.0F, -12.0F, -24.0F, -48.0F};
			if (maximum > 0.0F)
				levels.insert(levels.begin(), maximum);
			std::string rml;
			for (const float level : levels)
				rml += R"(<span style="top: )" +
					widgets::format((1.0F - widgets::volumePosition(level, maximum)) * 100.0F) + R"(%">)" +
					widgets::format(level) + "</span>";
			return rml;
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// The channel meters' Global Meter Settings (reference manual p. 467), in a meter's context menu and the
		// Functions menu (p. 462).
		std::string meterItemsRml(const StringTable& strings)
		{
			const auto item = [&strings](const char* attributes, const char* id)
			{ return std::string(attributes) + encode(strings.text(id)) + "</menuitem>"; };
			return item(R"(<menuitem type="toggle" meter="holdPeaks" checked="">)", "mixer.meterHoldPeaks") +
				item(R"(<menuitem type="toggle" meter="holdForever">)", "mixer.meterHoldForever") +
				R"(<menuseparator/>)" + item(R"(<menuitem meter-position="input">)", "mixer.meterPositionInput") +
				item(R"(<menuitem meter-position="postFader">)", "mixer.meterPositionPostFader") +
				item(R"(<menuitem meter-position="postPanner" checked="">)", "mixer.meterPositionPostPanner") +
				R"(<menuseparator/>)" + item(R"(<menuitem meter="reset">)", "mixer.meterReset");
		}

		// An engine format's label: the format.* strings where the format has letters, its name otherwise.
		std::string formatLabel(const std::string& format, const StringTable& strings)
		{
			static const std::map<std::string, const char*> ids = {{"mono", "format.mono"}, {"stereo", "format.stereo"},
				{"LRC", "format.lrc"}, {"LRS", "format.lrs"}, {"LRC+LFE", "format.lrcLfe"},
				{"LRS+LFE", "format.lrsLfe"}, {"LRCS", "format.lrcs"}, {"LRCS+LFE", "format.lrcsLfe"},
				{"quadro", "format.quadro"}, {"quadro+LFE", "format.quadroLfe"}, {"6.0 cine", "format.cine60"},
				{"6.0 music", "format.music60"}, {"1OA", "format.ambisonics1"}, {"2OA", "format.ambisonics2"},
				{"3OA", "format.ambisonics3"}, {"4OA", "format.ambisonics4"}};
			const auto found = ids.find(format);
			return found != ids.end() ? strings.text(found->second) : format;
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		uint64_t idAttribute(const Rml::Element& element, const char* name)
		{
			const std::string value = attribute(element, name);
			return value.empty() ? 0 : std::stoull(value);
		}

		// The element or its closest parent with the class, up to stop.
		Rml::Element* closest(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->IsClassSet(name))
					return element;
			return nullptr;
		}

		// The channel name's text display, a strip's or the channel settings window's, that the element is or is in, up
		// to stop.
		Rml::Element* nameOf(Rml::Element* element, const Rml::Element* stop)
		{
			Rml::Element* name = closest(element, "mixer-channel-name", stop);
			return name != nullptr ? name : closest(element, "settings-name", stop);
		}

		bool hasTrack(const Json& project, uint64_t track)
		{
			const auto tracks = project.find("tracks");
			return tracks != project.end() &&
				std::any_of(
					tracks->begin(), tracks->end(), [track](const Json& each) { return each.at("id") == track; });
		}

		// The element itself when it has a control attribute, or the button around it that has one (a click on its
		// icon), up to stop. Non-button controls, such as a quick control's value field, keep their own events.
		Rml::Element* controlOf(Rml::Element* element, const Rml::Element* stop)
		{
			if (element == nullptr || element == stop)
				return nullptr;
			if (element->HasAttribute("control"))
				return element;
			for (Rml::Element* parent = element->GetParentNode(); parent != nullptr && parent != stop;
				parent = parent->GetParentNode())
				if (parent->GetTagName() == "button" && parent->HasAttribute("control"))
					return parent;
			return nullptr;
		}

		// The toolbar's Undo or Redo button the click landed on, also when it landed on the button's icon.
		const Rml::Element* historyButton(const Rml::Element& target)
		{
			for (const Rml::Element* element = &target; element != nullptr; element = element->GetParentNode())
			{
				const Rml::String& id = element->GetId();
				if (id == "mixer-undo" || id == "mixer-redo")
					return element;
			}
			return nullptr;
		}

		std::string trackType(const std::string& type)
		{
			return type == "folder" ? "group" : type;
		}

		// The fader's value as the strip shows it, e.g. "-6.0", or "-inf" for silence.
		std::string decibels(double volume, const StringTable& strings)
		{
			if (volume <= widgets::g_silence)
				return strings.text("mixer.silence");
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::fixed << std::setprecision(1) << volume;
			return text.str();
		}

		void setText(Rml::Element& element, const std::string& text)
		{
			if (element.GetInnerRML() != encode(text))
				widgets::showText(element, text);
		}

		void setValue(Rml::Element& display, const std::string& text)
		{
			if (attribute(display, "value") != text)
				display.SetAttribute("value", text);
		}

		// The dB text under a fader: what the fader shows, which is the drag's during a drag. A double click types it.
		void showVolume(const Rml::Element& fader, const StringTable& strings)
		{
			Rml::Element* strip = fader.Closest(".mixer-fader");
			if (Rml::Element* text = strip != nullptr ? strip->QuerySelector(".mixer-volume") : nullptr)
				setValue(*text, decibels(widgets::number(fader, "value", 0.0F), strings));
		}

		void setEnabled(Rml::Element& element, bool enabled)
		{
			if (enabled)
				element.RemoveAttribute("disabled");
			else if (!element.HasAttribute("disabled"))
				element.SetAttribute("disabled", "");
		}

		void setChecked(Rml::Element& element, bool checked)
		{
			if (checked == element.HasAttribute("checked"))
				return;
			if (checked)
				element.SetAttribute("checked", "");
			else
				element.RemoveAttribute("checked");
		}

		// WCAG 2.2's relative luminance of a color as "#rrggbb" (upper or lower case), nothing for other text.
		std::optional<double> relativeLuminance(const std::string& color)
		{
			if (color.size() != 7 || color[0] != '#')
				return std::nullopt;
			const auto digit = [](char c)
			{
				const int lower = std::tolower(static_cast<unsigned char>(c));
				if (lower >= '0' && lower <= '9')
					return lower - '0';
				return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
			};
			const std::array<double, 3> weights = {0.2126, 0.7152, 0.0722};
			double luminance = 0.0;
			for (size_t i = 0; i < weights.size(); ++i)
			{
				const int high = digit(color.at(1 + (2 * i)));
				const int low = digit(color.at(2 + (2 * i)));
				if (high < 0 || low < 0)
					return std::nullopt;
				const double channel = ((high * 16) + low) / 255.0;
				luminance +=
					weights.at(i) * (channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4));
			}
			return luminance;
		}

		// Whether a color is bright: black text over it has more contrast than white text.
		bool bright(const std::string& color)
		{
			return relativeLuminance(color).value_or(0.0) > 0.179; // where black and white text have the same contrast
		}

		// The path of a strip control's value in the channel's JSON, by dots: pre.lowCut.on, or for an EQ band
		// eq.bands.<band>.gain, for a send sends.<send>.level and for a cue send cueSends.<cue mix's slot>.level.
		std::vector<std::string> paramPath(const std::string& param)
		{
			std::vector<std::string> keys;
			std::istringstream text(param);
			for (std::string key; std::getline(text, key, '.');)
				keys.push_back(key);
			return keys;
		}

		// Whether a send of a channel, whose output is the send's destination, has panner controls. The converter
		// stands in for the panner without controls of its own until its panel exists (#188).
		bool hasSendPanner(const Json& project, const Json& channel)
		{
			const engine::Panner panner = pannerOf(project, channel);
			return panner != engine::Panner::None && panner != engine::Panner::Decoder &&
				panner != engine::Panner::Converter;
		}

		// Whose panner a <panner> in a strip shows: a send's or cue send's in its row, else the channel's.
		PannerSource pannerSource(const Rml::Element& view, uint64_t channel)
		{
			const Rml::Element* row = view.GetParentNode();
			return row == nullptr
				? PannerSource{channel}
				: PannerSource{channel, row->GetAttribute<int>("send-pan", 0), row->GetAttribute<int>("cue", 0)};
		}

		// What a gesture in that view changes: the param of stepKey.
		std::string pannerParam(const PannerSource& source)
		{
			if (source.own())
				return "panner";
			return (source.send != 0 ? "sends." : "cueSends.") +
				std::to_string(source.send != 0 ? source.send : source.cue) + ".surround";
		}

		// A strip control's value in the channel's JSON, or null.
		Json paramValue(const Json& channel, const std::string& param)
		{
			const Json* value = &channel;
			for (const std::string& key : paramPath(param))
			{
				if (value->is_array() && !key.empty() && std::isdigit(static_cast<unsigned char>(key[0])) != 0)
				{
					const size_t index = std::stoul(key) - 1; // EQ bands count from 1
					if (index >= value->size())
						return nullptr;
					value = &value->at(index);
				}
				else if (value->is_object() && value->contains(key))
				{
					value = &value->at(key);
				}
				else
				{
					return nullptr;
				}
			}
			return *value;
		}

		// Whether automation can play a strip control's value: of a send its level and switches, of a direct routing
		// slot its switch. The rest of them, such as the destinations, is always the channel's own.
		bool plays(const std::string& param)
		{
			const auto ends = [&param](const char* end) { return gnubase::text::endsWith(param, end); };
			if (param.rfind("sends.", 0) == 0)
				return ends(".level") || ends(".on") || ends(".preFader");
			return param.rfind("directRouting.", 0) != 0 || ends(".active");
		}

		// Shows a value on a strip's control with param.
		void showParam(Rml::Element& control, const std::string& param, const Json& value, const StringTable& strings)
		{
			if (control.GetTagName() == "select")
			{
				if (!value.is_null())
					widgets::fill(control, channelstrip::choices(param, strings),
						value.is_string() ? value.get<std::string>() : std::to_string(value.get<int>()));
			}
			else if (value.is_boolean())
			{
				setChecked(control, value.get<bool>());
			}
			else if (value.is_number())
			{
				const std::string text = widgets::format(value.get<float>());
				if (attribute(control, "value") != text)
					control.SetAttribute("value", text);
			}
		}

		// What a strip control's gesture changes, as EngineBinding::sendStep names it: the mixer's step owner, then
		// e.g. "channel 5 volume". Each mixer has an owner of its own, so the others follow its steps (#716).
		std::string stepKey(const std::string& owner, uint64_t channel, const std::string& param)
		{
			return owner + "channel " + std::to_string(channel) + " " + param;
		}

		// The parameters of channel.set that give a strip control the value.
		Json paramChange(const std::string& param, Json value)
		{
			const std::vector<std::string> keys = paramPath(param);
			if (keys.size() == 4 && keys[0] == "directRouting" && keys[1] == "routes")
			{
				Json route = Json::object();
				route["slot"] = std::stoi(keys[2]);
				route[keys[3]] = std::move(value);
				return Json{{"directRouting", {{"routes", Json::array({std::move(route)})}}}};
			}
			for (size_t i = keys.size(); i-- > 0;)
			{
				const std::string list = i > 0 ? keys[i - 1] : std::string();
				if (list == "bands" || list == "sends" || list == "cueSends")
				{
					// eq.bands.<band>, sends.<send> and cueSends.<slot>: one band's or send's object in the array
					const char* number = "band";
					if (list != "bands")
						number = list == "sends" ? "send" : "cue";
					value[number] = std::stoi(keys[i]);
					value = Json::array({std::move(value)});
					continue;
				}
				value = Json({{keys[i], std::move(value)}});
			}
			return value;
		}

		// The parameters of channel.set that give a send or a direct routing slot the destination of a routing list's
		// choice (routeChoice).
		Json destinationChange(const std::string& param, const std::string& choice)
		{
			const Json route = routeFields(choice);
			Json change = paramChange(param, route.at("destination"));
			Json& item =
				change.contains("sends") ? change.at("sends").at(0) : change.at("directRouting").at("routes").at(0);
			item["sideChainInput"] = route.at("sideChainInput");
			return change;
		}

		// Whether a strip's bus, or null, has insert slots: a top-level bus (#2913, reference manual p. 545).
		bool hasInserts(const Json* bus)
		{
			return bus != nullptr && bus->contains("slots");
		}

		// The pre section, the equalizer and the strip's dynamics (reference manual pp. 473-489), and the sends
		// (pp. 552-557). Every strip has the sections, so that the docking system learns them from the first one; only
		// audio channels and busses have processing controls, and only audio channels have sends. The mixers hide them
		// by default, the channel settings window shows them. With cueSends the Cue Sends section (p. 492) is among
		// them, hidden by default: the lower zone's mixer has none. The markup has the sections empty; their controls,
		// some 1000 elements a strip, go into contents, by section, for Mixer::fillSections (#3177).
		std::string sectionsRml(const StringTable& strings, bool audio, bool shown, bool hasSends, bool cueSends,
			const std::string& insertsLabel, const std::string& insertsControls,
			std::map<std::string, std::string>& contents)
		{
			const auto t = [&strings](const char* id) { return encode(strings.text(id)); };
			const auto number = [](double value) { return widgets::format(static_cast<float>(value)); };
			// The unit is the knob's, as its tooltip shows the value.
			const auto knob = [&number, &t](const std::string& param, const char* title, channelstrip::Range range,
								  const char* unit, int decimals = 1)
			{
				return R"(<knob param=")" + param + R"(" title=")" + t(title) + R"(" unit=")" + unit +
					R"(" decimals=")" + std::to_string(decimals) + R"(" min=")" + number(range.minimum) + R"(" max=")" +
					number(range.maximum) + R"(" default=")" + number(range.fallback) + R"(" step=")" +
					number((range.maximum - range.minimum) / 200.0) + R"("/>)";
			};
			// A send level, on the volume faders' scale; updateStrip sets the maximum and the default.
			const auto level = [&t](const std::string& param, const char* title)
			{
				return R"(<knob param=")" + param + R"(" title=")" + t(title) +
					R"(" scale="volume" unit="dB" decimals="1" min="-144" max="6" default="0" step="0.5"/>)";
			};
			const auto toggle = [&t](const std::string& param, const char* title, const char* label)
			{
				return R"(<button type="toggle" class="toggle" param=")" + param + R"(" title=")" + t(title) + R"(">)" +
					t(label) + "</button>";
			};
			// As wide as its text, for the strip's modules.
			const auto textToggle = [&t](const std::string& param, const char* title, const char* label)
			{
				return R"(<button type="toggle" class="toggle text" param=")" + param + R"(" title=")" + t(title) +
					R"(">)" + t(label) + "</button>";
			};
			const auto numberedToggle = [&t](const std::string& param, const char* title, const std::string& label)
			{
				return R"(<button type="toggle" class="toggle" param=")" + param + R"(" title=")" + t(title) + R"(">)" +
					encode(label) + "</button>";
			};
			const auto frequency = [&number, &t](const std::string& param, const char* title, channelstrip::Range range)
			{
				return R"(<valuefield param=")" + param + R"(" title=")" + t(title) + R"(" min=")" +
					number(range.minimum) + R"(" max=")" + number(range.maximum) + R"(" default=")" +
					number(range.fallback) + R"(" step="10" decimals="0" unit=")" + t("mixer.unitHz") + R"("/>)";
			};
			const auto row = [](const std::string& controls)
			{ return R"(<div class="mixer-row">)" + controls + "</div>"; };
			const auto choice = [&t](const std::string& param, const char* title)
			{ return R"(<select param=")" + param + R"(" title=")" + t(title) + R"("/>)"; };
			const auto section = [audio, shown, &contents](
									 const char* id, const std::string& label, const std::string& controls)
			{
				if (audio && !controls.empty())
					contents[id] = controls;
				return std::string(R"(<div class="mixer-section mixer-)") + id +
					// Only a section with controls gets the state class its minimum height hangs on.
					(audio && !controls.empty() ? " filled" : "") + R"(" section=")" + id + R"(" label=")" +
					encode(label) + (shown ? R"("/>)" : R"(" default="hidden"/>)");
			};
			// Surround and Ambisonics parameter names come from the engine and stay as supplied; their controls are
			// user data in the pseudo audit.
			const auto engineKnob = [&number](const std::string& param, const std::string& title,
										channelstrip::Range range, const char* unit)
			{
				return R"(<knob data-i18n-user="" param=")" + param + R"(" title=")" + encode(title) + R"(" unit=")" +
					encode(unit) + R"(" decimals="1" min=")" + number(range.minimum) + R"(" max=")" +
					number(range.maximum) + R"(" default=")" + number(range.fallback) + R"(" step=")" +
					number((range.maximum - range.minimum) / 200.0) + R"("/>)";
			};

			// The channel settings window has the room for the axes' labels.
			std::string eq = toggle("eq.bypass", "mixer.equalizersBypass", "mixer.bypass") +
				(shown ? R"(<eqdisplay labels=""/>)" : "<eqdisplay/>");
			for (int band = 1; band <= 4; ++band)
			{
				const std::string path = "eq.bands." + std::to_string(band) + ".";
				eq += row(numberedToggle(path + "on", "mixer.eqBandOn", std::to_string(band)) +
					knob(path + "gain", "mixer.gain", channelstrip::g_eqGain, "dB") +
					frequency(path + "frequency", "mixer.frequency", channelstrip::eqFrequency(band)) +
					knob(path + "q", "mixer.qFactor", channelstrip::eqQ(band), "", 2) +
					(band == 1 || band == 4 ? choice(path + "type", "mixer.eqType") : std::string()));
			}
			std::string sends = row(R"(<button control="sendPanning" title=")" + t("mixer.sendPanning") + R"(">)" +
				t("mixer.panning") + R"(</button><button control="linkSendPanners" title=")" + t("mixer.linkPanners") +
				R"(">)" + t("mixer.link") + "</button>");
			for (int send = 1; send <= g_sends; ++send)
			{
				const std::string path = "sends." + std::to_string(send) + ".";
				std::string controls = numberedToggle(path + "on", "mixer.sendOn", std::to_string(send));
				controls +=
					R"(<select param=")" + path + R"(destination" title=")" + t("mixer.sendDestination") + R"("/>)";
				controls += toggle(path + "preFader", "mixer.preFader", "mixer.preShort");
				controls += level(path + "level", "mixer.sendLevel");
				sends.append(R"(<div class="mixer-row" send=")")
					.append(std::to_string(send))
					.append(R"(" contextmenu="mixer-send-slot-menu">)")
					.append(controls)
					.append("</div>");
				sends += R"(<div class="mixer-row hidden" send-pan=")" + std::to_string(send) + R"(">)";
				sends += toggle(path + "linkPan", "mixer.linkSendPanner", "mixer.link");
				sends += choice(path + "panner", "mixer.sendPanner");
				sends += knob(path + "pan", "mixer.sendPan", {-1.0, 1.0, 0.0}, "pan");
				sends += knob(path + "panLeft", "mixer.sendLeftPan", {-1.0, 1.0, -1.0}, "pan");
				sends += knob(path + "panRight", "mixer.sendRightPan", {-1.0, 1.0, 1.0}, "pan") + "</div>";
			}
			// The surround panner's settings (pp. 816-817, 819-820, 857), in rows of three. Its position from the rear
			// to the front is beside the pan.
			std::string surroundPan;
			std::string surroundRow;
			for (const engine::processors::ParameterInfo& info : engine::stripParameters())
				if (engine::isSurroundPan(info.id) && !engine::isSurroundDecoder(info.id) &&
					info.id != engine::StripParameter::SurroundFront)
				{
					const char* key = engine::findSurroundField(info.id)->key;
					surroundRow += engineKnob(std::string("surround.") + key, info.name,
						{info.minimum, info.maximum, info.defaultValue}, info.unit.c_str());
					if (!surroundRow.empty() && info.id % 3 == 2)
						surroundPan += row(std::exchange(surroundRow, {}));
				}
			if (!surroundRow.empty())
				surroundPan += row(std::exchange(surroundRow, {}));
			// The Ambisonics decoder's settings (pp. 858-861), shown on channels that decode an Ambisonics source to a
			// speaker destination.
			std::string decoderPan;
			std::string decoderRow;
			for (const engine::processors::ParameterInfo& info : engine::stripParameters())
				if (engine::isSurroundDecoder(info.id))
				{
					const engine::SurroundField& field = *engine::findSurroundField(info.id);
					const std::string param = std::string("surround.") + field.key;
					if (field.flag)
					{
						const std::string key = field.key;
						const char* label = "mixer.decoderHead";
						if (key == "decoderFlipLeftRight")
							label = "mixer.decoderLeftRight";
						else if (key == "decoderFlipFrontBack")
							label = "mixer.decoderFrontBack";
						else if (key == "decoderFlipTopBottom")
							label = "mixer.decoderTopBottom";
						else if (key == "decoderFrontFocus")
							label = "mixer.decoderFocus";
						else if (key == "decoderFollowHead")
							label = "mixer.decoderFollowHead";
						else if (key == "decoderHeadTracking")
							label = "mixer.decoderHeadTracking";
						else if (key == "decoderHeadphones")
							label = "mixer.decoderHeadphones";
						decoderRow += R"(<button type="toggle" class="toggle" data-i18n-user="" param=")" + param +
							R"(" title=")" + encode(info.name) + R"(">)" + t(label) + "</button>";
					}
					else
					{
						decoderRow += engineKnob(
							param, info.name, {info.minimum, info.maximum, info.defaultValue}, info.unit.c_str());
					}
					if (!decoderRow.empty() && (info.id - engine::StripParameter::DecoderFlipLeftRight) % 3 == 2)
						decoderPan += row(std::exchange(decoderRow, {}));
				}
			if (!decoderRow.empty())
				decoderPan += row(std::exchange(decoderRow, {}));
			const auto reduction = [&t](const char* module)
			{
				return std::string(R"(<div class="mixer-reduction" title=")") + t("mixer.gainReduction") +
					R"(" module=")" + std::string(module) + R"("><div class="mixer-reduction-bar"/></div>)";
			};
			const auto modules = [&](const char* slot)
			{
				return channelstrip::moduleControls(
					slot, hasSends,
					[&](const std::string& param, const char* title, channelstrip::Range range, const std::string& unit)
					{
						if (unit == "Hz")
							return frequency(param, title, range);
						const int decimals = unit == "dB" || (unit == "ms" && range.minimum < 1.0) ? 1 : 0;
						return knob(param, title, range, unit.c_str(), unit.empty() ? 2 : decimals);
					},
					textToggle, choice);
			};
			std::string rml = section("pre", strings.text("mixer.section.pre"),
				knob("pre.gain", "mixer.preGain", channelstrip::g_preGain, "dB") +
					toggle("pre.phase", "mixer.phase", "mixer.phaseSymbol") +
					row(toggle("pre.lowCut.on", "mixer.lowCutOn", "mixer.lowCutShort") +
						choice("pre.lowCut.slope", "mixer.lowCutSlope") +
						frequency("pre.lowCut.frequency", "mixer.lowCutFrequency", channelstrip::g_lowCutFrequency)) +
					row(toggle("pre.highCut.on", "mixer.highCutOn", "mixer.highCutShort") +
						choice("pre.highCut.slope", "mixer.highCutSlope") +
						frequency(
							"pre.highCut.frequency", "mixer.highCutFrequency", channelstrip::g_highCutFrequency)));
			if (!insertsControls.empty())
				rml += section("inserts", insertsLabel, insertsControls);
			rml += section("eq", strings.text("mixer.section.eq"), eq) +
				section("strip", strings.text("mixer.section.strip"),
					R"(<div class="mixer-strip-header">)" + t("mixer.section.strip") + "</div>" +
						row(textToggle("strip.gate.on", "mixer.noiseGate", "mixer.noiseGateShort") +
							knob("strip.gate.threshold", "mixer.threshold", channelstrip::g_gateThreshold, "dB") +
							knob("strip.gate.range", "mixer.range", channelstrip::g_gateRange, "dB") + modules("gate") +
							reduction("gate")) +
						row(textToggle("strip.compressor.on", "mixer.compressor", "mixer.compressorShort") +
							choice("strip.compressor.type", "channelStrip.compressorType")) +
						row(channelstrip::shownWith(knob("strip.compressor.threshold", "mixer.threshold",
														channelstrip::g_compressorThreshold, "dB"),
								"compressor.standard") +
							channelstrip::shownWith(
								knob("strip.compressor.ratio", "mixer.ratio", channelstrip::g_compressorRatio, "ratio"),
								"compressor.standard") +
							channelstrip::shownWith(knob("strip.compressor.makeup", "mixer.makeupGain",
														channelstrip::g_compressorMakeup, "dB"),
								"compressor.standard") +
							modules("compressor") + reduction("compressor")) +
						row(textToggle("strip.tools.on", "channelStrip.tools", "channelStrip.toolsShort") +
							choice("strip.tools.type", "channelStrip.toolsType")) +
						row(modules("tools") + reduction("tools")) +
						row(textToggle(
								"strip.saturation.on", "channelStrip.saturation", "channelStrip.saturationShort") +
							choice("strip.saturation.type", "channelStrip.saturationType")) +
						row(modules("saturation") + reduction("saturation")) +
						row(textToggle("strip.limiter.on", "mixer.limiter", "mixer.limiterShort") +
							choice("strip.limiter.type", "channelStrip.limiterType")) +
						row(channelstrip::shownWith(knob("strip.limiter.threshold", "mixer.threshold",
														channelstrip::g_limiterThreshold, "dB"),
								"limiter.brickwall") +
							modules("limiter") + reduction("limiter"))) +
				section("surround", strings.text("mixer.section.surround"), hasSends ? surroundPan : std::string()) +
				section("decoder", strings.text("mixer.section.decoder"), hasSends ? decoderPan : std::string()) +
				section("sends", strings.text("mixer.section.sends"), hasSends ? sends : "");
			if (cueSends)
			{
				// A row for each slot; updateStrip shows those that have a cue mix, with its name.
				rml +=
					R"(<div class="mixer-section mixer-cue-sends" section="cueSends" data-i18n-help="help.mixer.cueSends" label=")" +
					encode(strings.text("mixer.section.cueSends")) + R"(" default="hidden"/>)";
				// Cue Sends Bypass (p. 512) at the top of the section, like the equalizer's: a strip whose cue sends
				// are bypassed shows why they don't play.
				std::string cues;
				if (hasSends)
					cues = row(toggle("cueSendsBypass", "mixer.cueSendsBypass", "mixer.bypass"));
				for (int cue = 1; hasSends && cue <= g_cueSends; ++cue)
				{
					const std::string slot = std::to_string(cue);
					const std::string path = "cueSends." + slot + ".";
					cues += R"(<div class="mixer-row hidden" cue=")";
					cues += slot;
					cues += R"(">)";
					cues += numberedToggle(path + "on", "mixer.cueSendOn", slot);
					cues += R"(<span class="mixer-cue-name" data-i18n-user=""/><div class="mixer-cue-controls">)";
					cues += toggle(path + "preFader", "mixer.preFader", "mixer.preShort");
					cues += level(path + "level", "mixer.cueSendLevel");
					cues += knob(path + "pan", "mixer.cueSendPan", {-1.0, 1.0, 0.0}, "pan") + "</div></div>";
				}
				if (!cues.empty())
					contents["cueSends"] = std::move(cues);
			}
			std::string directControls;
			for (int slot = 1; slot <= g_directRoutes; ++slot)
			{
				const std::string path = "directRouting.routes." + std::to_string(slot) + ".";
				const std::string label = std::to_string(slot);
				directControls +=
					R"(<div class="mixer-row" slot=")" + label + R"(" contextmenu="mixer-direct-routing-menu">)";
				directControls += R"(<button type="toggle" class="toggle" param=")" + path + R"(active" title=")" +
					encode(strings.text("mixer.directRoutingSlot", {{"slot", label}})) + R"(">)" + encode(label) +
					"</button>";
				directControls += R"(<select param=")" + path + R"(destination" title=")" +
					encode(strings.text("mixer.directRoutingDestination", {{"slot", label}})) + R"("/></div>)";
			}
			rml +=
				R"(<div class="mixer-section mixer-direct-routing" section="directRouting" data-i18n-help="help.mixer.directRouting" )"
				R"(label=")" +
				encode(strings.text("mixer.section.directRouting")) +
				R"(" default="hidden" contextmenu="mixer-direct-routing-menu"/>)";
			if (hasSends)
				contents["directRouting"] = std::move(directControls);
			return rml;
		}

		// The Quick Controls section (reference manual p. 495): a header whose menu chooses whether destination and
		// value show separately or combined, then a row per slot with the list of the track's parameters to assign
		// and, once a parameter is assigned, its value. The strip is narrow, so in the separate view the value goes
		// below its list. The slots of a track's strip are filled by Mixer::showQuickControls.
		std::string quickControlsRml(const StringTable& strings)
		{
			const std::string title = encode(strings.text("quickControls.title"));
			const std::string assignment = encode(strings.text("quickControls.parameterAssignment"));
			std::string rml = R"(<div class="mixer-section mixer-quick-controls" section="quickControls" label=")" +
				title +
				R"(" data-i18n-help="help.mixer.quickControls" default="hidden"><div class="mixer-quick-controls-header" contextmenu="mixer-quickcontrols-menu">)" +
				title + "</div>";
			for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
			{
				const std::string number = std::to_string(slot);
				rml += R"(<div class="mixer-quick-control" slot=")";
				rml += number;
				rml += R"("><select control="quickControl-)";
				rml += number;
				rml += R"(" title=")" + assignment + R"("/><div class="quick-control-value" data-i18n-user="" slot=")";
				rml += number;
				rml += R"("/></div>)";
			}
			return rml + "</div>";
		}

		// The array of a JSON object with that key, without copying it as value() would; an empty one if it has none.
		const Json& listOf(const Json& object, const char* key)
		{
			static const Json none = Json::array();
			const auto found = object.find(key);
			return found != object.end() && found->is_array() ? *found : none;
		}

		// Where a channel plays: its output, its direct routing destinations and its sends' destinations, 0 for none.
		// It is asked for every channel for each strip's lists, so it copies no JSON (#1880).
		std::vector<uint64_t> routing(const Json& channel)
		{
			std::vector<uint64_t> to;
			const auto add = [&to](const Json& from, const char* key)
			{
				const auto id = from.find(key);
				to.push_back(id != from.end() && id->is_number_integer() ? id->get<uint64_t>() : 0);
			};
			add(channel, "output");
			const auto direct = channel.find("directRouting");
			if (direct != channel.end() && direct->is_object())
				for (const Json& route : listOf(*direct, "routes"))
					add(route, "destination");
			for (const Json& send : listOf(channel, "sends"))
				add(send, "destination");
			return to;
		}

		// Where a channel's sends can go: no destination, or the group and effect channels other than its own whose
		// audio doesn't come back to it; and with add, Add Effect Track to Send (reference manual p. 554).
		void childChoices(widgets::Options& choices, const Json& project, uint64_t parent, const std::string& name,
			uint64_t own, bool input = false)
		{
			for (const Json& bus : project.at("busses"))
				if (bus.at("parent") == parent)
				{
					const uint64_t id = bus.at("id").get<uint64_t>();
					if (!(input ? routesTo(project, own, id) : routesTo(project, id, own)))
						choices.emplace_back(std::to_string(id), name + " / " + bus.at("name").get<std::string>());
				}
		}

		// A speaker of a bus (its JSON's speakers) as the input lists name it.
		std::string speakerLabel(const std::string& speaker, const StringTable* strings)
		{
			static const std::map<std::string, std::pair<const char*, const char*>> names = {
				{"L", {"speaker.left", "Left"}}, {"R", {"speaker.right", "Right"}}, {"C", {"speaker.center", "Center"}},
				{"Ls", {"speaker.leftSurround", "Left Surround"}}, {"Rs", {"speaker.rightSurround", "Right Surround"}},
				{"Cs", {"speaker.centerSurround", "Center Surround"}}, {"Sl", {"speaker.sideLeft", "Side Left"}},
				{"Sr", {"speaker.sideRight", "Side Right"}}};
			const auto found = names.find(speaker);
			if (found == names.end())
				return speaker;
			return strings != nullptr ? strings->text(found->second.first) : std::string(found->second.second);
		}

		// The side-chain inputs a plugin's routes can go to: the names of those it has if it is loaded and has several
		// (project.get's sideChainInputs), else one without a name, and in any case those a route goes to already.
		std::vector<std::string> sideChainInputNames(const Json& project, uint64_t plugin, uint32_t last)
		{
			std::vector<std::string> names(1);
			for (const Json& each : listOf(project, "sideChainInputs"))
				if (each.at("slot") == plugin)
					names = each.at("inputs").get<std::vector<std::string>>();
			names.resize(std::max<size_t>(names.size(), size_t{last} + 1));
			for (size_t input = 0; names.size() > 1 && input < names.size(); ++input)
				if (names[input].empty())
					names[input] = std::to_string(input + 1);
			return names;
		}

		void addSideChainChoicesImpl(
			widgets::Options& choices, const Json& project, uint64_t channel, const StringTable* strings)
		{
			const auto channels = project.find("channels");
			const auto slots = project.find("slots");
			if (channels == project.end() || slots == project.end())
				return;
			std::map<uint64_t, uint32_t> routed; // what an audio channel plays or sends into, and its last input used
			for (const Json& each : *channels)
				if (each.at("format") != engine::formatName(engine::ChannelFormat::None))
				{
					for (const uint64_t id : routing(each))
						routed.emplace(id, 0);
					const auto add = [&routed](const Json& route)
					{
						if (const auto input = route.find("sideChainInput"); input != route.end())
						{
							uint32_t& last = routed[route.at("destination").get<uint64_t>()];
							last = std::max(last, input->get<uint32_t>());
						}
					};
					if (const auto direct = each.find("directRouting"); direct != each.end() && direct->is_object())
						for (const Json& route : listOf(*direct, "routes"))
							add(route);
					for (const Json& send : listOf(each, "sends"))
						add(send);
				}
			// Few plugins have side-chaining on, so only those look up their track.
			const auto offer = [&](const Json& plugin, const std::string& sources, const std::string& enabled,
								   uint64_t host, const std::string& name)
			{
				const uint64_t id = plugin.at("id").get<uint64_t>();
				const auto used = routed.find(id);
				if ((!plugin.contains(sources) && !plugin.value(enabled, false) && used == routed.end()) ||
					routesTo(project, host, channel))
					return;
				const std::vector<std::string> inputs =
					sideChainInputNames(project, id, used != routed.end() ? used->second : 0);
				for (const Json& track : project.at("tracks"))
					if (track.at("channel") == host)
						for (size_t input = 0; input < inputs.size(); ++input)
						{
							const std::string label = track.at("name").get<std::string>() + name;
							const std::string& to = inputs[input];
							std::string text;
							if (strings == nullptr)
								text = label + " Side-Chain" + (to.empty() ? std::string() : ": " + to);
							else if (to.empty())
								text = strings->text("mixer.sideChain", {{"name", label}});
							else
								text = strings->text("mixer.sideChainInput", {{"name", label}, {"input", to}});
							choices.emplace_back(
								routeChoice({{"destination", id}, {"sideChainInput", input}}), std::move(text));
						}
			};
			for (const Json& each : *channels)
				if (engine::isPluginId(each.value("instrument", std::string())))
					offer(each, "instrumentSideChain", "instrumentSideChainEnabled", each.at("id").get<uint64_t>(), {});
			for (const Json& slot : *slots)
				offer(slot, "sideChain", "sideChainEnabled", slot.at("channel").get<uint64_t>(),
					" / " + slot.at("name").get<std::string>());
		}

		widgets::Options outputChoicesImpl(
			const Json& project, const std::string& type, uint64_t channel, const StringTable* strings)
		{
			widgets::Options options;
			const auto text = [strings](const char* id, const char* english)
			{ return strings != nullptr ? strings->text(id) : std::string(english); };
			if (type == "midi")
			{
				options.emplace_back("0", text("mixer.notConnected", "Not Connected"));
				for (const Json& track : project.at("tracks"))
					if (takesNotes(project, track))
						options.emplace_back(std::to_string(track.at("channel").get<uint64_t>()), track.at("name"));
				return options;
			}
			options.emplace_back("0", text("mixer.noBus", "No Bus"));
			for (const Json& bus : project.at("busses"))
				if (bus.at("direction") == "output" && bus.at("parent") == 0)
				{
					const uint64_t id = bus.at("id").get<uint64_t>();
					if (!routesTo(project, id, channel))
						options.emplace_back(std::to_string(id), bus.at("name"));
					childChoices(options, project, id, bus.at("name").get<std::string>(), channel);
				}
			for (const Json& track : project.at("tracks"))
				if ((track.at("type") == "group" || track.at("type") == "effect" || track.at("type") == "folder") &&
					track.at("channel") != 0)
				{
					const uint64_t id = track.at("channel").get<uint64_t>();
					if (id != channel && !routesTo(project, id, channel))
						options.emplace_back(std::to_string(id), track.at("name"));
					childChoices(options, project, id, track.at("name").get<std::string>(), channel);
				}
			addSideChainChoicesImpl(options, project, channel, strings);
			return options;
		}

		widgets::Options inputChoicesImpl(const Json& project, uint64_t channel, const StringTable* strings)
		{
			const auto text = [strings](const char* id, const char* english)
			{ return strings != nullptr ? strings->text(id) : std::string(english); };
			widgets::Options options{{"0", text("mixer.noBus", "No Bus")}};
			const Json& channels = project.at("channels");
			const bool mono = std::any_of(channels.begin(), channels.end(),
				[channel](const Json& each) { return each.at("id") == channel && each.at("format") == "mono"; });
			for (const Json& bus : project.at("busses"))
				if (bus.at("direction") == "input" && bus.at("parent") == 0)
				{
					const std::string id = std::to_string(bus.at("id").get<uint64_t>());
					options.emplace_back(id, bus.at("name"));
					const Json& speakers = bus.at("speakers");
					for (size_t c = 0; mono && speakers.size() > 1 && c < speakers.size(); ++c)
						options.emplace_back(id + ":" + std::to_string(c),
							bus.at("name").get<std::string>() + " - " +
								speakerLabel(speakers[c].get<std::string>(), strings));
					childChoices(options, project, bus.at("id").get<uint64_t>(), bus.at("name").get<std::string>(),
						channel, true);
				}
			for (const Json& bus : project.at("busses"))
				if (bus.at("direction") == "output" && bus.at("parent") == 0)
				{
					const uint64_t id = bus.at("id").get<uint64_t>();
					if (!routesTo(project, channel, id))
						options.emplace_back(std::to_string(id), bus.at("name"));
					childChoices(options, project, id, bus.at("name").get<std::string>(), channel, true);
				}
			for (const Json& track : project.at("tracks"))
				if ((track.at("type") == "group" || track.at("type") == "effect" || track.at("type") == "folder") &&
					track.at("channel") != 0)
				{
					const uint64_t id = track.at("channel").get<uint64_t>();
					if (!routesTo(project, channel, id))
						options.emplace_back(std::to_string(id), track.at("name"));
					childChoices(options, project, id, track.at("name").get<std::string>(), channel, true);
				}
			return options;
		}

		widgets::Options sendDestinations(const Json& project, const std::vector<MixerChannel>& channels, uint64_t own,
			bool add, const StringTable& strings)
		{
			widgets::Options options{{"0", strings.text("mixer.noDestination")}};
			for (const MixerChannel& channel : channels)
				if (channel.channel != nullptr && (channel.type == "group" || channel.type == "effect"))
				{
					if (channel.id != own && !routesTo(project, channel.id, own))
						options.emplace_back(std::to_string(channel.id), channel.name);
					childChoices(options, project, channel.id, channel.name, own);
				}
			addSideChainChoices(options, project, own, strings);
			if (add)
				options.emplace_back(g_addEffect, strings.text("mixer.addEffectTrackToSend"));
			return options;
		}

		// The link group a channel is in and its number, from 1 in the order of the groups; 0 for none.
		std::pair<const Json*, size_t> linkGroup(const Json& project, uint64_t channel, const char* key)
		{
			if (!project.contains("linkGroups"))
				return {nullptr, 0};
			size_t number = 0;
			for (const Json& group : project.at("linkGroups"))
			{
				++number;
				const Json& value = group.at(key);
				if (value.is_array() ? std::find(value.begin(), value.end(), Json(channel)) != value.end()
									 : value == channel)
					return {&group, number};
			}
			return {nullptr, 0};
		}

		struct StateButton
		{
			const char* state;
			const char* titleId;
			const char* labelId;
		};

		// The toolbar's Deactivate All buttons (reference manual p. 447), by the state they turn off.
		constexpr std::array<StateButton, 3> g_states = {{
			{"mute", "toolbar.deactivateMute", "toolbar.muteShort"},
			{"solo", "toolbar.deactivateSolo", "toolbar.soloShort"},
			{"listen", "toolbar.deactivateListen", "toolbar.listenShort"},
		}};

		struct AutomationSwitch
		{
			const char* what;
			const char* command;
			const char* labelId;
		};

		// And its Read and Write for All Tracks buttons (pp. 447, 871): what they switch, their command and label.
		constexpr std::array<AutomationSwitch, 2> g_automationSwitches = {{
			{"read", "automation.readAll", "toolbar.readShort"},
			{"write", "automation.writeAll", "toolbar.writeShort"},
		}};

		bool held(const Rml::Event& event, const char* key)
		{
			return event.GetParameter<int>(key, 0) != 0;
		}

		constexpr std::array<Rml::EventId, 6> g_rootEvents = {Rml::EventId::Click, Rml::EventId::Dblclick,
			Rml::EventId::Change, Rml::EventId::Mousedown, Rml::EventId::Mousemove, Rml::EventId::Dragend};
	}

	Json soloClick(const Json& channel, bool exclusive, bool defeat)
	{
		if (defeat)
			return {{"soloDefeat", !channel.value("soloDefeat", false)}};
		const bool solo = !channel.value("solo", false);
		return {{"solo", solo}, {"exclusive", exclusive && solo}};
	}

	bool anyChannelHas(const Json& project, const std::string& state)
	{
		const Json& channels = listOf(project, "channels");
		// A folder without a group channel has a mute and solo of its own (#2745).
		const Json& tracks = listOf(project, "tracks");
		return std::any_of(channels.begin(), channels.end(),
				   [&state](const Json& channel)
				   {
					   return channel.value(state, false) || (state == "solo" && channel.value("soloDefeat", false));
				   }) ||
			std::any_of(
				tracks.begin(), tracks.end(), [&state](const Json& track) { return track.value(state, false); });
	}

	bool anyAutomation(const Json& project, const std::string& what)
	{
		const auto any = [&project](const char* kind, const std::string& flag)
		{
			const auto found = project.find(kind);
			return found != project.end() &&
				std::any_of(
					found->begin(), found->end(), [&flag](const Json& each) { return each.value(flag, false); });
		};
		return any("automation", what) ||
			(what == "write" && (any("tracks", "writeAutomation") || any("busses", "writeAutomation")));
	}

	bool takesNotes(const Json& project, const Json& track)
	{
		if (track.at("type") != "rackInstrument")
			return track.at("type") == "instrument";
		const auto channels = project.find("channels");
		return channels == project.end() ||
			std::none_of(channels->begin(), channels->end(), [&track](const Json& channel)
				{ return channel.at("id") == track.at("channel") && channel.contains("instrumentOutput"); });
	}

	widgets::Options outputChoices(const Json& project, const std::string& type, uint64_t channel)
	{
		return outputChoicesImpl(project, type, channel, nullptr);
	}

	widgets::Options outputChoices(
		const Json& project, const std::string& type, uint64_t channel, const StringTable& strings)
	{
		return outputChoicesImpl(project, type, channel, &strings);
	}

	void addSideChainChoices(widgets::Options& choices, const Json& project, uint64_t channel)
	{
		addSideChainChoicesImpl(choices, project, channel, nullptr);
	}

	void addSideChainChoices(
		widgets::Options& choices, const Json& project, uint64_t channel, const StringTable& strings)
	{
		addSideChainChoicesImpl(choices, project, channel, &strings);
	}

	namespace
	{
		// A direct routing slot's destination choices: the channel's output choices without the destinations another
		// slot of the channel already uses (#108).
		widgets::Options directRoutingChoices(widgets::Options options, const Json& channelJson, size_t slot)
		{
			const auto direct = channelJson.find("directRouting");
			const Json routes = direct != channelJson.end() && direct->is_object()
				? direct->value("routes", Json::array())
				: Json::array();
			for (size_t other = 0; other < routes.size(); ++other)
			{
				if (other == slot)
					continue;
				if (routes[other].value("destination", uint64_t{0}) == 0)
					continue;
				const std::string value = routeChoice(routes[other]);
				options.erase(std::remove_if(options.begin(), options.end(),
								  [&value](const auto& option) { return option.first == value; }),
					options.end());
			}
			return options;
		}
	}

	// Where an audio track records from: an input bus, or an output bus, a group or an effect channel whose audio
	// doesn't come back to it, which it then plays as it monitors it (reference manual pp. 472-473).
	widgets::Options inputChoices(const Json& project, uint64_t channel)
	{
		return inputChoicesImpl(project, channel, nullptr);
	}

	widgets::Options inputChoices(const Json& project, uint64_t channel, const StringTable& strings)
	{
		return inputChoicesImpl(project, channel, &strings);
	}

	std::string routeChoice(const Json& route)
	{
		const std::string destination = std::to_string(route.at("destination").get<uint64_t>());
		const auto input = route.value("sideChainInput", uint32_t{0});
		return input != 0 ? destination + ":" + std::to_string(input) : destination;
	}

	Json routeFields(const std::string& choice)
	{
		const size_t colon = choice.find(':');
		return {{"destination", std::strtoull(choice.c_str(), nullptr, 10)},
			{"sideChainInput",
				colon != std::string::npos ? std::strtoul(choice.c_str() + colon + 1, nullptr, 10) : 0UL}};
	}

	std::string outputChoice(const Json& channel)
	{
		return routeChoice({{"destination", channel.at("output")},
			{"sideChainInput", channel.value("outputSideChainInput", uint32_t{0})}});
	}

	Json outputRoute(const std::string& choice)
	{
		const Json route = routeFields(choice);
		return {{"output", route.at("destination")}, {"outputSideChainInput", route.at("sideChainInput")}};
	}

	std::string inputChoice(const Json& channel)
	{
		const std::string input = std::to_string(channel.at("input").get<uint64_t>());
		const Json single = channel.value("inputChannel", Json());
		return single.is_number() ? input + ":" + std::to_string(single.get<int>()) : input;
	}

	Json inputRoute(const std::string& choice)
	{
		const size_t colon = choice.find(':');
		return {{"input", std::strtoull(choice.c_str(), nullptr, 10)},
			{"inputChannel",
				colon != std::string::npos ? Json(std::strtol(choice.c_str() + colon + 1, nullptr, 10))
										   : Json(nullptr)}};
	}

	widgets::Options midiOutputPortChoices(const Json& ports, const std::string& selected)
	{
		widgets::Options options;
		const auto listed = ports.find("ports");
		if (listed != ports.end())
			for (const Json& port : *listed)
				if (!port.at("input").get<bool>() && port.value("visible", true) && port.value("present", true))
					options.emplace_back(
						port.at("backend").get<std::string>() + "/out/" + port.at("id").get<std::string>(),
						port.value("showAs", port.at("id").get<std::string>()));
		if (!selected.empty() &&
			std::none_of(options.begin(), options.end(), [&](const auto& choice) { return choice.first == selected; }))
			options.emplace_back(selected, selected + " (unavailable)");
		return options;
	}

	widgets::Options soundOutputChoices(
		const Json& project, const Json& ports, const std::string& selected, const StringTable& strings)
	{
		widgets::Options options{{"", strings.text("drumMaps.defaultOutput")}};
		for (const Json& track : project.value("tracks", Json::array()))
			if (takesNotes(project, track))
				options.emplace_back(std::to_string(track.at("channel").get<uint64_t>()), track.at("name"));
		widgets::Options portChoices = midiOutputPortChoices(ports, "");
		options.insert(options.end(), portChoices.begin(), portChoices.end());
		if (!selected.empty() &&
			std::none_of(options.begin(), options.end(), [&](const auto& choice) { return choice.first == selected; }))
			options.emplace_back(selected, strings.text("drumMaps.unavailable", {{"name", selected}}));
		return options;
	}

	bool routesTo(const Json& project, uint64_t from, uint64_t to)
	{
		if (from == 0 || to == 0)
			return false;
		const auto channels = project.find("channels");
		if (channels == project.end())
			return false;
		std::vector<uint64_t> pending{from};
		const auto busses = project.find("busses");
		const auto slots = project.find("slots");
		const auto takesFrom = [](const Json& plugin, const char* key, uint64_t source)
		{
			const auto sources = plugin.find(key);
			return sources != plugin.end() &&
				std::any_of(sources->begin(), sources->end(),
					[source](const Json& each) { return each.at("channel") == source; });
		};
		std::set<uint64_t> seen;
		while (!pending.empty())
		{
			const uint64_t next = pending.back();
			pending.pop_back();
			if (next == to)
				return true;
			if (next == 0 || !seen.insert(next).second) // a channel without a destination leads nowhere
				continue;
			if (busses != project.end())
				for (const Json& bus : *busses)
					if (bus.at("id") == next && bus.at("direction") == "output" && bus.at("parent") != 0)
						pending.push_back(bus.at("parent").get<uint64_t>());
			// The channels that record next's audio play after it, as its output and sends do, and so do the returns
			// that play further outputs of its instrument (#73).
			for (const Json& recording : *channels)
				if (recording.at("input") == next || takesFrom(recording, "instrumentSideChain", next) ||
					takesFrom(recording, "stripSideChain", next) ||
					(recording.contains("instrumentOutput") && recording.at("instrumentOutput").at("channel") == next))
					pending.push_back(recording.at("id").get<uint64_t>());
			// So do the channels of the plugins with a side-chain source on it, or that it is routed to (#74).
			if (slots != project.end())
				for (const Json& slot : *slots)
					if (slot.at("id") == next || takesFrom(slot, "sideChain", next))
						pending.push_back(slot.at("channel").get<uint64_t>());
			const auto channel = std::find_if(
				channels->begin(), channels->end(), [next](const Json& each) { return each.at("id") == next; });
			if (channel != channels->end())
				for (const uint64_t id : routing(*channel))
					pending.push_back(id);
		}
		return false;
	}

	void SoloHold::pressed(Rml::Element* target)
	{
		m_button = {};
		for (Rml::Element* up = target; up != nullptr; up = up->GetParentNode())
			if (up->HasAttribute("control"))
			{
				if (up->GetAttribute<Rml::String>("control", "") == "solo")
				{
					m_button = up->GetObserverPtr();
					m_at = Rml::GetSystemInterface()->GetElapsedTime();
				}
				return;
			}
	}

	bool SoloHold::held(const Rml::Element& button) const
	{
		return m_button.get() == &button && Rml::GetSystemInterface()->GetElapsedTime() - m_at >= g_seconds;
	}

	namespace
	{
		// Whether an automation lane (project.get's JSON) is the channel's track's, or the bus's (#2339).
		bool ownsLane(const MixerChannel& channel, const Json& lane)
		{
			return channel.bus != nullptr ? lane.value("bus", uint64_t{0}) == channel.id
										  : lane.value("track", uint64_t{0}) == channel.track;
		}
	}

	std::vector<MixerChannel> mixerChannels(const Json& project)
	{
		std::vector<MixerChannel> result;
		const auto busses = [&](const char* direction)
		{
			for (const Json& bus : project.at("busses"))
				if (bus.at("direction") == direction && bus.at("parent") == 0)
					result.push_back({bus.at("id").get<uint64_t>(), 0, direction, bus.at("name").get<std::string>(),
						nullptr, {}, Json::object(), {}, bus.value("volume", 0.0), false,
						bus.value("writeAutomation", false), false, &bus});
		};
		busses("input");
		std::map<uint64_t, const Json*> channels;
		for (const Json& channel : project.at("channels"))
			channels[channel.at("id").get<uint64_t>()] = &channel;
		for (const Json& track : project.at("tracks"))
		{
			const auto channel = channels.find(track.at("channel").get<uint64_t>());
			if (channel == channels.end())
				continue;
			const Json color = track.value("color", Json());
			result.push_back({channel->first, track.at("id").get<uint64_t>(),
				trackType(track.at("type").get<std::string>()), track.at("name").get<std::string>(), channel->second,
				track.value("picture", std::string()), track.value("pictureSettings", Json::object()),
				color.is_string() && relativeLuminance(color.get<std::string>()).has_value() ? color.get<std::string>()
																							 : std::string(),
				0.0, !track.value("frozen", Json()).is_null(), track.value("writeAutomation", false),
				track.value("trimAutomation", false)});
		}
		busses("output");
		return result;
	}

	Mixer::Mixer(EngineBinding& binding, const StringTable& strings, MeterReader& meters, Docking& docking,
		Rml::Element& root, std::string view, MixerKind kind, MixerActions actions)
		: m_binding(binding), m_strings(strings), m_stepOwner(binding.stepOwner("mixer")), m_docking(docking),
		  m_root(root.GetObserverPtr()), m_view(std::move(view)), m_kind(kind), m_actions(std::move(actions)),
		  m_meterReader(meters), m_metered(meters.show())
	{
		Rml::ElementDocument* document = root.GetOwnerDocument();
		const bool settings = m_kind == MixerKind::ChannelSettings;
		const auto t = [this](const char* id) { return encode(m_strings.text(id)); };
		// The toolbar (reference manual pp. 444-449): what the mixer shows; in the channel settings window, which
		// channel it shows (pp. 501-503). The menus go into the body, so that no zone clips them.
		const std::string toolbarAttributes = m_kind == MixerKind::Window
			? R"( sections="mixerToolbar" fit="room" contextmenu="mixer-toolbar-setup")"
			: "";
		std::string rml = settings
			? std::string(R"(<div class="mixer channel-settings"><div class="toolbar mixer-toolbar">)") +
				R"(<button id="settings-previous" title=")" + t("channelSettings.previousTip") +
				R"(">&lt;</button><button id="settings-next" title=")" + t("channelSettings.nextTip") +
				R"(">&gt;</button><textdisplay class="settings-name" data-i18n-user="" title=")" +
				t("channelSettings.nameTip") + R"("/><button id="settings-output" title=")" +
				t("channelSettings.outputTip") + R"("/>)"
			: std::string(R"(<div class="mixer"><div class="toolbar mixer-toolbar")") + toolbarAttributes +
				R"(><button id="mixer-filter" menu="mixer-filter-menu" title=")" + t("mixer.filterTip") + R"(">)" +
				t("mixer.filter") + R"(</button><button id="mixer-agents" menu="mixer-agents-menu" title=")" +
				t("mixer.agentsTip") + R"(">)" + t("mixer.agents") +
				R"(</button><button id="mixer-find" menu="mixer-find-menu" class="icon-only" title=")" +
				t("mixer.findTip") + R"("><svg class="icon" src="../icons/general-search.svg"/></button>)";
		if (!settings)
		{
			// The mixer history's Undo and Redo (reference manual pp. 443-444, 450).
			rml += R"(<button id="mixer-undo" class="icon-only" title=")" + t("mixer.undoTip") +
				R"(" disabled=""><svg class="icon" src="../icons/general-undo.svg"/></button>)" +
				R"(<button id="mixer-redo" class="icon-only" title=")" + t("mixer.redoTip") +
				R"(" disabled=""><svg class="icon" src="../icons/general-redo.svg"/></button>)";
			for (const StateButton& button : g_states)
				rml += std::string(R"(<button class="toggle )") + button.state + R"(" deactivate=")" + button.state +
					R"(" title=")" + t(button.titleId) + R"(">)" + t(button.labelId) + "</button>";
			// Activate/Deactivate Read and Write for All Tracks (reference manual pp. 447, 871).
			for (const AutomationSwitch& button : g_automationSwitches)
				rml += std::string(R"(<button class="toggle )") + button.what + R"(" automation-all=")" + button.what +
					R"(" command=")" + button.command + R"(" onclick="gnubase.ui.command{command = ')" +
					button.command + R"('}" title=")" +
					encode(m_strings.text(std::string("toolbar.") + button.what + "All")) + R"(">)" +
					t(button.labelId) + "</button>";
			// The link group options (reference manual pp. 457-460), which work on the selected channels.
			rml += R"(<button id="mixer-link-channels" link-selected="link" disabled="" title=")" + t("mixer.linkTip") +
				R"(">)" + t("mixer.link") +
				R"(</button><button id="mixer-link-settings" link-selected="settings" disabled="" title=")" +
				t("mixer.editLinkGroup") + R"(">)" + t("mixer.linkSettings") +
				R"(</button><button id="mixer-link-suspend" class="toggle" link-selected="suspend" title=")" +
				t("mixer.suspendTip") + R"(">)" + t("mixer.suspend") +
				R"(</button><button id="mixer-link-absolute" class="toggle" link-selected="absolute" title=")" +
				t("mixer.absoluteTip") + R"(">)" + t("mixer.absolute") +
				R"(</button><button id="mixer-link-quick" class="toggle" link-selected="quick" title=")" +
				t("mixer.quickLinkTip") + R"(">)" + t("mixer.quickLink") + "</button>";
			// The snapshots (reference manual pp. 444, 451-454).
			rml += MixerSnapshots::toolbarRml(m_strings);
			// The transport buttons (reference manual p. 446), in the mixer windows only: TransportControls drives
			// them as it does the project window's transport bar.
			if (m_kind == MixerKind::Window)
			{
				rml +=
					R"(<div class="toolbar-section mixer-transport" section="transport" )"
					R"(data-i18n-label="transport.section.transportControls" data-i18n-help="help.transportControls" )"
					R"(help-link="transport-bar.md">)";
				rml +=
					R"(<button id="mixer-previous-marker" class="icon-only" command="locate.previousMarker" title=")" +
					t("transport.previousMarker") +
					R"("><svg class="icon" src="../icons/transport-to-start.svg"/></button>)" +
					R"(<button id="mixer-next-marker" class="icon-only" command="locate.nextMarker" title=")" +
					t("transport.nextMarker") +
					R"("><svg class="icon" src="../icons/transport-to-end.svg"/></button>)" +
					R"(<button id="mixer-rewind" class="icon-only" command="wind.rewind" hold="" title=")" +
					t("transport.rewind") + R"("><svg class="icon" src="../icons/transport-rewind.svg"/></button>)" +
					R"(<button id="mixer-forward" class="icon-only" command="wind.forward" hold="" title=")" +
					t("transport.forward") + R"("><svg class="icon" src="../icons/transport-forward.svg"/></button>)" +
					R"(<button id="mixer-cycle" class="icon-only" command="transport.toggle" )"
					R"(parameters='{"setting": "cycle"}' state="cycle" title=")" +
					t("transport.cycle") + R"("><svg class="icon" src="../icons/transport-loop.svg"/></button>)" +
					R"(<button id="mixer-stop" class="icon-only" command="transport.stop" title=")" +
					t("transport.stop") + R"("><svg class="icon" src="../icons/transport-stop.svg"/></button>)" +
					R"(<button id="mixer-start" class="icon-only" command="transport.play" state="playing" title=")" +
					t("transport.start") + R"("><svg class="icon" src="../icons/transport-play.svg"/></button>)" +
					R"(<button id="mixer-record" class="icon-only" command="transport.toggle" )"
					R"(parameters='{"setting": "record"}' state="recording" waiting="recordWaiting" title=")" +
					t("transport.record") +
					R"("><svg class="icon" src="../icons/transport-record.svg"/></button></div>)";
			}
		}
		rml += R"(<div class="spacer"/>)";
		if (settings)
			rml += R"(<button id="settings-functions" menu="settings-functions-menu" class="icon-only" title=")" +
				t("mixer.functionsTip") + R"("><svg class="icon" src="../icons/general-menu.svg"/></button>)";
		else // the zoom palette (reference manual p. 448) and the Functions menu (pp. 461-462)
			rml += R"(<button zoom="width-" title=")" + t("mixer.reduceWidth") + R"(">)" + t("mixer.widthMinus") +
				R"(</button><valuefield id="mixer-channel-count" min="1" max=")" +
				std::to_string(engine::g_mixerMaxChannelCount) + R"(" step="1" decimals="0" title=")" +
				t("mixer.channelCountTip") + R"("/><button zoom="width+" title=")" + t("mixer.increaseWidth") +
				R"(">)" + t("mixer.widthPlus") + R"(</button><button zoom="height-" title=")" +
				t("mixer.reduceHeight") + R"(">)" + t("mixer.heightMinus") +
				R"(</button><button zoom="height+" title=")" + t("mixer.increaseHeight") + R"(">)" +
				t("mixer.heightPlus") +
				R"(</button><button id="mixer-functions" menu="mixer-functions-menu" class="icon-only" title=")" +
				t("mixer.functionsTip") + R"("><svg class="icon" src="../icons/general-menu.svg"/></button>)";
		if (m_kind == MixerKind::Window)
			rml += R"(<button id="mixer-left-zone" type="toggle" toggle="left" class="icon-only" title=")" +
				t("toolbar.showLeft") + R"("><svg class="icon" src="../icons/layout-left-zone.svg"/></button>)" +
				// The right zone, where the control room shows (reference manual p. 520).
				R"(<button id="mixer-right-zone" type="toggle" toggle="right" class="icon-only" title=")" +
				t("toolbar.showRight") + R"("><svg class="icon" src="../icons/layout-right-zone.svg"/></button>)";
		rml += R"(<button id="mixer-layout" menu="mixer-layout-pane" class="icon-only" title=")" +
			t("toolbar.windowLayout") + R"("><svg class="icon" src="../icons/general-arrow-down.svg"/></button></div>)";
		// The Channel Overview and the Meter Bridge (reference manual p. 439), above the fader section in the mixer
		// windows only; Set up Window Layout shows and hides them.
		if (m_kind == MixerKind::Window)
			rml += R"(<div class="mixer-overview" zone-panel="channelOverview" default="hidden" )"
				   R"(data-i18n-help="help.mixer.channelOverview"><div class="mixer-overview-channels list"/></div>)"
				   R"(<div class="mixer-meter-bridge" zone-panel="meterBridge" default="hidden" )"
				   R"(contextmenu="mixer-meter-bridge-menu" data-i18n-help="help.mixer.meterBridge">)"
				   R"(<div class="mixer-bridge-channels"/></div>)";
		// The fader section (reference manual pp. 436-437, 443): the strips locked to its left or right by the Zones
		// tab stay at that edge, the others scroll between them.
		rml +=
			R"(<div class="mixer-fader-section"><div class="mixer-locked-zone" side="left"/><div class="mixer-channels")" +
			std::string(settings ? "" : R"( contextmenu="mixer-channels-menu")") +
			R"("><div class="mixer-drop-line"/></div><div class="mixer-locked-zone" side="right"/></div></div>)";
		root.SetInnerRML(rml);
		if (Rml::Element* toolbar = root.QuerySelector(".mixer-toolbar"))
			localize(*toolbar, m_strings);
		if (m_kind == MixerKind::Window)
		{
			if (Rml::Element* overview = root.QuerySelector(".mixer-overview"))
			{
				m_overview = overview->GetObserverPtr();
				localize(*overview, m_strings);
			}
			if (Rml::Element* bridge = root.QuerySelector(".mixer-meter-bridge"))
			{
				m_bridge = bridge->GetObserverPtr();
				localize(*bridge, m_strings);
			}
		}
		if (!settings)
			m_snapshots = std::make_unique<MixerSnapshots>(
				m_binding, m_strings, *root.QuerySelector(".mixer-toolbar"),
				[this] { return std::vector<uint64_t>(m_selected.begin(), m_selected.end()); },
				m_actions.snapshotRecall, m_actions.recallSnapshot);
		m_strips = root.QuerySelector(".mixer-channels")->GetObserverPtr();
		m_dropLine = root.QuerySelector(".mixer-drop-line")->GetObserverPtr();
		m_faderSection = root.QuerySelector(".mixer-fader-section")->GetObserverPtr();
		m_zoneLeft = root.QuerySelector(".mixer-locked-zone[side=left]")->GetObserverPtr();
		m_zoneRight = root.QuerySelector(".mixer-locked-zone[side=right]")->GetObserverPtr();
		if (Rml::Element* filter = root.QuerySelector("#mixer-filter"))
			m_filter = filter->GetObserverPtr();

		std::string filter;
		for (const auto& [type, label] : g_types)
			filter += std::string(R"(<menuitem type="toggle" channel-type=")") + type + R"(" checked="">)" +
				encode(m_strings.text(label)) + "</menuitem>";
		// A mixer window's left zone (reference manual p. 439) and its menu bar (p. 55): GNUbase's own addition to
		// the pane, for platforms whose title bar has no Show Menu Bar item.
		std::string layout;
		if (m_kind == MixerKind::Window)
			layout += R"(<button type="toggle" toggle="channelOverview">)" + t("windowLayout.channelOverview") +
				R"(</button><button type="toggle" toggle="meterBridge">)" + t("windowLayout.meterBridge") +
				R"(</button><button type="toggle" toggle="menuBar">)" + t("windowLayout.menuBar") +
				R"(</button><button type="toggle" toggle="left">)" + t("windowLayout.leftZone") +
				R"(</button><button type="toggle" toggle="right">)" + t("windowLayout.rightZone") + "</button>";
		layout += R"(<button type="toggle" trim-toggle="">)" + t("automation.showTrim") + "</button>" +
			R"(<div setup-presets="channel"/><button setup-preset-save="channel">)" + t("setup.savePreset") +
			R"(</button><button setup-all="channel">)" + t("setup.showAll") +
			R"(</button><button setup-reset="channel">)" + t("setup.resetAll") + R"(</button><div setup="channel"/>)";
		const auto item = [&t](const std::string& attributes, const char* id)
		{ return R"(<menuitem )" + attributes + ">" + t(id) + "</menuitem>"; };
		const auto toggleItem = [&t](const std::string& attributes, const char* id)
		{ return R"(<menuitem type="toggle" )" + attributes + ">" + t(id) + "</menuitem>"; };
		// The channel settings window has the Functions menu (pp. 461, 503) instead of the filter and the agents.
		std::vector<std::pair<std::string, std::string>> menus = {
			{R"(<menu id="mixer-filter-menu">)", filter},
			{R"(<menu id="mixer-agents-menu">)",
				item(R"(agent="showAll")", "mixer.agentShowAll") +
					item(R"(agent="showSelected")", "mixer.agentShowSelected") +
					item(R"(agent="hideSelected")", "mixer.agentHideSelected") +
					item(R"(agent="data-all")", "mixer.agentDataAll") +
					item(R"(agent="data-cursor")", "mixer.agentDataCursor") +
					item(R"(agent="data-locators")", "mixer.agentDataLocators") +
					item(R"(agent="connected")", "mixer.agentConnected") + R"(<menuseparator/>)" +
					item(R"(agent="undo")", "mixer.agentUndo") + item(R"(agent="redo")", "mixer.agentRedo")},
			{R"(<menu id="mixer-find-menu">)", ""}, // showFindMenu fills it
			// The fader section's context menu (reference manual p. 516).
			{R"(<menu id="mixer-channels-menu">)", item(R"(add-track="vca")", "mixer.addVcaTrack")},
			// A strip's context menu: Move Selected Channels (reference manual p. 496).
			{R"(<menu id="mixer-channel-menu">)",
				R"(<menuitem>)" + t("mixer.moveSelected") + "<menu>" +
					item(R"(move-selected="newFolder")", "mixer.moveNewFolder") +
					item(R"(move-selected="previous")", "mixer.movePrevious") +
					item(R"(move-selected="next")", "mixer.moveNext") +
					item(R"(move-selected="first")", "mixer.moveFirst") +
					item(R"(move-selected="last")", "mixer.moveLast") + R"(</menu></menuitem>)" +
					// Linking them (pp. 459, 517).
					item(R"(link-selected="new")", "mixer.linkSelected") +
					item(R"(link-selected="vca")", "mixer.addVcaTrackToSelected")},
			// The Functions menu (reference manual pp. 461-462), with the meters' Global Meter Settings too.
			{R"(<menu id="mixer-functions-menu">)",
				toggleItem(R"(function="scrollToSelected")", "mixer.scrollToSelected") +
					item(R"(function="copy")", "mixer.copySettings") +
					item(R"(function="paste")", "mixer.pasteSettings") + R"(<menuitem submenu="zoom">)" +
					t("toolbar.zoom") + "<menu>" + item(R"(zoom="width-")", "mixer.reduceWidth") +
					item(R"(zoom="width+")", "mixer.increaseWidth") + item(R"(zoom="height-")", "mixer.reduceHeight") +
					item(R"(zoom="height+")", "mixer.increaseHeight") + R"(</menu></menuitem><menuseparator/>)" +
					(m_actions.openAudioConnections
							? item(R"(function="audioConnections")", "mixer.openAudioConnections")
							: std::string()) +
					R"(<menuitem id="mixer-cue-channels" submenu="cueChannels" title=")" + t("mixer.cueChannelsTip") +
					R"(">)" + t("mixer.cueChannels") + R"(<menu id="mixer-cue-channels-menu"></menu></menuitem>)" +
					toggleItem(R"(function="constrain")", "toolbar.section.constrainLatency") +
					toggleItem(R"(function="summing")", "mixer.summingMode") +
					toggleItem(R"(function="listenAfterFader")", "mixer.afterFaderListen") +
					R"(<menuitem submenu="eqTransition">)" + t("mixer.eqTransition") + "<menu>" +
					item(R"(eq-transition="soft" checked="")", "mixer.eqTransitionSoft") +
					item(R"(eq-transition="quick")", "mixer.eqTransitionQuick") +
					R"(</menu></menuitem><menuseparator/>)" + item(R"(function="saveChannels")", "mixer.saveChannels") +
					item(R"(function="loadChannels")", "mixer.loadChannels") + R"(<menuitem submenu="meters">)" +
					t("mixer.globalMeterSettings") + "<menu>" + meterItemsRml(m_strings) + "</menu></menuitem>" +
					item(R"(function="resetChannels")", "mixer.resetChannels") +
					(m_kind == MixerKind::Window ? toggleItem(R"(function="linkMixers")", "mixer.linkMixers")
												 : std::string())},
		};
		if (settings)
			menus = {{R"(<menu id="settings-functions-menu">)",
				item(R"(function="copy")", "mixer.copyChannelSettings") +
					item(R"(function="paste")", "mixer.pasteChannelSettings") +
					toggleItem(R"(function="follow" checked="")", "mixer.follow")}};
		menus.emplace_back(R"(<menu id="mixer-link-menu">)", ""); // showLinkMenu fills it
		menus.emplace_back(R"(<menu id="mixer-send-slot-menu">)",
			R"(<menuitem id="mixer-send-position">)" + t("mixer.moveToPreFader") + "</menuitem>" +
				R"(<menuitem id="mixer-send-add-effect">)" + t("mixer.addEffectTrackToSendMenu") + "</menuitem>");
		menus.emplace_back(R"(<menu id="mixer-direct-routing-menu">)",
			toggleItem(R"(direct-routing="summing" checked="")", "mixer.summingModeShort"));
		menus.emplace_back(R"(<menu id="mixer-panner-menu">)",
			R"(<menuitem panner-mode="balance" checked="">)" + encode(m_strings.text("mixer.pannerBalance")) +
				R"(</menuitem><menuitem panner-mode="combined">)" + encode(m_strings.text("mixer.pannerCombined")) +
				"</menuitem>");
		// Of the other controls that modulators move: only their item (reference manual p. 1072).
		menus.emplace_back(R"(<menu id="mixer-parameter-menu">)", "");
		menus.emplace_back(R"(<menu id="mixer-meter-menu">)", meterItemsRml(m_strings));
		// The Meter Bridge's context menu chooses PPM or Wave (reference manual p. 439).
		if (m_kind == MixerKind::Window)
			menus.emplace_back(R"(<menu id="mixer-meter-bridge-menu">)",
				item(R"(bridge-type="ppm" checked="")", "mixer.bridgeTypePpm") +
					item(R"(bridge-type="wave")", "mixer.bridgeTypeWave"));
		// The Quick Controls section header's menu (reference manual pp. 495-496, 1012-1013).
		menus.emplace_back(R"(<menu id="mixer-quickcontrols-menu">)",
			R"(<menuitem submenu="quickControlsView">)" + encode(strings.text("quickControls.showAs")) + R"(<menu>)" +
				R"(<menuitem quick-controls-view="combined">)" + encode(strings.text("quickControls.combined")) +
				"</menuitem>"
				R"(<menuitem quick-controls-view="separate" checked="">)" +
				encode(strings.text("quickControls.separate")) + R"(</menuitem></menu></menuitem>)" +
				R"(<menuitem quick-controls-show-automated>)" + encode(strings.text("quickControls.showAutomated")) +
				"</menuitem>");
		menus.emplace_back(R"(<menu id="mixer-layout-pane" class="setup-pane">)", layout);
		// The toolbar's setup pane (reference manual p. 1575): its sections hide when they have no room, and the user
		// shows and hides them here, as on the project window's toolbar.
		if (m_kind == MixerKind::Window)
			menus.emplace_back(R"(<menu id="mixer-toolbar-setup" class="setup-pane">)",
				R"(<div setup-presets="mixerToolbar"/><button setup-preset-save="mixerToolbar">)" +
					t("setup.savePreset") + R"(</button><button setup-all="mixerToolbar">)" + t("setup.showAll") +
					R"(</button><button setup-reset="mixerToolbar">)" + t("setup.resetAll") +
					R"(</button><div setup="mixerToolbar"/>)");

		for (const auto& [open, items] : menus)
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(open + items + "</menu>");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			menu->AddEventListener(Rml::EventId::Change, this);
			m_menus.push_back(menu->GetObserverPtr());
			const std::string menuId = menu->GetId();
			if (menuId == "mixer-meter-menu")
				m_meterMenu = menu->GetObserverPtr();
			if (menuId == "mixer-parameter-menu" || menuId == "mixer-panner-menu" || menuId == "mixer-send-slot-menu")
				m_modulatorMenus[menuId] = std::make_unique<ModulatorMenu>(m_binding, m_strings, *menu);
		}
		m_docking.arrangeSections(*m_menus.back().get()); // the setup pane, once the docking window knows the set
		for (const Rml::EventId id : g_rootEvents)
			root.AddEventListener(id, this);
		root.AddEventListener(Rml::EventId::Blur, this, true);    // the notepad's, which doesn't bubble
		root.AddEventListener(Rml::EventId::Keydown, this, true); // before the notepad takes Escape
		root.AddEventListener(Rml::EventId::Click, this, true);   // a routing option already selected emits no change
		// Every mouseup ends a channel name's drag, also one outside the mixer.
		m_strips->AddEventListener(Rml::EventId::Scroll, this);
		if (Rml::Context* context = root.GetContext())
		{
			m_window = context->GetRootElement()->GetObserverPtr();
			m_window->AddEventListener(Rml::EventId::Mouseup, this);
		}
		// The linked windows scroll one after another (Link Mixer Windows, reference manual p. 462).
		if (m_kind == MixerKind::Window && m_actions.link)
			m_actions.link->add(*this);

		// Every change to the project is an undo step or a new project. A step that changed only channels or busses,
		// such as each step of a fader drag, needs no read: their events bring them (#1881).
		for (const char* event : {"history.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event,
				[this, reset = std::string(event) == "project.reset"](const engine::Event& changed)
				{
					// The History tab and the toolbar's Undo and Redo (reference manual pp. 443-444, 450).
					if (reset)
					{
						m_sendSource.reset(); // a new project may reuse the same channel ids and rows
						m_directSource.reset();
						m_quickSource.reset();
						m_pannerSource.reset();
						m_selected.clear();
						m_awaited.clear();
						m_anchor = 0;
						m_lockedLeft.clear(); // until requestView's answer brings the new project's
						m_lockedRight.clear();
						m_writing.clear();       // and the lanes its write passes ran on
						m_pendingClicks.clear(); // the old project's channels' clicks, whose ids the new one's may have
						showHistoryButtons(false, false);
						requestHistory();
					}
					else
					{
						requestHistory(); // its answer enables the Undo and Redo if the adjacent step is a mixer's
					}
					const std::vector<engine::Event> steps = m_channelSteps.settle(
						changed, {"channel.changed", "bus.changed", "bus.volume.changed", "bus.sections.changed"});
					if (changedOnly(
							changed, {"channel.changed", "bus.changed", "bus.volume.changed", "bus.sections.changed"}))
					{
						// New routing changes which destinations the other strips' sends can take, and a new routing
						// or format which strips routed into a channel have a panner; a renamed bus what they are
						// called.
						bool rerouted = false;
						std::set<uint64_t> channels;
						for (const engine::Event& each : steps)
						{
							Json before;
							if (const Json* channel = takeChannel(m_project, each, &before))
							{
								// A new input changes the lists of the strips that record from a channel too.
								rerouted = rerouted || routing(before) != routing(*channel) ||
									before.value("input", Json()) != channel->value("input", Json()) ||
									before.value("instrumentSideChain", Json()) !=
										channel->value("instrumentSideChain", Json()) ||
									before.value("stripSideChain", Json()) !=
										channel->value("stripSideChain", Json()) ||
									before.value("instrumentSideChainEnabled", Json()) !=
										channel->value("instrumentSideChainEnabled", Json()) ||
									before.value("format", Json()) != channel->value("format", Json());
								const uint64_t id = channel->at("id").get<uint64_t>();
								channels.insert(id);
								m_projectRead = m_binding.handed();
								showChannel(id);
							}
							else if (const Json* bus = takeBus(m_project, each))
							{
								// A bus's fader and processing sections, which its strip shows.
								const uint64_t id = bus->at("id").get<uint64_t>();
								const auto shown = std::find_if(m_channels.begin(), m_channels.end(),
									[id](const MixerChannel& c) { return c.id == id; });
								if (shown != m_channels.end())
								{
									// A new name changes the lists of the strips that can play into the bus too.
									const auto name = bus->value("name", std::string());
									rerouted = rerouted || shown->name != name;
									shown->name = name;
									shown->volume = bus->value("volume", 0.0);
									shown->writeAutomation = bus->value("writeAutomation", false);
								}
								m_projectRead = m_binding.handed();
								showChannel(id);
							}
						}
						// A quick control of a parameter that changed shows its new value; no full project read follows
						// a step that changed only channels.
						if (m_quickControlsVisible)
						{
							std::set<uint64_t> tracks;
							for (const uint64_t id : channels)
								for (const auto& entry : m_quickControls)
									if (quickControlShows(entry.first, id))
										tracks.insert(entry.first);
							for (const uint64_t track : tracks)
								requestQuickControl(track, false);
						}
						if (rerouted)
							show();
						return;
					}
					requestProject();
					if (!reset)
						return;
					// A note being typed belongs to the project that went, as the inspector's edits do
					// (Inspector::dropEdits).
					m_dropping = true;
					leaveNotes();
					m_dropping = false;
					requestView();
				}));
		m_subscriptions.push_back(
			m_binding.on("channel.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("bus.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("bus.volume.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("bus.sections.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		const auto onStripChanged = [this](const engine::Event& event, const char* key, const char* list)
		{
			// The Channel Latency section follows what changes a channel's or a bus's latency: its slots, the strip
			// limiter, whether it records. Nothing here changes m_project, so a reference into it is enough.
			const Json& changed = event.data.at(key);
			const Json* before = nullptr;
			if (const auto items = m_project.find(list); items != m_project.end())
				for (const Json& each : *items)
					if (each.value("id", Json()) == changed.value("id", Json()))
						before = &each;
			const auto relevant = [](const Json& item)
			{
				return Json{{"slots", item.value("slots", Json::array())},
					{"recordEnable", item.value("recordEnable", false)},
					{"limiter", item.value("strip", Json::object()).value("limiter", Json::object())}};
			};
			if (before == nullptr || relevant(*before) != relevant(changed))
				requestLatencies();
		};
		m_subscriptions.push_back(m_binding.on("channel.changed",
			[onStripChanged](const engine::Event& event) { onStripChanged(event, "channel", "channels"); }));
		m_subscriptions.push_back(m_binding.on(
			"bus.changed", [onStripChanged](const engine::Event& event) { onStripChanged(event, "bus", "busses"); }));
		m_subscriptions.push_back(m_binding.on("bus.sections.changed",
			[onStripChanged](const engine::Event& event) { onStripChanged(event, "bus", "busses"); }));
		// A slot's plugin became ready or changed its latency: the overview shows what it reports now.
		m_subscriptions.push_back(m_binding.on("plugin.changed", [this](const engine::Event&) { requestLatencies(); }));
		// The routing lists offer each side-chain input of a loaded plugin (#74).
		m_subscriptions.push_back(
			m_binding.on("plugin.sideChainInputsChanged", [this](const engine::Event&) { requestProject(); }));
		// The automation moves the faders, knobs and buttons (reference manual p. 873, #2874).
		m_subscriptions.push_back(m_binding.on("automation.values", [this](const engine::Event&) { showPlaying(); }));
		// The lanes write passes run on: a W button shows writing while one of its lanes does (reference manual p.
		// 871).
		m_subscriptions.push_back(m_binding.on(
			"automation.writing", [this](const engine::Event& event) { showWriting(event.data.at("writingLanes")); }));
		m_binding.send("automation.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showWriting(result.value.at("writingLanes"));
			});
		// The Functions menu's Control Room Cue Channels (reference manual p. 462) shows the control room's cue
		// channels as they are.
		m_subscriptions.push_back(m_binding.on("controlRoom.changed",
			[this](const engine::Event& event)
			{
				m_room = event.data;
				showCueChannels();
			}));
		m_binding.send("controlRoom.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					m_room = result.value;
					showCueChannels();
				}
			});
		m_subscriptions.push_back(m_binding.on("mixer.changed",
			[this](const engine::Event& event)
			{
				if (event.data.at("mixer") == m_view && m_viewSends == 0)
					showView(event.data);
			}));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				for (const auto& [key, value] : event.data.at("values").items())
				{
					setting(key, value);
					// Latency constraining changes what the overview shows as off or in a low-latency mode (#119).
					if (key == "audio.constrainLatency" || key == "audio.constrainLatencyThreshold")
						requestLatencies();
				}
			}));
		for (const char* key : {"audio.constrainLatency", "audio.defaultSendLevel", "audio.eqTransition",
				 "meter.colorHandles", "meter.holdPeaks", "meter.holdForever", "meter.peakHoldTime", "meter.position",
				 "meter.fallback", "ui.colorizeMixerChannels", "ui.colorStrength", "ui.showSelectedChannelColor",
				 "ui.selectionBrightness", "ui.selectOnSolo", "mixer.scrollToSelectedChannel",
				 "mixer.showTrimAutomation", "mixer.meterBridgeType"})
			m_binding.send("settings.get", {{"key", key}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						setting(result.value.at("key").get<std::string>(), result.value.at("value"));
				});
		// Whether its channel visibility follows the track visibility (#166).
		const auto sync = [this](const Json& visibility)
		{
			m_syncs = visibility.at("sync") == m_view;
			showVisibilityList();
		};
		m_subscriptions.push_back(
			m_binding.on("trackVisibility.changed", [sync](const engine::Event& event) { sync(event.data); }));
		if (m_kind == MixerKind::Window)
			m_binding.send("trackVisibility.get", Json::object(),
				[sync, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						sync(result.value);
				});
		m_subscriptions.push_back(m_binding.watch<std::vector<std::vector<std::string>>>(
			m_root.get(),
			[this]
			{
				// Nobody sees the meters of a mixer in a hidden zone or behind another tab.
				const Rml::Element* strips = m_strips.get();
				return strips != nullptr && strips->IsVisible(true) ? readMeters()
																	: std::vector<std::vector<std::string>>();
			},
			[this](const std::vector<std::vector<std::string>>& shown) { showMeters(shown); }));
		// The strips fit the fader section again when it, the strips or their number change (Set Number of Channels).
		m_subscriptions.push_back(m_binding.watch<std::tuple<float, float, int>>(
			m_root.get(),
			[this]
			{
				Rml::Element* strips = m_strips.get();
				Rml::Element* first = strips != nullptr ? strips->QuerySelector(".mixer-channel") : nullptr;
				return std::tuple{strips != nullptr ? strips->GetClientWidth() : 0.0F,
					first != nullptr ? first->GetBox().GetSize(Rml::BoxArea::Border).x : 0.0F,
					strips != nullptr ? strips->GetNumChildren() : 0};
			},
			[this](const std::tuple<float, float, int>&) { fitStrips(); }));
		// A section that Set up Window Layout shows for the first time gets its controls (fillSections). The watch
		// counts, as one section may show in the step after another.
		m_subscriptions.push_back(m_binding.watch<int>(
			m_root.get(),
			[this, filled = 0]() mutable
			{
				if (sectionsWait())
				{
					show();
					++filled;
				}
				return filled;
			},
			[](int) {}));
		// The Quick Controls section (reference manual p. 495): when Set up Window Layout shows it, the strips' slots
		// are read.
		m_subscriptions.push_back(m_binding.watch<int>(
			m_root.get(),
			[this]
			{
				const Rml::Element* section =
					m_faderSection ? m_faderSection->QuerySelector(".mixer-channel [section=quickControls]") : nullptr;
				return section != nullptr && !section->IsClassSet("hidden") ? 1 : 0;
			},
			[this](int shown)
			{
				const bool visible = shown != 0;
				if (visible == m_quickControlsVisible)
					return;
				m_quickControlsVisible = visible;
				if (visible)
					requestQuickControls();
			}));

		// The Channel Overview and Meter Bridge (reference manual p. 439): what they show is made while they are
		// shown, and taken away while Set up Window Layout hides them.
		if (m_kind == MixerKind::Window)
			m_subscriptions.push_back(m_binding.watch<int>(
				m_root.get(),
				[this]
				{
					int shown = 0;
					if (m_overview && !m_overview->IsClassSet("hidden"))
						shown |= 1;
					if (m_bridge && !m_bridge->IsClassSet("hidden"))
						shown |= 2;
					return shown;
				},
				[this](int) { showPanels(); }));
		// The Meter Bridge's Wave (reference manual p. 439) follows the clock, not the meters' changes: every frame
		// keeps each side's highest level, and each 50 ms tick pushes it into the history and redraws the curves.
		if (m_kind == MixerKind::Window)
			m_subscriptions.push_back(m_binding.watch<int64_t>(
				nullptr,
				[this]
				{
					if (m_bridgeType != "wave" || !m_bridge || m_bridge->IsClassSet("hidden"))
						return int64_t{0};
					collectBridgeWavePeaks();
					return std::chrono::duration_cast<std::chrono::milliseconds>(
							   std::chrono::steady_clock::now().time_since_epoch())
							   .count() /
						g_bridgeWaveMilliseconds;
				},
				[this](int64_t tick)
				{
					if (tick > 0)
						showBridgeWave(tick);
				}));

		requestHardwarePorts();
		for (const char* name : {"audio.changed", "audio.portsChanged", "bus.added", "bus.removed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(name, [this](const engine::Event&) { requestHardwarePorts(); }));
		m_insertRack = std::make_unique<InsertRack>(
			m_binding, m_strings, root, "mixer", m_stepOwner, [this] { requestProject(); });
		m_insertRack->setModulatorActions(m_actions.modulators);
		m_insertRack->setOpenRemoteControlEditor(m_actions.openRemoteControlEditor);
		if (!settings)
		{
			requestView();
			// The toolbar's Undo and Redo start as the history says (reference manual pp. 443-444, 450).
			requestHistory();
		}
		requestProject();
	}

	Mixer::~Mixer()
	{
		leaveNotes();             // e.g. its window closing with F3
		m_modulatorMenus.clear(); // before the menus they are in
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_linkDialog.get()))
		{
			// Nothing changes the group any more: the dialog goes too.
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			dialog->RemoveEventListener(Rml::EventId::Change, this);
			closeDialog(*dialog, "cancel");
		}
		for (auto* open : {m_latencyDialog.get(), m_keepDialog.get(), m_cueValueDialog.get()})
			if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(open))
			{
				dialog->RemoveEventListener(g_dialogCloseEvent, this);
				closeDialog(*dialog, "cancel");
			}
		if (m_actions.link)
			m_actions.link->remove(*this);
		if (Rml::Element* strips = m_strips.get())
			strips->RemoveEventListener(Rml::EventId::Scroll, this);
		if (Rml::Element* window = m_window.get())
			window->RemoveEventListener(Rml::EventId::Mouseup, this);
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId id : g_rootEvents)
				root->RemoveEventListener(id, this);
			root->RemoveEventListener(Rml::EventId::Blur, this, true);
			root->RemoveEventListener(Rml::EventId::Keydown, this, true);
			root->RemoveEventListener(Rml::EventId::Click, this, true);
		}
		if (Rml::Element* visibility = m_visibility.get())
		{
			visibility->RemoveEventListener(Rml::EventId::Change, this);
			visibility->RemoveEventListener(Rml::EventId::Click, this);
		}
		if (Rml::Element* zones = m_zones.get())
			zones->RemoveEventListener(Rml::EventId::Change, this);
		if (Rml::Element* history = m_history.get())
		{
			history->RemoveEventListener(Rml::EventId::Click, this);
			history->RemoveEventListener(Rml::EventId::Dragstart, this);
			history->RemoveEventListener(Rml::EventId::Drag, this);
			history->RemoveEventListener(Rml::EventId::Dragend, this);
		}
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				element->RemoveEventListener(Rml::EventId::Change, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
	}

	void Mixer::setTransport(std::unique_ptr<TransportControls> transport)
	{
		m_transport = std::move(transport);
	}

	void Mixer::showVisibility(Rml::Element& element)
	{
		if (Rml::Element* old = m_visibility.get())
		{
			old->RemoveEventListener(Rml::EventId::Change, this);
			old->RemoveEventListener(Rml::EventId::Click, this);
		}
		m_visibility = element.GetObserverPtr();
		element.SetInnerRML(
			R"(<div class="toolbar mixer-visibility-toolbar"><button id="mixer-visibility-sync" title=")" +
			encode(m_strings.text("mixer.syncVisibility")) + R"(">=</button></div><div class="mixer-visibility"/>)");
		element.AddEventListener(Rml::EventId::Change, this);
		element.AddEventListener(Rml::EventId::Click, this);
		showVisibilityList();
	}

	void Mixer::showSnapshots(Rml::Element& element)
	{
		if (m_snapshots)
			m_snapshots->showTab(element);
	}

	void Mixer::recallSnapshot(int number)
	{
		if (m_snapshots)
			m_snapshots->recall(number);
	}

	void Mixer::showZones(Rml::Element& element)
	{
		if (Rml::Element* old = m_zones.get())
			old->RemoveEventListener(Rml::EventId::Change, this);
		m_zones = element.GetObserverPtr();
		element.SetInnerRML(R"(<div class="mixer-zones"/>)");
		element.AddEventListener(Rml::EventId::Change, this);
		showZonesList();
	}

	void Mixer::showZonesList()
	{
		Rml::Element* element = m_zones.get();
		Rml::Element* list = element != nullptr ? element->QuerySelector(".mixer-zones") : nullptr;
		if (list == nullptr)
			return;
		std::string rml;
		for (const MixerChannel& channel : m_channels)
		{
			const bool left = m_lockedLeft.count(channel.id) != 0;
			const bool right = m_lockedRight.count(channel.id) != 0;
			rml +=
				R"zone(<div class="mixer-zone-item"><button type="toggle" class="mixer-zone-dot" zone-channel=")zone" +
				std::to_string(channel.id) + R"zone(" zone-lock="left" title=")zone" +
				encode(m_strings.text("mixer.lockLeft")) + R"zone(")zone" +
				std::string(left ? R"zone( checked="")zone" : "") +
				R"zone(></button><span class="mixer-zone-name" data-i18n-user="">)zone" + encode(channel.name) +
				R"zone(</span><button type="toggle" class="mixer-zone-dot" zone-channel=")zone" +
				std::to_string(channel.id) + R"zone(" zone-lock="right" title=")zone" +
				encode(m_strings.text("mixer.lockRight")) + R"zone(")zone" +
				std::string(right ? R"zone( checked="")zone" : "") + R"zone(></button></div>)zone";
		}
		if (list->GetInnerRML() != rml)
			list->SetInnerRML(rml);
	}

	void Mixer::setLocked(uint64_t id, const std::string& side, bool locked)
	{
		std::set<uint64_t>& same = side == "left" ? m_lockedLeft : m_lockedRight;
		std::set<uint64_t>& other = side == "left" ? m_lockedRight : m_lockedLeft;
		if (locked)
		{
			same.insert(id);
			other.erase(id); // a channel is locked to one side only
		}
		else
		{
			same.erase(id);
		}
		sendView({{"lockedLeft", m_lockedLeft}, {"lockedRight", m_lockedRight}});
	}

	void Mixer::showHistory(Rml::Element& element)
	{
		if (Rml::Element* old = m_history.get())
		{
			old->RemoveEventListener(Rml::EventId::Click, this);
			old->RemoveEventListener(Rml::EventId::Dragstart, this);
			old->RemoveEventListener(Rml::EventId::Drag, this);
			old->RemoveEventListener(Rml::EventId::Dragend, this);
		}
		m_history = element.GetObserverPtr();
		element.SetInnerRML(
			R"hist(<div class="mixer-history-list" dragscroll="dragscroll"><div class="mixer-history-done"/>)hist"
			R"hist(<div class="mixer-history-grip" title=")hist" +
			encode(m_strings.text("mixer.historyGrip")) +
			R"hist("><div class="mixer-history-line"/></div><div class="mixer-history-undone"/>)hist"
			R"hist(</div>)hist");
		element.AddEventListener(Rml::EventId::Click, this);
		element.AddEventListener(Rml::EventId::Dragstart, this);
		element.AddEventListener(Rml::EventId::Drag, this);
		element.AddEventListener(Rml::EventId::Dragend, this);
		requestHistory();
	}

	void Mixer::requestHistory()
	{
		m_binding.send("history.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showHistoryList(result.value);
			});
	}

	void Mixer::showHistoryList(const Json& history)
	{
		m_historySteps = history.at("steps");
		m_historyPosition = history.at("position").get<int>();
		// The toolbar's Undo and Redo are enabled only when the step next to the position changed mixer parameters
		// (reference manual pp. 443-444, 450).
		showHistoryButtons(m_historyPosition > 0 &&
				m_historySteps.at(static_cast<size_t>(m_historyPosition - 1)).at("mixer").get<bool>(),
			m_historyPosition < static_cast<int>(m_historySteps.size()) &&
				m_historySteps.at(static_cast<size_t>(m_historyPosition)).at("mixer").get<bool>());
		Rml::Element* element = m_history.get();
		Rml::Element* done = element != nullptr ? element->QuerySelector(".mixer-history-done") : nullptr;
		Rml::Element* undone = element != nullptr ? element->QuerySelector(".mixer-history-undone") : nullptr;
		if (done == nullptr || undone == nullptr)
			return;
		m_historyMixer.clear();
		std::string doneRml;
		std::string undoneRml;
		for (size_t i = 0; i < m_historySteps.size(); ++i)
		{
			if (!m_historySteps.at(i).at("mixer").get<bool>())
				continue;
			m_historyMixer.push_back(static_cast<int>(i));
			const Json& step = m_historySteps.at(i);
			const bool isDone = static_cast<int>(i) < m_historyPosition;
			const std::string row = std::string(R"step(<div class="mixer-history-step )step") +
				(isDone ? "done" : "undone") + R"step(" history-step=")step" + std::to_string(i + 1) +
				R"step(" data-i18n-user=""><span class="action">)step" + encode(step.at("action").get<std::string>()) +
				R"step(</span><span class="time">)step" + encode(step.at("time").get<std::string>().substr(11, 8)) +
				R"step(</span></div>)step";
			(isDone ? doneRml : undoneRml) += row;
		}
		if (done->GetInnerRML() != doneRml)
			done->SetInnerRML(doneRml);
		if (undone->GetInnerRML() != undoneRml)
			undone->SetInnerRML(undoneRml);
	}

	void Mixer::historyJump(int position)
	{
		if (position < 0 || position > static_cast<int>(m_historySteps.size()) || position == m_historyPosition)
			return;
		// A jump never crosses a step the tab doesn't list (reference manual pp. 443-444): the mixer's undo and
		// redo refuse those, and so does the tab before it sends.
		const int from = std::min(position, m_historyPosition);
		const int to = std::max(position, m_historyPosition);
		for (int i = from; i < to; ++i)
			if (!m_historySteps.at(static_cast<size_t>(i)).at("mixer").get<bool>())
				return;
		const int steps = position - m_historyPosition;
		m_historyPosition = position; // so that a second click before the answer counts from here
		m_binding.send(steps < 0 ? "mixer.undo" : "mixer.redo", {{"steps", std::abs(steps)}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					requestHistory(); // e.g. another client changed the history meanwhile: show it as it is
			});
	}

	void Mixer::placeHistory(int to)
	{
		// While the line is dragged, the rows move across it: the first to stay done, the rest undone. The line
		// itself stays where it is in the document, so that the drag goes on.
		Rml::Element* element = m_history.get();
		Rml::Element* done = element != nullptr ? element->QuerySelector(".mixer-history-done") : nullptr;
		Rml::Element* undone = element != nullptr ? element->QuerySelector(".mixer-history-undone") : nullptr;
		if (done == nullptr || undone == nullptr)
			return;
		while (done->GetNumChildren() < to && undone->GetNumChildren() > 0)
		{
			Rml::ElementPtr row = undone->RemoveChild(undone->GetFirstChild());
			row->SetClass("done", true);
			row->SetClass("undone", false);
			done->AppendChild(std::move(row));
		}
		while (done->GetNumChildren() > to && done->GetNumChildren() > 0)
		{
			Rml::ElementPtr row = done->RemoveChild(done->GetFirstChild());
			row->SetClass("done", false);
			row->SetClass("undone", true);
			undone->InsertBefore(std::move(row), undone->GetFirstChild());
		}
	}

	void Mixer::historyDrag(const Rml::Event& event)
	{
		Rml::Element* element = m_history.get();
		Rml::Element* list = element != nullptr ? element->QuerySelector(".mixer-history-list") : nullptr;
		if (list == nullptr)
			return;
		if (event == Rml::EventId::Dragstart)
		{
			// In the list's content, so that the rows' middles stay where they are when it scrolls.
			const float scrolled = list->GetScrollTop();
			m_historyMiddles.clear();
			Rml::ElementList rows;
			list->QuerySelectorAll(rows, ".mixer-history-step");
			for (Rml::Element* row : rows)
				m_historyMiddles.push_back(row->GetAbsoluteOffset(Rml::BoxArea::Border).y +
					(row->GetBox().GetSize(Rml::BoxArea::Border).y / 2.0F) + scrolled);
			m_historyDragging = true;
			m_historyDragTo = static_cast<int>(std::count_if(
				m_historyMixer.begin(), m_historyMixer.end(), [this](int index) { return index < m_historyPosition; }));
			m_historyMouse = event.GetParameter("mouse_y", 0.0F);
		}
		else if (event == Rml::EventId::Drag && m_historyDragging)
		{
			// Past the list's top or bottom edge, the list scrolls (dragscroll), and the line follows.
			m_historyMouse = event.GetParameter("mouse_y", 0.0F);
			const float mouse = m_historyMouse + list->GetScrollTop();
			const auto to = static_cast<int>(std::count_if(
				m_historyMiddles.begin(), m_historyMiddles.end(), [mouse](float middle) { return middle < mouse; }));
			if (to != m_historyDragTo)
			{
				m_historyDragTo = to;
				placeHistory(to);
			}
		}
		else if (event == Rml::EventId::Dragend && m_historyDragging)
		{
			m_historyDragging = false;
			// The line went after the mixer parameter change it is below: everything up to that step is done.
			const int position =
				m_historyDragTo == 0 ? 0 : m_historyMixer.at(static_cast<size_t>(m_historyDragTo - 1)) + 1;
			historyJump(position);
		}
	}

	void Mixer::showHistoryButtons(bool undo, bool redo)
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		if (Rml::Element* button = root->QuerySelector("#mixer-undo"))
			setEnabled(*button, undo);
		if (Rml::Element* button = root->QuerySelector("#mixer-redo"))
			setEnabled(*button, redo);
	}

	void Mixer::requestHardwarePorts()
	{
		m_binding.send("audio.ports", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_hardwarePorts = result.value;
				for (const MixerChannel& channel : m_channels)
					if (channel.bus != nullptr)
						showChannel(channel.id);
			});
	}

	void Mixer::showHardwareRouting(Rml::Element& strip, const Json& bus)
	{
		Rml::Element* section = strip.QuerySelector("[section=directRouting]");
		if (section == nullptr || !bus.contains("directRouting"))
			return;
		const std::string state = bus.at("directRouting").dump() + m_hardwarePorts.dump();
		if (attribute(*section, "hardware-state") == state)
			return;
		std::string rml;
		const auto select =
			[](const std::string& attributes, const widgets::Options& choices, const std::string& value, bool markUsers)
		{
			std::string rml = "<select " + attributes + ">";
			for (const auto& [key, text] : choices)
				rml += "<option value=\"" + encode(key) + "\"" +
					(markUsers && !key.empty() ? " data-i18n-user=\"\"" : "") + (key == value ? " selected" : "") +
					">" + encode(text) + "</option>";
			return rml + "</select>";
		};
		widgets::Options formats{{"", m_strings.text("mixer.noDestination")}};
		for (const std::string& format : engine::formatNames())
			formats.emplace_back(format, formatLabel(format, m_strings));
		for (const Json& route : bus.at("directRouting").at("routes"))
		{
			const std::string slot = std::to_string(route.at("slot").get<int>());
			const std::string attr = "hardware-route=\"" + slot + "\" ";
			const std::string format = route.at("format").get<std::string>();
			std::vector<std::string> ports = route.at("ports").get<std::vector<std::string>>();
			if (slot == "1" && ports.empty())
				for (const Json& resolved : m_hardwarePorts.value("busses", Json::array()))
					if (resolved.at("bus") == bus.at("id"))
						for (const Json& name : resolved.at("ports"))
							ports.push_back(name.is_string() ? name.get<std::string>() : "");
			const auto parsed = engine::formatFromName(format);
			if (!parsed.has_value())
				continue;
			ports.resize(static_cast<size_t>(engine::channelCount(parsed.value())));
			rml += R"(<div class="mixer-row"><button type="toggle" class="toggle" param="directRouting.routes.)";
			rml += slot + ".active\"";
			if (route.at("active").get<bool>())
				rml += " checked";
			if (slot != "1" && route.at("ports").empty())
				rml += " disabled";
			rml += ">";
			rml += slot + "</button>";
			rml += select(attr + "hardware-format title=\"" + encode(m_strings.text("mixer.hardwareFormat")) + "\"" +
					(slot == "1" ? " disabled" : ""),
				formats, slot != "1" && route.at("ports").empty() ? "" : format, false);
			rml += "</div>";
			for (size_t c = 0; c < ports.size(); ++c)
			{
				widgets::Options choices{{"", m_strings.text("mixer.notConnected")}};
				bool found = ports[c].empty();
				for (const Json& port : m_hardwarePorts.value("outputs", Json::array()))
				{
					const std::string name = port.at("name").get<std::string>();
					if (port.at("visible").get<bool>() || name == ports[c])
						choices.emplace_back(name, port.at("showAs").get<std::string>());
					found = found || name == ports[c];
				}
				if (!found)
					choices.emplace_back(ports[c], m_strings.text("mixer.missingPort", {{"name", ports[c]}}));
				rml += "<div class=\"mixer-row\">" +
					select(attr + "hardware-port=\"" + std::to_string(c) + R"(" title=")" +
							encode(m_strings.text("mixer.hardwarePort")) + R"(")",
						choices, ports[c], true) +
					"</div>";
			}
		}
		const bool updating = std::exchange(m_updating, true);
		section->SetInnerRML(rml);
		section->SetAttribute("hardware-state", state);
		m_updating = updating;
	}

	void Mixer::changeHardwareRoute(Rml::Element& control, const Rml::Event& event)
	{
		const MixerChannel* channel = channelOf(&control);
		if (channel == nullptr || channel->bus == nullptr)
			return;
		const int slot = std::stoi(attribute(control, "hardware-route"));
		Json route = channel->bus->at("directRouting").at("routes").at(static_cast<size_t>(slot - 1));
		const auto value = event.GetParameter<Rml::String>("value", "");
		if (control.HasAttribute("hardware-format") && value.empty())
		{
			m_binding.send("bus.set",
				{{"bus", channel->id}, {"directRouting", {{"routes", {{{"slot", slot}, {"ports", Json::array()}}}}}}});
			return;
		}
		if (control.HasAttribute("hardware-format"))
			route["format"] = value;
		const auto format = engine::formatFromName(route.at("format").get<std::string>());
		if (!format.has_value())
			return;
		std::vector<std::string> ports = route.at("ports").get<std::vector<std::string>>();
		if (slot == 1 && ports.empty())
			for (const Json& bus : m_hardwarePorts.value("busses", Json::array()))
				if (bus.at("bus") == channel->id)
					for (const Json& name : bus.at("ports"))
						ports.push_back(name.is_string() ? name.get<std::string>() : "");
		ports.resize(static_cast<size_t>(engine::channelCount(format.value())));
		if (control.HasAttribute("hardware-port"))
			ports.at(static_cast<size_t>(std::stoul(attribute(control, "hardware-port")))) = value;
		route["ports"] = std::move(ports);
		m_binding.send("bus.set", {{"bus", channel->id}, {"directRouting", {{"routes", {std::move(route)}}}}});
	}

	// ponytail: reads the whole project after every change but the channels' (#1881), as the event display does.
	void Mixer::requestProject()
	{
		if (m_loading)
		{
			m_stale = true;
			return;
		}
		m_loading = true;
		m_binding.projectReads().read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				if (result.ok())
				{
					m_project = result.value;
					m_channels = mixerChannels(m_project);
					// A channel that went leaves the locks. Only here, not in show(): the view's answer, with its
					// locks, can come before the project's, with no channels or those of the project before.
					for (std::set<uint64_t>* locks : {&m_lockedLeft, &m_lockedRight})
						for (auto i = locks->begin(); i != locks->end();)
							i = std::any_of(m_channels.begin(), m_channels.end(),
									[id = *i](const MixerChannel& c) { return c.id == id; })
								? std::next(i)
								: locks->erase(i);
					m_projectRead = m_binding.handed();
					show();
				}
				if (std::exchange(m_stale, false))
					requestProject();
			});
	}

	std::function<void(const engine::Result&)> Mixer::whenAnswered(std::string what, uint64_t channel)
	{
		return
			[this, alive = std::weak_ptr<bool>(m_alive), what = std::move(what), channel](const engine::Result& result)
		{
			if (alive.expired())
				return;
			if (!result.ok())
				requestProject();
			else if (!m_binding.sending(what))
				showChannel(channel);
		};
	}

	void Mixer::requestView()
	{
		m_binding.send("mixer.get", {{"mixer", m_view}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				// A newer mixer.set still out would be undone; its answer reads the view again.
				if (!alive.expired() && result.ok() && m_viewSends == 0)
					showView(result.value);
			});
	}

	void Mixer::showView(const Json& view)
	{
		m_hidden.clear();
		for (const Json& id : view.at("hidden"))
			m_hidden.insert(id.get<uint64_t>());
		m_hiddenTypes = view.at("hiddenTypes").get<std::set<std::string>>();
		m_channelWidth = view.at("channelWidth").get<int>();
		m_sectionHeight = view.at("sectionHeight").get<int>();
		m_channelCount = view.at("channelCount").get<int>();
		m_lockedLeft = view.at("lockedLeft").get<std::set<uint64_t>>();
		m_lockedRight = view.at("lockedRight").get<std::set<uint64_t>>();
		m_linked = view.value("linked", false);
		showZoom();
		show();
	}

	void Mixer::zoom(const std::string& step)
	{
		const bool width = step.rfind("width", 0) == 0;
		int& level = width ? m_channelWidth : m_sectionHeight;
		const int next = level + (step.back() == '+' ? 1 : -1);
		if (next < 1 || next > engine::g_mixerZoomSteps)
			return;
		level = next;
		if (width)
			m_channelCount = 0; // the engine likewise
		showZoom();
		sendView({{width ? "channelWidth" : "sectionHeight", next}});
	}

	void Mixer::showZoom()
	{
		Rml::Element* strips = m_strips.get();
		if (strips == nullptr || m_kind == MixerKind::ChannelSettings)
			return;
		// The style sheets give each step its width and heights, also to the Zones tab's locked strips, which the
		// fader section carries the steps for.
		strips->SetAttribute("channel-width", m_channelWidth);
		strips->SetAttribute("section-height", m_sectionHeight);
		if (Rml::Element* section = m_faderSection.get())
		{
			section->SetAttribute("channel-width", m_channelWidth);
			section->SetAttribute("section-height", m_sectionHeight);
		}
		Rml::ElementList items;
		if (Rml::Element* root = m_root.get())
			root->QuerySelectorAll(items, ".mixer-toolbar [zoom]"); // the toolbar's
		Rml::ElementList menuItems;
		if (Rml::Element* functions = menu("mixer-functions-menu"))
			functions->QuerySelectorAll(menuItems, "[zoom]");
		items.insert(items.end(), menuItems.begin(), menuItems.end());
		for (Rml::Element* item : items)
		{
			const std::string step = attribute(*item, "zoom");
			const int level = step.rfind("width", 0) == 0 ? m_channelWidth : m_sectionHeight;
			setEnabled(*item, step.back() == '+' ? level < engine::g_mixerZoomSteps : level > 1);
		}
		fitStrips();
	}

	void Mixer::fitStrips()
	{
		Rml::Element* strips = m_strips.get();
		if (strips == nullptr || m_kind == MixerKind::ChannelSettings)
			return;
		const float width = strips->GetClientWidth();
		Rml::Element* first = nullptr;
		for (int i = 0; i < strips->GetNumChildren(); ++i)
			if (Rml::Element* strip = strips->GetChild(i); strip->IsClassSet("mixer-channel"))
			{
				first = first != nullptr ? first : strip;
				if (m_channelCount > 0)
					strip->SetProperty(Rml::PropertyId::Width,
						Rml::Property(std::floor(width / static_cast<float>(m_channelCount)), Rml::Unit::PX));
				else
					strip->RemoveProperty(Rml::PropertyId::Width);
			}
		int count = m_channelCount;
		if (const float each = first != nullptr ? first->GetBox().GetSize(Rml::BoxArea::Border).x : 0.0F;
			count == 0 && each > 0.0F)
			count = static_cast<int>(width / each);
		if (Rml::Element* field = m_root ? m_root->QuerySelector("#mixer-channel-count") : nullptr;
			field != nullptr && field->GetAttribute<int>("value", -1) != count)
			field->SetAttribute("value", count);
		if (m_actions.link)
			m_actions.link->update(); // a new strip width or section width moves where the next window starts
	}

	Rml::Element* Mixer::menu(const std::string& id) const
	{
		for (const Rml::ObserverPtr<Rml::Element>& each : m_menus)
			if (each && each->GetId() == id)
				return each.get();
		return nullptr;
	}

	namespace
	{
		// An audio channel or an output bus: the strips with a Direct Routing section.
		bool hasDirectRouting(const MixerChannel& channel)
		{
			if (channel.channel != nullptr)
				return channel.channel->at("format") != "none" && channel.type != "vca";
			return channel.bus != nullptr && channel.bus->contains("directRouting");
		}
	}

	std::vector<uint64_t> Mixer::settingsChannels() const
	{
		// MIDI and VCA channels and busses have no settings to copy or paste, which the engine refuses.
		std::vector<uint64_t> ids;
		for (const MixerChannel& channel : m_channels)
			if ((m_kind == MixerKind::ChannelSettings ? m_stripOf.count(channel.id) != 0
													  : m_selected.count(channel.id) != 0) &&
				channel.channel != nullptr && channel.channel->at("format") != "none" && channel.type != "vca")
				ids.push_back(channel.id);
		return ids;
	}

	void Mixer::showFunctions()
	{
		Rml::Element* functions =
			menu(m_kind == MixerKind::ChannelSettings ? "settings-functions-menu" : "mixer-functions-menu");
		const bool any = !settingsChannels().empty();
		for (const char* function : {"copy", "paste", "saveChannels", "loadChannels"})
			if (Rml::Element* item = functions != nullptr
					? functions->QuerySelector(std::string("menuitem[function=") + function + "]")
					: nullptr)
				setEnabled(*item, any);
		// Direct Routing: Summing Mode (p. 462): enabled for selected channels and busses with direct routing, checked
		// while all of them sum.
		if (Rml::Element* item =
				functions != nullptr ? functions->QuerySelector("menuitem[function=summing]") : nullptr)
		{
			bool some = false;
			bool all = true;
			for (const MixerChannel& channel : m_channels)
				if (m_selected.count(channel.id) != 0 && hasDirectRouting(channel))
				{
					const Json& json = channel.channel != nullptr ? *channel.channel : *channel.bus;
					some = true;
					all = all && json.value("directRouting", Json::object()).value("summing", false);
				}
			setEnabled(*item, some);
			setChecked(*item, some && all);
		}
		// Control Room Cue Channels (reference manual p. 462): the submenu of cue channels, as the project and the
		// control room have them now.
		showCueChannels();
		// Link Mixer Windows (reference manual p. 462), checked while its mixer is linked.
		if (Rml::Element* item =
				functions != nullptr ? functions->QuerySelector("menuitem[function=linkMixers]") : nullptr)
			setChecked(*item, m_linked);
	}

	// The value dialog of the Control Room Cue Channels submenu (reference manual p. 462): the cue-value.rml <dialog>
	// document next to this mixer's document, opened with the cue channel's number and the field to set (level or
	// clickPan), shown as the app's openDialog shows its dialogs. Its Lua sends controlRoom.setChannel on OK.
	void Mixer::openCueValue(int slot, const std::string& field)
	{
		if (m_cueValueDialog || !m_root || m_root->GetContext() == nullptr)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("cue-value.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_cueValueDialog = dialog->GetObserverPtr();
		dialog->SetAttribute("mode", "channel");
		dialog->SetAttribute("number", std::to_string(slot));
		dialog->SetAttribute("field", field);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	// Fills the Functions menu's Control Room Cue Channels submenu (reference manual p. 462): for every cue mix of
	// the project, a submenu that switches its cue channel on or off and sets its level or its click's pan.
	void Mixer::showCueChannels()
	{
		Rml::Element* functions = menu("mixer-functions-menu");
		Rml::Element* cues = functions != nullptr ? functions->QuerySelector("#mixer-cue-channels-menu") : nullptr;
		if (cues == nullptr)
			return;
		std::string rml;
		const Json& roomCues = m_room.value("cues", Json::object());
		if (const auto found = m_project.find("cueMixes"); found != m_project.end())
			for (const Json& cue : *found)
			{
				const int slot = cue.at("slot").get<int>();
				const Json& channel = roomCues.value(std::to_string(slot), Json::object());
				const std::string number = std::to_string(slot);
				rml += R"(<menuitem id="mixer-cue-)";
				rml += number;
				rml += R"(" submenu="cue"><span data-i18n-user="">)";
				rml += encode(cue.at("name").get<std::string>());
				rml += R"(</span><menu><menuitem type="toggle" cue-on=")";
				rml += number;
				rml += R"(")";
				rml += channel.value("on", true) ? R"( checked="")" : "";
				rml += R"(>)";
				rml += encode(m_strings.text("mixer.activateCue"));
				rml += R"(</menuitem><menuitem cue-level=")";
				rml += number;
				rml += R"(">)";
				rml += encode(m_strings.text("mixer.cueLevel"));
				rml += R"(</menuitem><menuitem cue-click-pan=")";
				rml += number;
				rml += R"(">)";
				rml += encode(m_strings.text("mixer.cueClickPan"));
				rml += R"(</menuitem></menu></menuitem>)";
			}
		if (rml != m_cueMenuRml)
			cues->SetInnerRML(m_cueMenuRml = std::move(rml));
		// After Fader Listen Mode (pp. 461-462): checked while the control room listens after the fader and panner.
		if (Rml::Element* listen = functions->QuerySelector("menuitem[function=listenAfterFader]"))
			setChecked(*listen, m_room.value("listenMode", std::string("afl")) == "afl");
	}

	void Mixer::show()
	{
		const Rml::Element* strips = m_strips.get();
		if (strips == nullptr)
			return;
		std::vector<const MixerChannel*> shown;
		std::vector<uint64_t> ids;
		std::vector<int> sides; // each shown channel's place: 0 in the scrolled part, 1 or 2 locked left or right
		const bool settings = m_kind == MixerKind::ChannelSettings;
		// A channel the Zones tab locked to either side of the fader section is always shown (reference manual
		// p. 443), also while hidden or of a filtered type.
		const auto locked = [this](uint64_t id) { return m_lockedLeft.count(id) != 0 || m_lockedRight.count(id) != 0; };
		for (const MixerChannel& channel : m_channels)
			if (settings
					? channel.track == m_track && m_track != 0
					: locked(channel.id) || (m_hidden.count(channel.id) == 0 && m_hiddenTypes.count(channel.type) == 0))
			{
				shown.push_back(&channel);
				ids.push_back(channel.id);
				int side = 0;
				if (m_lockedLeft.count(channel.id) != 0)
					side = 1;
				else if (m_lockedRight.count(channel.id) != 0)
					side = 2;
				sides.push_back(side);
			}
		if (ids != m_shown || sides != m_shownSides)
		{
			m_shown = ids;
			m_shownSides = sides;
			buildStrips(shown);
		}
		settleClicks();
		for (const MixerChannel* channel : shown)
			updateStrip(*m_stripOf.at(channel->id), *channel);
		// A channel that went leaves the selection; the strips show which are selected.
		for (auto i = m_selected.begin(); i != m_selected.end();)
		{
			if (std::none_of(
					m_channels.begin(), m_channels.end(), [id = *i](const MixerChannel& c) { return c.id == id; }))
				i = m_selected.erase(i);
			else
				++i;
		}
		showSelection();
		if (!m_awaited.empty())
			selectTracks(std::vector<uint64_t>(m_awaited));
		showOverview();
		showBridge();
		if (settings)
			showSettingsToolbar();

		// Every strip has the display line while the project has a link group (reference manual p. 458).
		m_strips->SetClass("link-groups", !m_project.value("linkGroups", Json::array()).empty());
		if (Rml::Element* section = m_faderSection.get())
			section->SetClass("link-groups", !m_project.value("linkGroups", Json::array()).empty());
		if (Rml::Element* filter = m_filter.get())
			filter->SetClass("checked", !m_hiddenTypes.empty()); // the button shows that a type is hidden
		showStates();
		if (Rml::Element* menu = m_menus.front().get())
			for (const auto& [type, label] : g_types)
				if (Rml::Element* item = menu->QuerySelector(std::string("[channel-type=") + type + "]"))
					setChecked(*item, m_hiddenTypes.count(type) == 0);
		showVisibilityList();
		showZonesList();
		scrollToRevealed();
		showLatencies();
		requestLatencies();
		if (m_kind == MixerKind::Window && m_actions.link)
			m_actions.link->update(); // the linked windows continue one another (reference manual p. 462)
		// The Quick Controls section's slots and assignment lists of the shown tracks (reference manual p. 495).
		requestQuickControls();
		if (Rml::Context* context = strips->GetContext())
			context->RequestNextUpdate(0);
	}

	void Mixer::showStates()
	{
		// The Deactivate All buttons light up while any channel has their state.
		for (const StateButton& each : g_states)
		{
			Rml::Element* button = m_root.get() != nullptr
				? m_root.get()->QuerySelector(std::string(".mixer-toolbar button[deactivate=") + each.state + "]")
				: nullptr;
			if (button == nullptr)
				continue;
			button->SetClass("checked", anyChannelHas(m_project, each.state));
		}
		for (const AutomationSwitch& each : g_automationSwitches)
			if (Rml::Element* button = m_root.get() != nullptr
					? m_root.get()->QuerySelector(
						  std::string(".mixer-toolbar button[automation-all=") + each.what + "]")
					: nullptr)
				button->SetClass("checked", anyAutomation(m_project, each.what));
	}

	void Mixer::showChannel(uint64_t id)
	{
		// What depends on one channel's JSON: its strip, the Deactivate All buttons and Go to Output; the other strips
		// take only names and types from it, which are the tracks' (mixerChannels).
		settleClicks();
		const auto strip = m_stripOf.find(id);
		const auto channel = std::find_if(
			m_channels.begin(), m_channels.end(), [id](const MixerChannel& each) { return each.id == id; });
		if (strip != m_stripOf.end() && channel != m_channels.end())
			updateStrip(*strip->second, *channel);
		showOverview();
		showBridge();
		showStates();
		if (m_kind == MixerKind::ChannelSettings)
			showSettingsToolbar();
		if (const Rml::Element* strips = m_strips.get(); strips != nullptr && strips->GetContext() != nullptr)
			strips->GetContext()->RequestNextUpdate(0);
	}

	void Mixer::settleClicks()
	{
		for (auto click = m_pendingClicks.begin(); click != m_pendingClicks.end();)
			click = pendingClick(click->first.first, click->first.second) == nullptr ? m_pendingClicks.erase(click)
																					 : std::next(click);
	}

	std::function<void(const engine::Result&)> Mixer::showClick(
		Rml::Element& button, uint64_t channel, const std::string& control, bool checked, bool defeated)
	{
		button.SetClass("checked", checked);
		if (control == "solo")
			button.SetClass("defeated", defeated);
		PendingClick& pending = m_pendingClicks[{channel, control}];
		++pending.out;
		pending.checked = checked;
		pending.defeated = defeated;
		return [this, alive = std::weak_ptr<bool>(m_alive), key = std::make_pair(channel, control)](
				   const engine::Result& result)
		{
			if (alive.expired())
				return;
			const auto found = m_pendingClicks.find(key); // gone if another project came meanwhile
			if (found != m_pendingClicks.end())
			{
				// The engine answers in the order the commands came, so a project read or channel change handed on
				// after this answer has what the engine made of the click (pendingClick()).
				--found->second.out;
				found->second.answered = m_binding.handed();
			}
			if (result.ok())
				return;
			logging::warning("The mixer's {} on channel {} failed: {}", key.second, key.first, result.error);
			// A refused command changed nothing, so no read follows it: the engine's state again, or what a later click
			// of the same switch sent.
			if (found != m_pendingClicks.end() && found->second.out <= 0)
				m_pendingClicks.erase(found);
			showChannel(key.first);
		};
	}

	const Mixer::PendingClick* Mixer::pendingClick(uint64_t channel, const std::string& control) const
	{
		const auto found = m_pendingClicks.find({channel, control});
		if (found == m_pendingClicks.end())
			return nullptr;
		if (found->second.out <= 0 && m_projectRead > found->second.answered)
			return nullptr;
		return &found->second;
	}

	const MixerChannel* Mixer::channelOfTrack(uint64_t track) const
	{
		const auto found = std::find_if(m_channels.begin(), m_channels.end(),
			[track](const MixerChannel& channel) { return channel.track == track; });
		return found != m_channels.end() ? &*found : nullptr;
	}

	void Mixer::requestQuickControls(bool parameters)
	{
		// The section shows the slots of the tracks whose strips show. While it is hidden, there is nothing to read.
		if (!m_quickControlsVisible)
			return;
		std::set<uint64_t> tracks;
		for (const uint64_t id : m_shown)
			for (const MixerChannel& channel : m_channels)
				if (channel.id == id && channel.track != 0 && channel.channel != nullptr)
					tracks.insert(channel.track);
		// Tracks that no longer show go, with the parameters they offered.
		for (auto it = m_quickControls.begin(); it != m_quickControls.end();)
		{
			if (tracks.count(it->first) == 0)
			{
				m_quickParameters.erase(it->first);
				it = m_quickControls.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (auto it = m_quickParameters.begin(); it != m_quickParameters.end();)
		{
			if (tracks.count(it->first) == 0)
			{
				it = m_quickParameters.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (const uint64_t track : tracks)
			requestQuickControl(track, parameters);
	}

	void Mixer::requestQuickControl(uint64_t track, bool parameters)
	{
		if (!m_quickControlsVisible)
			return;
		const MixerChannel* channel = channelOfTrack(track);
		if (channel == nullptr || channel->channel == nullptr)
			return;
		m_binding.sendQuietly("quickControl.list", {{"track", track}},
			[this, alive = std::weak_ptr<bool>(m_alive), track](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_quickControls[track] = result.value.at("quickControls");
				showQuickControls(track);
			});
		if (parameters || m_quickParameters.count(track) == 0)
			m_binding.sendQuietly("parameter.list", {{"channel", channel->id}},
				[this, alive = std::weak_ptr<bool>(m_alive), track](const engine::Result& result)
				{
					if (alive.expired() || !result.ok())
						return;
					m_quickParameters[track] = result.value.at("parameters");
					showQuickControls(track);
				});
	}

	void Mixer::showQuickControls()
	{
		for (const auto& entry : m_quickControls)
			showQuickControls(entry.first);
	}

	void Mixer::showQuickControls(uint64_t track)
	{
		if (!m_quickControlsVisible)
			return;
		const MixerChannel* channel = channelOfTrack(track);
		const auto strip = channel != nullptr ? m_stripOf.find(channel->id) : m_stripOf.end();
		if (channel == nullptr || strip == m_stripOf.end() || strip->second == nullptr)
			return;
		Rml::Element& root = *strip->second;
		const auto listed = m_quickControls.find(track);
		const Json slots = listed != m_quickControls.end() ? listed->second : Json::array();
		// The parameters a slot can be assigned: No Parameter, then the track's channel's, by the targets
		// quickControl.assign takes.
		const std::string noParameter = m_strings.text("quickControls.noParameter");
		widgets::Options assignments{{"", noParameter}};
		if (const auto parameters = m_quickParameters.find(track); parameters != m_quickParameters.end())
			for (const Json& parameter : parameters->second)
				assignments.emplace_back(parameter.at("target").dump(), parameter.at("name").get<std::string>());
		m_updating = true; // filling a drop-down list sends a change
		for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
		{
			const std::string number = std::to_string(slot);
			const Json item = m_binding.playingSlot(slot < slots.size() ? slots.at(slot) : Json::object());
			const Json target = item.value("target", Json());
			// A slot another track's parameter went into shows with that track's name: the track's own list doesn't
			// have the parameter (reference manual p. 1012).
			widgets::Options choices = assignments;
			if (target.is_object() && target.contains("track"))
			{
				const Json tracks = m_project.value("tracks", Json::array());
				const Json* other = nullptr;
				for (const Json& each : tracks)
					if (each.value("id", Json()) == target.at("track"))
						other = &each;
				const std::string trackName =
					other != nullptr ? other->value("name", std::string()) : m_strings.text("mixer.removedTrack");
				choices.emplace_back(target.dump(),
					m_strings.text("mixer.trackParameter",
						{{"track", trackName}, {"parameter", item.value("name", noParameter)}}));
			}
			if (Rml::Element* select = root.QuerySelector("select[control=quickControl-" + number + "]"))
			{
				widgets::fill(*select, choices, target.is_null() ? "" : target.dump());
				widgets::markUserOptions(*select);
			}
			// The value: a drop-down list for a stepped parameter with options, a value field for the others, none
			// for an empty slot. Rebuilt only when its RML changes, so that a field being edited stays.
			std::string rml;
			if (!target.is_null() && item.contains("name"))
			{
				const std::string label = Rml::StringUtilities::EncodeRml(item.at("name").get<std::string>());
				const std::string name = "quickControl-" + number + "-value";
				if (!item.at("options").empty())
				{
					rml = R"(<select control=")";
					rml += name;
					rml += R"(" title=")";
					rml += label;
					rml += R"(">)";
					for (const Json& option : item.at("options"))
					{
						const std::string text = Rml::StringUtilities::EncodeRml(option.get<std::string>());
						rml += R"(<option value=")";
						rml += text;
						rml += item.at("text") == option ? R"(" selected="">)" : R"(">)";
						rml += text;
						rml += "</option>";
					}
					rml += "</select>";
				}
				else
				{
					const double minimum = item.at("minimum").get<double>();
					const double maximum = item.at("maximum").get<double>();
					const bool stepped = item.at("stepped") == true;
					rml = R"(<valuefield control=")";
					rml += name;
					rml += R"(" min=")";
					rml += widgets::format(static_cast<float>(minimum));
					rml += R"(" max=")";
					rml += widgets::format(static_cast<float>(maximum));
					rml += R"(" default=")";
					rml += widgets::format(static_cast<float>(item.at("default").get<double>()));
					rml += R"(" step=")";
					rml += widgets::format(
						static_cast<float>(stepped ? 1.0 : std::max((maximum - minimum) / 100.0, 0.01)));
					rml += R"(" decimals=")";
					rml += stepped ? "0" : "2";
					rml += R"(" unit=")";
					rml += Rml::StringUtilities::EncodeRml(item.at("unit").get<std::string>());
					rml += R"(" title=")";
					rml += label;
					rml += R"("/>)";
				}
			}
			if (Rml::Element* holder =
					root.QuerySelector(".mixer-quick-control[slot=" + number + "] .quick-control-value"))
			{
				if (holder->GetAttribute<Rml::String>("value-rml", "") != rml)
				{
					holder->SetAttribute("value-rml", rml);
					holder->SetInnerRML(rml);
				}
				if (Rml::Element* value = root.QuerySelector("[control=quickControl-" + number + "-value]");
					value != nullptr && value->GetTagName() == "valuefield")
				{
					const std::string what = stepKey(m_stepOwner, channel->id, "quickControl-" + number + "-value");
					if (!m_binding.sending(what))
					{
						const std::string text = widgets::format(static_cast<float>(item.value("value", 0.0)));
						if (attribute(*value, "value") != text)
							value->SetAttribute("value", text);
					}
				}
			}
		}
		m_updating = false;
	}

	bool Mixer::quickControlShows(uint64_t track, uint64_t channel) const
	{
		const auto slots = m_quickControls.find(track);
		if (slots == m_quickControls.end())
			return false;
		const MixerChannel* own = channelOfTrack(track);
		return std::any_of(slots->second.begin(), slots->second.end(),
			[&](const Json& slot)
			{
				const Json target = slot.value("target", Json());
				if (!target.is_object())
					return false;
				if (target.contains("track") && target.at("track").is_number_integer())
				{
					const MixerChannel* other = channelOfTrack(target.at("track").get<uint64_t>());
					return other != nullptr && other->id == channel;
				}
				return own != nullptr && own->id == channel;
			});
	}

	void Mixer::changeQuickControl(Rml::Element& control, Rml::Event& event)
	{
		// "quickControl-N" assigns a parameter to the slot, "quickControl-N-value" changes its value.
		const MixerChannel* channel = channelOf(&control);
		if (channel == nullptr || channel->track == 0)
			return;
		const std::string name = attribute(control, "control");
		const std::string prefix = "quickControl-";
		const std::string rest = name.substr(prefix.size()); // "N" or "N-value"
		const size_t dash = rest.find('-');
		const bool isValue = dash != std::string::npos && rest.substr(dash + 1) == "value";
		const int slot = std::stoi(dash == std::string::npos ? rest : rest.substr(0, dash));
		const auto listed = m_quickControls.find(channel->track);
		const Json slots = listed != m_quickControls.end() ? listed->second : Json::array();
		const Json current = static_cast<size_t>(slot) < slots.size() ? slots.at(slot) : Json::object();
		if (!isValue)
		{
			// The assignment: the target as its option's value, or none for No Parameter.
			const auto chosen = event.GetParameter<Rml::String>("value", "");
			Json target = Json();
			if (!chosen.empty())
			{
				try
				{
					target = Json::parse(chosen);
				}
				catch (const std::exception&)
				{
					return;
				}
				if (!target.is_object())
					return;
			}
			if (current.value("target", Json()) == target)
				return;
			const uint64_t track = channel->track;
			m_binding.send("quickControl.assign", {{"track", track}, {"slot", slot}, {"target", target}},
				[this, alive = std::weak_ptr<bool>(m_alive), track](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (!result.ok())
						requestProject();
					else
						requestQuickControl(track, false);
				});
			return;
		}
		// The value: an option's name as text for a stepped parameter with options, a number for the others.
		Json steps = quickControlStep(current,
			control.GetTagName() == "select" ? Json(event.GetParameter<Rml::String>("value", ""))
											 : Json(event.GetParameter<float>("value", 0.0F)));
		if (steps.empty())
			return;
		// A drag, wheel turns or a held arrow key on the value: one undo step.
		const int gesture = event.GetParameter<int>("gesture", 0);
		const std::string what = stepKey(m_stepOwner, channel->id, name);
		const uint64_t track = channel->track;
		m_binding.sendStep(gesture, what, m_strings.text("undo.changeQuickControl"), std::move(steps),
			[this, alive = std::weak_ptr<bool>(m_alive), track, what](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					requestProject();
				else if (!m_binding.sending(what))
					requestQuickControl(track, false);
			});
	}

	void Mixer::showAutomatedQuickControls(uint64_t track)
	{
		// The automation tracks of the slots' parameters that have automation, and volume's always (pp. 1012-1013).
		const auto listed = m_quickControls.find(track);
		if (listed == m_quickControls.end() || !m_actions.showAutomation)
			return;
		const Json automation = m_project.value("automation", Json::array());
		std::map<uint64_t, std::vector<Json>> shown;
		std::vector<std::pair<uint64_t, Json>> seen;
		for (const Json& slot : listed->second)
		{
			Json target = slot.value("target", Json());
			if (!target.is_object() || !slot.contains("name"))
				continue;
			uint64_t laneTrack = track;
			if (target.contains("track")) // another track's parameter (p. 1012) is on its lane there
			{
				laneTrack = target.at("track").get<uint64_t>();
				target.erase("track");
			}
			if (std::any_of(seen.begin(), seen.end(),
					[&](const auto& other) { return other.first == laneTrack && other.second == target; }))
				continue;
			seen.emplace_back(laneTrack, target);
			const Json* lane = nullptr;
			for (const Json& each : automation)
				if (each.at("track") == laneTrack && each.at("target") == target)
				{
					lane = &each;
					break;
				}
			if (target.at("type") == "volume" || (lane != nullptr && !lane->at("points").empty()))
				shown[laneTrack].push_back(target);
		}
		for (const auto& [laneTrack, targets] : shown)
			m_actions.showAutomation(laneTrack, targets);
	}

	void Mixer::showQuickControlsView()
	{
		const std::string name = m_quickControlsView == QuickControlsView::Combined ? "combined" : "separate";
		if (Rml::Element* menu = this->menu("mixer-quickcontrols-menu"))
		{
			Rml::ElementList items;
			menu->QuerySelectorAll(items, "[quick-controls-view]");
			for (Rml::Element* item : items)
				setChecked(*item, attribute(*item, "quick-controls-view") == name);
		}
		Rml::ElementList sections;
		if (m_faderSection)
			m_faderSection->QuerySelectorAll(sections, ".mixer-quick-controls");
		for (Rml::Element* section : sections)
			section->SetClass("combined", m_quickControlsView == QuickControlsView::Combined);
		if (const Rml::Element* strips = m_strips.get(); strips != nullptr && strips->GetContext() != nullptr)
			strips->GetContext()->RequestNextUpdate(0);
	}

	std::string Mixer::stripSections(const MixerChannel& channel, std::map<std::string, std::string>& contents) const
	{
		const bool audio = channel.channel != nullptr && channel.channel->at("format") != "none";
		return sectionsRml(m_strings, audio || channel.bus != nullptr, m_kind == MixerKind::ChannelSettings, audio,
			m_kind != MixerKind::LowerZone, m_strings.text("inserts.title"),
			audio || hasInserts(channel.bus) ? R"(<div class="mixer-inserts-header">)" +
					encode(m_strings.text("inserts.title")) + "</div>" + m_insertRack->rowsRml()
											 : std::string(),
			contents);
	}

	bool Mixer::sectionsWait() const
	{
		return std::any_of(m_unfilled.begin(), m_unfilled.end(),
			[this](const auto& each)
			{
				const auto strip = m_stripOf.find(each.first);
				for (int i = 0; strip != m_stripOf.end() && i < strip->second->GetNumChildren(); ++i)
					if (const Rml::Element* section = strip->second->GetChild(i);
						!section->IsClassSet("hidden") && each.second.count(attribute(*section, "section")) != 0)
						return true;
				return false;
			});
	}

	void Mixer::fillSections(Rml::Element& strip, const MixerChannel& channel)
	{
		const auto unfilled = m_unfilled.find(channel.id);
		if (unfilled == m_unfilled.end())
			return;
		std::map<std::string, std::string> contents;
		for (int i = 0; i < strip.GetNumChildren(); ++i)
		{
			Rml::Element* section = strip.GetChild(i);
			const std::string id = attribute(*section, "section");
			if (section->IsClassSet("hidden") || unfilled->second.count(id) == 0)
				continue;
			if (contents.empty())
				stripSections(channel, contents);
			section->SetInnerRML(contents[id]);
			localize(*section, m_strings);
			unfilled->second.erase(id);
			if (Rml::Element* header = section->QuerySelector(".mixer-strip-header"))
				m_insertRack->setStripPresets(*header, channel.id); // pp. 488-489
			// Value controls suppress inherited context menus; each send control uses its slot's menu explicitly.
			const char* menu = nullptr;
			if (id == "sends")
				menu = "mixer-send-slot-menu";
			else if (id == "directRouting")
				menu = "mixer-direct-routing-menu";
			Rml::ElementList controls;
			if (menu != nullptr)
				section->QuerySelectorAll(controls, "[param]");
			for (Rml::Element* control : controls)
				control->SetAttribute("contextmenu", menu);
			addModulatorMenus(*section, channel);
		}
	}

	void Mixer::addModulatorMenus(Rml::Element& within, const MixerChannel& channel)
	{
		if (channel.channel == nullptr || channel.channel->at("format") == "none")
			return;
		Rml::ElementList controls;
		within.QuerySelectorAll(controls, "[param], fader");
		for (Rml::Element* control : controls)
			if (!control->HasAttribute("contextmenu") &&
				!modulationTarget(control->GetTagName() == "fader" ? "volume" : attribute(*control, "param")).is_null())
				control->SetAttribute("contextmenu", "mixer-parameter-menu");
	}

	void Mixer::buildStrips(const std::vector<const MixerChannel*>& strips)
	{
		leaveNotes();
		Rml::Element& scrolled = *m_strips.get();
		Rml::Element* zones[2] = {m_zoneLeft.get(), m_zoneRight.get()};
		const Rml::Element* line = m_dropLine.get(); // the drop line stays
		for (Rml::Element* zone : zones)
			if (zone != nullptr)
				while (zone->GetNumChildren() > 0)
					zone->RemoveChild(zone->GetFirstChild());
		for (int i = scrolled.GetNumChildren() - 1; i >= 0; --i)
			if (Rml::Element* child = scrolled.GetChild(i); child != line)
				scrolled.RemoveChild(child);
		m_stripOf.clear();
		m_unfilled.clear();
		m_metered->clear();
		Rml::ElementDocument* document = scrolled.GetOwnerDocument();
		const auto t = [this](const char* id) { return encode(m_strings.text(id)); };
		for (const MixerChannel* channel : strips)
		{
			const bool audio = channel->channel != nullptr && channel->channel->at("format") != "none";
			const bool vca = channel->type == "vca"; // a fader and buttons (reference manual p. 515)
			// The display line opens its menu, and a double click types its group's name (p. 459). The strip's top row
			// has the name and, on an audio or instrument track, Freeze Channel (reference manual pp. 220, 991-993),
			// lit while the track is frozen.
			std::string rml = R"(<div class="mixer-top"><textdisplay class="mixer-channel-name" data-i18n-user=""/>)";
			if (channel->channel != nullptr && (channel->type == "audio" || channel->type == "instrument"))
				rml +=
					R"(<button class="toggle freeze" control="freeze" data-i18n-help="help.trackControl.freeze" title=")" +
					t("mixer.freeze") + R"(">)" + t("mixer.freezeShort") + "</button>";
			rml += R"(</div><textdisplay class="mixer-link" data-i18n-user="")";
			if (channel->channel != nullptr)
				rml += R"( menu="mixer-link-menu" title=")" + t("mixer.linkMenuTip") + R"(")";
			rml += R"(/><div class="mixer-picture" section="picture" data-i18n-help="help.mixer.picture" label=")" +
				t("mixer.section.picture") + R"(" default="hidden"/>)";
			// The Routing section, only in the mixers (reference manual p. 471): an audio track's input bus, and where
			// the channel plays.
			if (m_kind != MixerKind::ChannelSettings)
				rml +=
					R"(<div class="mixer-section mixer-routing" section="routing" data-i18n-help="help.mixer.routing" label=")" +
					t("mixer.section.routing") + R"(" default="hidden">)" +
					(channel->type == "audio" ? R"(<div class="mixer-row"><select param="input" title=")" +
								t("mixer.inputRouting") + R"("/></div>)"
											  : std::string()) +
					(channel->channel != nullptr && !vca ? R"(<div class="mixer-row"><select param="output" title=")" +
								t("mixer.outputRouting") + R"("/></div>)"
														 : std::string()) +
					"</div>";
			std::map<std::string, std::string> contents;
			rml += stripSections(*channel, contents);
			std::set<std::string>& unfilled = m_unfilled[channel->id];
			for (const auto& [section, controls] : contents)
				unfilled.insert(section);
			// The Device Panel section (reference manual p. 1116): the panels of the MIDI device that the channel
			// names.
			if (m_kind != MixerKind::ChannelSettings)
				rml += R"(<div class="mixer-section mixer-device-panel" section="devicePanel" label=")" +
					encode(m_strings.text("devicePanel.title")) + R"(" default="hidden"/>)";
			// The Quick Controls section of a track's channel (reference manual p. 495); busses have none.
			if (m_kind != MixerKind::ChannelSettings && channel->track != 0)
				rml += quickControlsRml(m_strings);
			rml += R"(<div class="mixer-notes" section="notes" data-i18n-help="help.mixer.notes" label=")" +
				t("mixer.section.notes") + R"(" default="hidden">)";
			if (channel->channel != nullptr)
				rml += R"(<textarea class="mixer-notes-field" data-i18n-user="" rows="4"/>)";
			rml += R"(</div><div class="mixer-fader" section="fader" data-i18n-help="help.mixer.fader" label=")" +
				t("mixer.section.fader") + R"(">)";
			// The panner (reference manual p. 465): pan bypass, and the pan control or, while the strip is .combined,
			// the combined panner's left and right controls.
			if (channel->type == "midi") // MIDI pan, CC 10
				rml +=
					R"(<div class="mixer-panner"><knob class="mixer-pan" param="midiPan" data-i18n-help="help.trackControl.pan" title=")" +
					t("mixer.pan") + R"(" unit="pan" min="0" max="127" default="64" step="1"/></div>)";
			if (audio)
			{
				// The panner's miniature view at the top of the fader section (reference manual p. 820), while the
				// strip is .surround: the room from the top, with the speaker buttons around it. A double click opens
				// the panner's window (p. 815).
				rml += R"(<panner class="mixer-panner-view"/>)";
				const std::string pannerMenu =
					channel->channel->at("format") == "stereo" ? R"( contextmenu="mixer-panner-menu")" : "";
				rml += R"(<div class="mixer-panner"><button type="toggle" class="toggle" param="panBypass" title=")" +
					t("mixer.panBypass") + R"(">)" + t("mixer.panBypassShort") +
					R"(</button><knob class="mixer-pan" param="pan" data-i18n-help="help.trackControl.pan" title=")" +
					t("mixer.pan") + R"(" unit="pan" min="-1" max="1" default="0" step="0.01")";
				rml += pannerMenu;
				rml += R"(/>)"
					   R"(<knob class="mixer-pan mixer-pan-side" param="panLeft" title=")" +
					t("mixer.panLeft") + R"(" unit="pan" min="-1" max="1" default="-1" step="0.01")";
				rml += pannerMenu;
				rml += R"(/>)"
					   R"(<knob class="mixer-pan mixer-pan-side" param="panRight" title=")" +
					t("mixer.panRight") + R"(" unit="pan" min="-1" max="1" default="1" step="0.01")";
				rml += pannerMenu;
				// The surround panner's position from the rear to the front, beside the pan, while the strip is
				// .surround.
				rml += R"(/><knob class="mixer-pan mixer-pan-front" param="surround.front" title=")" +
					t("mixer.rearFrontPan") + R"(" min="-1" max="1" default="1" step="0.01"/></div>)";
			}
			if (vca) // instead of the panner, the link group it controls, and its pop-up menu (p. 516)
				rml += R"(<div class="mixer-row mixer-vca"><select class="mixer-vca-group" title=")" +
					t("mixer.vcaGroupTip") +
					R"("></select><button class="mixer-vca-menu icon-only" )"
					R"(menu="mixer-link-menu" title=")" +
					t("mixer.vcaMenuTip") + R"("><svg class="icon" src="../icons/general-menu.svg"/></button></div>)";
			if (channel->channel != nullptr)
			{
				rml +=
					R"(<div class="mixer-buttons"><button class="toggle mute" control="mute" data-i18n-help="help.trackControl.mute" title=")" +
					t("mixer.mute") + R"(">)" + t("toolbar.muteShort") +
					R"(</button><button class="toggle solo" control="solo" data-i18n-help="help.trackControl.solo" title=")" +
					t("mixer.solo") + R"(">)" + t("toolbar.soloShort") + "</button>";
				if (audio || vca)
					rml +=
						R"(<button class="toggle listen" control="listen" data-i18n-help="help.trackControl.listen" title=")" +
						t("mixer.listen") + R"(">)" + t("toolbar.listenShort") + "</button>";
				// Channel Configuration (reference manual p. 209): the audio, group and effect channels.
				if (channel->type == "audio" || channel->type == "group" || channel->type == "effect")
					rml += R"(<button class="toggle channel-configuration" control="channelConfiguration" )"
						   R"(data-i18n-help="help.trackControl.channelConfiguration" title=")" +
						t("mixer.channelConfiguration") + R"(">2</button>)";
				rml += "</div>";
			}
			if (channel->track != 0 || channel->bus != nullptr)
			{
				// An input or output bus has Read and Write for its section parameters' lanes, no trim (#2339).
				rml += R"(<div class="mixer-automation">)"
					   R"(<button class="toggle read" control="read" data-i18n-help="help.trackControl.read" title=")" +
					t("automation.read") +
					R"("><svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
					R"(<button class="toggle write" control="write" data-i18n-help="help.trackControl.write" title=")" +
					t("automation.write") +
					R"("><svg class="icon" src="../icons/track-write-automation.svg"/></button>)";
				if (channel->bus == nullptr)
					rml += R"(<button class="toggle trim)" + std::string(m_showTrimAutomation ? "" : " hidden") +
						R"(" control="trim" data-i18n-help="help.trackControl.trim" title=")" + t("automation.trim") +
						R"("><svg class="icon" src="../icons/track-trim-automation.svg"/></button>)";
				rml += "</div>";
			}
			// Edit Channel Settings (reference manual p. 500).
			if (channel->channel != nullptr && m_kind != MixerKind::ChannelSettings && m_actions.editChannel)
				rml += R"(<button class="mixer-edit" edit="" title=")" + t("mixer.editChannelTip") + R"(">)" +
					t("mixer.editChannelShort") + "</button>";
			// The fader with its marks, on the volume scale (widgets::volumePosition), and the meter of an audio or
			// MIDI channel, of a VCA fader's channels summed (p. 516) or of an input or output bus, whose bars come
			// once the engine measured it (showMeters). MIDI channels have no fader; a bus has one (p. 440) and a
			// clipping indicator over its meter (p. 468).
			const bool midi = channel->type == "midi";
			const bool bus = channel->channel == nullptr;
			if (audio || vca || midi || bus)
			{
				rml += std::string(bus ? R"(<div class="mixer-clip" title=")" + t("mixer.clipping") + R"(" />)" : "") +
					R"(<div class="mixer-level">)";
				if (!midi)
					rml += R"(<div class="mixer-fader-scale">)" + faderMarks(6.0F) + R"(</div><fader title=")" +
						t("mixer.volume") +
						R"(" scale="volume" unit="dB" decimals="1" min="-144" max="6" default="0" step="0.1" )"
						R"(data-i18n-help="help.mixer.faderKnob"/>)";
				rml += channelMeterScale() +
					R"(<div class="mixer-meter" contextmenu="mixer-meter-menu"/></div>)"
					R"(<div class="mixer-readouts">)" +
					(midi ? R"(<span class="mixer-volume"/>)"
						  : R"(<textdisplay class="mixer-volume" title=")" + t("mixer.volume") + R"("/>)") +
					R"(<span class="mixer-peak" title=")" + t("mixer.peakLevel") + R"("/></div>)";
				m_metered->push_back(channel->id);
			}
			rml += "</div>";
			// The Channel Latency section (reference manual p. 498): the channel's total latency, and the button
			// that opens the Channel Latency Overview. Only an audio channel or a bus has it.
			if (audio || channel->bus != nullptr)
				rml += R"(<div class="mixer-latency" section="latency" data-i18n-help="help.mixer.latency" label=")" +
					t("mixer.channelLatency") + R"(" default="hidden"><span class="mixer-latency-value" title=")" +
					t("mixer.channelLatency") +
					R"("></span><button class="mixer-latency-overview" latency-overview="" title=")" +
					t("mixer.latencyOverviewTip") + R"(">)" + t("mixer.overview") + "</button></div>";
			Rml::Element* container = &scrolled;
			if (m_kind != MixerKind::ChannelSettings)
			{
				// A strip the Zones tab locked goes to that side of the fader section (reference manual pp. 436-437,
				// 443), out of the scrolling.
				if (m_lockedLeft.count(channel->id) != 0 && zones[0] != nullptr)
					container = zones[0];
				else if (m_lockedRight.count(channel->id) != 0 && zones[1] != nullptr)
					container = zones[1];
			}
			Rml::Element* strip = container->AppendChild(document->CreateElement("div"));
			strip->SetClass("mixer-channel", true);
			strip->SetAttribute("sections", "channel");
			strip->SetAttribute("channel", std::to_string(channel->id));
			strip->SetAttribute("type", channel->type);
			if (m_kind != MixerKind::ChannelSettings)
				strip->SetAttribute("contextmenu", "mixer-channel-menu"); // Move Selected Channels (p. 496)
			strip->SetInnerRML(rml);
			localize(*strip, m_strings); // the sections' and their controls' help texts (#1869)
			Rml::ElementList sections;
			strip->QuerySelectorAll(sections, ".mixer-section");
			for (Rml::Element* section : sections)
				if (!section->HasAttribute("help"))
					section->SetAttribute("help",
						m_strings.text(std::string("help.mixer.") + section->GetAttribute<Rml::String>("section", "")));
			addModulatorMenus(*strip, *channel);
			m_stripOf[channel->id] = strip;
		}
		m_docking.arrangeSections(scrolled);
		for (Rml::Element* zone : zones)
			if (zone != nullptr)
				m_docking.arrangeSections(*zone);
		showQuickControlsView();
		showMeters(readMeters()); // the watch shows only what changes
	}

	std::vector<std::vector<std::string>> Mixer::readMeters()
	{
		const auto now = std::chrono::steady_clock::now();
		// The bars fall back from the peaks by meter.fallback (p. 1614), and below their scale to silence.
		const double fallen = m_fallback * std::chrono::duration<double>(now - m_metersRead).count();
		const auto fall = static_cast<float>(std::pow(10.0, -fallen / 20.0));
		m_metersRead = now;
		std::vector<std::vector<std::string>> shown;
		for (const uint64_t id : *m_metered)
		{
			std::vector<std::string> values;
			const engine::LevelReading* level = m_meterReader.level(id);
			std::vector<HeldPeak>& held = m_held[id];
			float largest = 0.0f;
			for (size_t c = 0; level != nullptr && c < static_cast<size_t>(level->channels); ++c)
			{
				// Without Hold Forever the mark holds a peak for the peak hold time (p. 1614); below the maximum, a
				// reset cleared, it starts again.
				held.resize(std::max(held.size(), c + 1));
				HeldPeak& mark = held[c];
				if (level->peak[c] >= mark.level || mark.level > level->peakMax[c] || now - mark.at > m_peakHoldTime)
				{
					mark.level = level->peak[c];
					mark.at = now;
				}
				mark.bar = std::max(level->peak[c], mark.bar * fall);
				if (mark.bar < g_meterEnd)
					mark.bar = level->peak[c];
				values.push_back(meterValue(mark.bar));
				values.push_back(m_holdPeaks ? meterValue(m_holdForever ? level->peakMax[c] : mark.level) : "");
				largest = std::max(largest, level->peakMax[c]);
			}
			const std::optional<double> peak = engine::analysis::decibels(largest);
			values.push_back(peak ? decibels(*peak, m_strings) : m_strings.text("mixer.silence"));
			values.emplace_back(largest >= 1.0f ? "clipped" : ""); // 0 dBFS reached since the last reset
			// The strip modules' gain reductions as their bars' left edges, which the track crops: a width would have
			// RmlUi lay out the window for every new one (#3177). None for a module that is off.
			const engine::ReductionReading reductions = m_meterReader.reductions(id);
			std::array<float, engine::StripModuleCount>& bars = m_reductions[id];
			for (size_t module = 0; module < bars.size(); ++module)
			{
				float& bar = bars.at(module);
				const std::optional<float>& reduction = reductions.at(module);
				// A stronger reduction than the scale has falls from the scale's end too.
				bar = reduction
					? std::clamp(std::max(*reduction, bar - static_cast<float>(fallen)), 0.0F, g_fullReduction)
					: 0.0F;
				values.push_back(widgets::format((bar / g_fullReduction * 100.0F) - 100.0F, 1) + "%");
			}
			shown.push_back(std::move(values));
		}
		return shown;
	}

	void Mixer::showMeters(const std::vector<std::vector<std::string>>& shown)
	{
		if (!m_strips)
			return;
		for (size_t i = 0; i < shown.size() && i < m_metered->size(); ++i)
		{
			const auto strip = m_stripOf.find((*m_metered)[i]);
			Rml::Element* bars = strip != m_stripOf.end() ? strip->second->QuerySelector(".mixer-meter") : nullptr;
			Rml::Element* peak = strip != m_stripOf.end() ? strip->second->QuerySelector(".mixer-peak") : nullptr;
			if (bars == nullptr || peak == nullptr)
				continue;
			const std::vector<std::string>& values = shown[i];
			const size_t tail = values.size() - g_meterTail;
			const auto channels = static_cast<int>(tail / 2);
			if (bars->GetNumChildren() != channels)
			{
				std::string rml;
				for (int c = 0; c < channels; ++c)
					rml += "<meter min=\"" + widgets::format(channelScale().min) + "\" max=\"" +
						widgets::format(channelScale().max) + "\"" +
						(m_handles.empty() ? std::string() : " handles=\"" + m_handles + "\"") + "/>";
				bars->SetInnerRML(rml);
			}
			for (int c = 0; c < channels; ++c)
			{
				Rml::Element* meter = bars->GetChild(c);
				// Only what changed: RmlUi matches the style rules again for every attribute that is set.
				if (const std::string& value = values[2 * static_cast<size_t>(c)]; attribute(*meter, "value") != value)
					meter->SetAttribute("value", value);
				if (const std::string& mark = values[(2 * static_cast<size_t>(c)) + 1]; mark.empty())
					meter->RemoveAttribute("peak");
				else if (attribute(*meter, "peak") != mark)
					meter->SetAttribute("peak", mark);
			}
			setText(*peak, values[tail]);
			if (Rml::Element* clip = strip->second->QuerySelector(".mixer-clip"))
				clip->SetClass("clipped", !values[tail + 1].empty());
			const auto unfilled = m_unfilled.find(strip->first);
			if (unfilled != m_unfilled.end() && unfilled->second.count("strip") != 0)
				continue; // no dynamics to show
			for (size_t module = 0; module < g_modules.size(); ++module)
				if (Rml::Element* bar = strip->second->QuerySelector(
						std::string(".mixer-reduction[module=") + g_modules.at(module) + "] .mixer-reduction-bar"))
					bar->SetProperty("left", values[tail + 2 + module]);
		}
		showBridgeMeters(shown);
	}

	void Mixer::showPanels()
	{
		showOverview();
		showBridge();
	}

	void Mixer::showOverview()
	{
		Rml::Element* panel = m_overview.get();
		Rml::Element* list = panel != nullptr ? panel->QuerySelector(".mixer-overview-channels") : nullptr;
		if (list == nullptr)
			return;
		if (panel->IsClassSet("hidden"))
		{
			if (list->GetNumChildren() > 0)
				list->SetInnerRML("");
			m_overviewRml.clear();
			return;
		}
		std::string rml;
		for (const uint64_t id : m_shown)
		{
			const auto found = std::find_if(
				m_channels.begin(), m_channels.end(), [id](const MixerChannel& channel) { return channel.id == id; });
			if (found == m_channels.end())
				continue;
			rml += R"(<div class="list-item mixer-overview-box" overview-channel=")" + std::to_string(id) +
				R"(" data-i18n-user="" data-i18n-help="help.mixer.channelOverview" title=")" + encode(found->name) +
				R"(">)" + encode(found->name) + "</div>";
		}
		if (rml != m_overviewRml)
		{
			m_overviewRml = rml;
			list->SetInnerRML(rml);
			localize(*list, m_strings);
		}
		showOverviewSelection();
	}

	void Mixer::showOverviewSelection()
	{
		Rml::Element* panel = m_overview.get();
		const Rml::Element* list = panel != nullptr ? panel->QuerySelector(".mixer-overview-channels") : nullptr;
		if (list == nullptr)
			return;
		for (int i = 0; i < list->GetNumChildren(); ++i)
		{
			Rml::Element* box = list->GetChild(i);
			box->SetClass("selected", m_selected.count(idAttribute(*box, "overview-channel")) != 0);
		}
	}

	void Mixer::showBridge()
	{
		Rml::Element* panel = m_bridge.get();
		Rml::Element* cells = panel != nullptr ? panel->QuerySelector(".mixer-bridge-channels") : nullptr;
		if (cells == nullptr)
			return;
		if (panel->IsClassSet("hidden"))
		{
			if (cells->GetNumChildren() > 0 || !m_bridgeKey.empty())
			{
				cells->SetInnerRML("");
				m_bridgeKey.clear();
			}
			m_bridgeHistory.clear();
			m_bridgePeaks.clear();
			m_bridgeWaveTick = 0;
			return;
		}
		// The cells follow the metered channels and their names, in the meter type the setting picks.
		std::string key = m_bridgeType;
		for (const uint64_t id : *m_metered)
		{
			const auto found = std::find_if(
				m_channels.begin(), m_channels.end(), [id](const MixerChannel& channel) { return channel.id == id; });
			key += '|';
			key += std::to_string(id);
			key += ':';
			if (found != m_channels.end())
				key += found->name;
		}
		if (key == m_bridgeKey)
			return;
		m_bridgeKey = key;
		m_bridgeHistory.clear();
		m_bridgePeaks.clear();
		m_bridgeWaveTick = 0;
		std::string rml;
		for (const uint64_t id : *m_metered)
		{
			const auto found = std::find_if(
				m_channels.begin(), m_channels.end(), [id](const MixerChannel& channel) { return channel.id == id; });
			const std::string name = found != m_channels.end() ? found->name : std::string();
			rml += R"(<div class="mixer-bridge-channel" bridge-channel=")" + std::to_string(id) +
				R"(" data-i18n-help="help.mixer.meterBridge"><span class="mixer-bridge-name" data-i18n-user="">)" +
				encode(name) + R"(</span><div class="mixer-bridge-meter"/></div>)";
		}
		cells->SetInnerRML(rml);
		localize(*cells, m_strings);
		showMeters(readMeters());
	}

	void Mixer::showBridgeMeters(const std::vector<std::vector<std::string>>& shown)
	{
		Rml::Element* panel = m_bridge.get();
		const Rml::Element* cells = panel != nullptr ? panel->QuerySelector(".mixer-bridge-channels") : nullptr;
		if (cells == nullptr || panel->IsClassSet("hidden"))
			return;
		const bool wave = m_bridgeType == "wave";
		const float minimum = channelScale().min;
		const float maximum = channelScale().max;
		for (size_t i = 0; i < shown.size() && i < m_metered->size(); ++i)
		{
			Rml::Element* cell = cells->GetChild(static_cast<int>(i));
			if (cell == nullptr || !cell->IsClassSet("mixer-bridge-channel"))
				continue;
			Rml::Element* box = cell->QuerySelector(".mixer-bridge-meter");
			if (box == nullptr)
				continue;
			const uint64_t id = (*m_metered)[i];
			const std::vector<std::string>& values = shown[i];
			const size_t tail = values.size() - g_meterTail;
			const auto channels = static_cast<int>(tail / 2);
			if (box->GetNumChildren() != channels)
			{
				std::string rml;
				if (wave)
				{
					for (int c = 0; c < channels; ++c)
						rml += R"(<curve class="mixer-bridge-wave"/>)";
					box->SetInnerRML(rml);
					for (int c = 0; c < channels; ++c)
						if (auto* curve = dynamic_cast<Curve*>(box->GetChild(c)))
						{
							curve->setVirginTerritory(true);
							curve->SetAttribute("start", 0.0);
							curve->SetAttribute("end", g_bridgeWaveSeconds);
						}
				}
				else
				{
					for (int c = 0; c < channels; ++c)
						rml += "<meter min=\"" + widgets::format(minimum) + "\" max=\"" + widgets::format(maximum) +
							"\"" + (m_handles.empty() ? std::string() : " handles=\"" + m_handles + "\"") + "/>";
					box->SetInnerRML(rml);
				}
				m_bridgeHistory.erase(id);
				m_bridgePeaks.erase(id);
				m_bridgeWaveTick = 0;
			}
			if (wave)
				continue; // the clock watch draws the curves from the history
			for (int c = 0; c < channels; ++c)
			{
				Rml::Element* meter = box->GetChild(c);
				if (const std::string& value = values[2 * static_cast<size_t>(c)]; attribute(*meter, "value") != value)
					meter->SetAttribute("value", value);
				if (const std::string& mark = values[(2 * static_cast<size_t>(c)) + 1]; mark.empty())
					meter->RemoveAttribute("peak");
				else if (attribute(*meter, "peak") != mark)
					meter->SetAttribute("peak", mark);
			}
		}
	}

	// The Meter Bridge's Wave (reference manual p. 439) follows the clock: every frame keeps each side's highest level,
	// and showBridgeWave pushes that into the history on the 50 ms tick and draws the sides' curves, so a steady tone
	// goes on and the tail falls away after it stops.
	void Mixer::collectBridgeWavePeaks()
	{
		for (const uint64_t id : *m_metered)
		{
			const engine::LevelReading* level = m_meterReader.level(id);
			if (level == nullptr)
				continue;
			std::vector<float>& peaks = m_bridgePeaks[id];
			const auto sides = static_cast<size_t>(std::max(level->channels, 0));
			peaks.resize(sides, 0.0F);
			for (size_t c = 0; c < sides; ++c)
				peaks[c] = std::max(peaks[c], meterFraction(level->peak[c]));
		}
	}

	void Mixer::showBridgeWave(int64_t tick)
	{
		Rml::Element* panel = m_bridge.get();
		const Rml::Element* cells = panel != nullptr ? panel->QuerySelector(".mixer-bridge-channels") : nullptr;
		if (cells == nullptr || panel->IsClassSet("hidden") || m_bridgeType != "wave")
			return;
		const double step = static_cast<double>(g_bridgeWaveMilliseconds) / 1000.0;
		const double now = static_cast<double>(tick) * step;
		const double oldest = now - g_bridgeWaveSeconds;
		int64_t first = m_bridgeWaveTick > 0 && m_bridgeWaveTick < tick ? m_bridgeWaveTick + 1 : tick;
		const auto most = static_cast<int64_t>(std::llround(g_bridgeWaveSeconds / step));
		first = std::max(first, tick - most);
		m_bridgeWaveTick = tick;
		for (size_t i = 0; i < m_metered->size(); ++i)
		{
			Rml::Element* cell = cells->GetChild(static_cast<int>(i));
			if (cell == nullptr || !cell->IsClassSet("mixer-bridge-channel"))
				continue;
			const Rml::Element* box = cell->QuerySelector(".mixer-bridge-meter");
			if (box == nullptr)
				continue;
			const uint64_t id = (*m_metered)[i];
			const auto sides = static_cast<size_t>(box->GetNumChildren());
			std::vector<std::deque<BridgeSample>>& history = m_bridgeHistory[id];
			std::vector<float>& peaks = m_bridgePeaks[id];
			history.resize(sides);
			peaks.resize(sides, 0.0F);
			for (size_t c = 0; c < sides; ++c)
			{
				std::deque<BridgeSample>& samples = history[c];
				// A frame slower than the 50 ms tick skips ticks: each gets the peak collected since the last one.
				for (int64_t at = first; at <= tick; ++at)
					samples.push_back({static_cast<double>(at) * step, peaks[c]});
				peaks[c] = 0.0F;
				while (!samples.empty() && samples.front().time < oldest)
					samples.pop_front();
				auto* curve = dynamic_cast<Curve*>(box->GetChild(static_cast<int>(c)));
				if (curve == nullptr)
					continue;
				std::vector<CurvePoint> points;
				points.reserve(samples.size());
				for (const BridgeSample& sample : samples)
					points.push_back({sample.time, sample.value});
				curve->SetAttribute("start", oldest);
				curve->SetAttribute("end", now);
				curve->setPoints(std::move(points));
			}
		}
	}

	void Mixer::setting(const std::string& key, const Json& value)
	{
		if (key == "audio.constrainLatency")
		{
			Rml::Element* functions = menu("mixer-functions-menu");
			if (Rml::Element* item = functions != nullptr ? functions->QuerySelector("[function=constrain]") : nullptr)
				setChecked(*item, value.get<bool>());
			return;
		}
		if (key == "mixer.scrollToSelectedChannel")
		{
			m_scrollToSelected = value.get<bool>();
			Rml::Element* functions = menu("mixer-functions-menu");
			if (Rml::Element* item =
					functions != nullptr ? functions->QuerySelector("[function=scrollToSelected]") : nullptr)
				setChecked(*item, m_scrollToSelected);
			return;
		}
		if (key == "audio.defaultSendLevel") // what a Ctrl-click gives a send (reference manual p. 552)
		{
			m_defaultSendLevel = value.get<double>();
			show();
			return;
		}
		if (key == "ui.selectOnSolo")
		{
			m_selectOnSolo = value.get<bool>();
			return;
		}
		if (key == "mixer.showTrimAutomation")
		{
			m_showTrimAutomation = value.get<bool>();
			if (Rml::Element* pane = menu("mixer-layout-pane"))
				if (Rml::Element* toggle = pane->QuerySelector("[trim-toggle]"))
					setChecked(*toggle, m_showTrimAutomation);
			for (const auto& [id, strip] : m_stripOf)
				if (strip != nullptr)
					if (Rml::Element* trim = strip->QuerySelector("button[control=trim]"))
						trim->SetClass("hidden", !m_showTrimAutomation);
			return;
		}
		if (key == "mixer.meterBridgeType")
		{
			// The Meter Bridge's meter type (reference manual p. 439): PPM or Wave.
			const std::string type = value.is_string() ? value.get<std::string>() : std::string();
			if (type != "ppm" && type != "wave")
				return;
			if (const Rml::Element* bridgeMenu = this->menu("mixer-meter-bridge-menu"))
				for (int i = 0; i < bridgeMenu->GetNumChildren(); ++i)
					if (Rml::Element* item = bridgeMenu->GetChild(i); item->HasAttribute("bridge-type"))
						setChecked(*item, attribute(*item, "bridge-type") == type);
			if (type != m_bridgeType)
			{
				m_bridgeType = type;
				m_bridgeKey.clear();
				showBridge();
			}
			return;
		}
		if (key == "meter.position")
		{
			// The engine measures there (meter.get): the menus only show where.
			for (Rml::Element* item : meterItems("[meter-position]"))
				setChecked(*item, attribute(*item, "meter-position") == value.get<std::string>());
			return;
		}
		if (key == "audio.eqTransition")
		{
			// The strips' filters and equalizers take their changes at once in Quick (channel-strip.md).
			if (Rml::Element* functions = menu("mixer-functions-menu"))
			{
				Rml::ElementList items;
				functions->QuerySelectorAll(items, "[eq-transition]");
				for (Rml::Element* item : items)
					setChecked(*item, attribute(*item, "eq-transition") == value.get<std::string>());
			}
			return;
		}
		if (key == "meter.colorHandles")
		{
			// The channel meters draw the +3 dB digital scale's handles (reference manual pp. 467-468), and the
			// theme's fill while that scale has none.
			const std::string handles = meterHandleText(meterHandles(value, "digital3"));
			if (handles == m_handles)
				return;
			m_handles = handles;
			Rml::ElementList meters;
			if (m_faderSection) // the locked strips are outside the scrolled part
				m_faderSection->QuerySelectorAll(meters, ".mixer-meter meter");
			if (m_bridge)
			{
				Rml::ElementList bridgeMeters;
				m_bridge->QuerySelectorAll(bridgeMeters, ".mixer-bridge-meter meter");
				meters.insert(meters.end(), bridgeMeters.begin(), bridgeMeters.end());
			}
			for (Rml::Element* meter : meters)
			{
				if (m_handles.empty())
					meter->RemoveAttribute("handles");
				else
					meter->SetAttribute("handles", m_handles);
			}
			return;
		}
		if (key == "ui.colorizeMixerChannels" || key == "ui.colorStrength" || key == "ui.showSelectedChannelColor" ||
			key == "ui.selectionBrightness")
		{
			if (key == "ui.colorizeMixerChannels")
				m_colorize = value.get<bool>();
			else if (key == "ui.colorStrength")
				m_colorStrength = value.get<int64_t>();
			else if (key == "ui.showSelectedChannelColor")
				m_showSelectedColor = value.get<bool>();
			else
				m_selectionBrightness = value.get<int64_t>();
			for (const auto& [id, strip] : m_stripOf)
				tintStrip(*strip);
			return;
		}
		if (key == "meter.holdPeaks")
			m_holdPeaks = value.get<bool>();
		else if (key == "meter.holdForever")
			m_holdForever = value.get<bool>();
		else if (key == "meter.peakHoldTime")
			m_peakHoldTime = std::chrono::milliseconds(value.get<int64_t>());
		else if (key == "meter.fallback")
			m_fallback = value.get<double>();
		else
			return;
		for (const auto& [item, on] : {std::pair{"holdPeaks", m_holdPeaks}, std::pair{"holdForever", m_holdForever}})
			for (Rml::Element* toggle : meterItems(std::string("[meter=") + item + "]"))
				setChecked(*toggle, on);
	}

	Rml::ElementList Mixer::meterItems(const std::string& selector) const
	{
		Rml::ElementList items;
		for (Rml::Element* each : {m_meterMenu.get(), menu("mixer-functions-menu")})
			if (each != nullptr)
			{
				Rml::ElementList found;
				each->QuerySelectorAll(found, selector);
				items.insert(items.end(), found.begin(), found.end());
			}
		return items;
	}

	void Mixer::showFader(Rml::Element& strip, const MixerChannel& channel)
	{
		// The fader of a channel or of a bus (p. 440): the channel's volume, or the bus's.
		if (Rml::Element* fader = strip.QuerySelector("fader"))
		{
			const double volume = channel.channel != nullptr
				? m_binding.playing(*channel.channel, "volume").at("volume").get<double>()
				: channel.volume;
			const std::string max = widgets::format(m_project.value("maxVolume", 6.0F));
			if (attribute(*fader, "max") != max)
			{
				fader->SetAttribute("max", max);
				if (Rml::Element* scale = strip.QuerySelector(".mixer-fader-scale"))
					scale->SetInnerRML(faderMarks(widgets::number(*fader, "max", 6.0F)));
			}
			// Not while the fader is ahead of the engine; a strip made again shows the engine's volume at once.
			const std::string value = widgets::format(static_cast<float>(volume));
			if (attribute(*fader, "value") != value &&
				!(fader->HasAttribute("value") && m_binding.sending(stepKey(m_stepOwner, channel.id, "volume"))))
				fader->SetAttribute("value", value);
			showVolume(*fader, m_strings);
		}
	}

	void Mixer::showEqualizer(Rml::Element& strip, const MixerChannel& channel)
	{
		auto* display = dynamic_cast<EqDisplay*>(strip.QuerySelector("eqdisplay"));
		const Json* json = channel.channel != nullptr ? channel.channel : channel.bus;
		if (display == nullptr || json == nullptr)
			return;
		for (size_t band = 1; band <= 4; ++band)
			if (m_binding.sending(stepKey(m_stepOwner, channel.id, "eq.bands." + std::to_string(band))))
				return; // the display is ahead of the engine
		display->setSections(engine::sectionsFromJson({{"pre", m_binding.playing(*json, "pre").at("pre")},
								 {"eq", m_binding.playing(*json, "eq").at("eq")}}),
			m_project.value("sampleRate", 48000.0));
	}

	void Mixer::changeEqualizer(Rml::Element& display, const Rml::Event& event)
	{
		const MixerChannel* channel = channelOf(&display);
		if (channel == nullptr)
			return;
		const int number = event.GetParameter("band", 0);
		Json band = {{"band", number}};
		for (const auto& [name, value] : event.GetParameters())
			if (name == "on")
				band[name] = value.Get<bool>();
			else if (name == "frequency" || name == "gain" || name == "q")
				band[name] = value.Get<double>();
		const bool bus = channel->bus != nullptr;
		Json parameters = {{bus ? "bus" : "channel", channel->id}, {"eq", {{"bands", Json::array({band})}}}};
		if (!bus)
			applyLinkModes(parameters);
		// A press and its drag are one undo step.
		const std::string what = stepKey(m_stepOwner, channel->id, "eq.bands." + std::to_string(number));
		m_binding.sendStep(event.GetParameter("gesture", 0), what, m_strings.text("undo.changeEqualizer"),
			Json::array({Json{{"command", bus ? "bus.set" : "channel.set"}, {"parameters", std::move(parameters)}}}),
			whenAnswered(what, channel->id));
	}

	void Mixer::showPanner(Rml::Element& strip, const MixerChannel& channel, const Json& json, engine::Panner panner)
	{
		auto* view = dynamic_cast<PannerView*>(strip.QuerySelector(".mixer-panner-view"));
		if (view == nullptr || channel.channel == nullptr || panner != engine::Panner::Surround)
			return;
		if (m_binding.sending(stepKey(m_stepOwner, channel.id, "panner")))
			return; // the view stays ahead of the engine while a change waits
		PannerState state;
		if (const auto destination = destinationFormatOf(m_project, json))
			state.destination = *destination;
		state.stereo = json.at("format").get<std::string>() == "stereo";
		state.objectMode = objectSourceChannel(m_project, channel.id);
		state.pan = m_binding.playing(json, "pan").at("pan").get<double>();
		state.settings =
			engine::sectionsFromJson({{"surround", m_binding.playing(json, "surround").at("surround")}}).surround;
		state.speakers = speakerStatesOf(json);
		view->show(state);
	}

	void Mixer::showSendPanners(Rml::Element& strip, const MixerChannel& channel, const Json& json)
	{
		const auto format = engine::formatFromName(json.at("format").get<std::string>());
		const bool channelSurround = pannerOf(m_project, json) == engine::Panner::Surround;
		Rml::ElementList rows;
		strip.QuerySelectorAll(rows, "[send-pan], [cue]");
		for (Rml::Element* row : rows)
		{
			const PannerSource source{
				channel.id, row->GetAttribute<int>("send-pan", 0), row->GetAttribute<int>("cue", 0)};
			const auto destination = sendFormatOf(m_project, json, source);
			const bool surround =
				format && destination && engine::sendPannerFor(*format, *destination) == engine::Panner::Surround;
			// Only the sends that have the surround panner have a view: a strip has 24 sends, and a view many parts.
			// It is the row's last part, so that a drag's updates needn't search each row.
			Rml::Element* shown = row->GetLastChild();
			if (shown != nullptr && shown->GetTagName() != "panner")
				shown = nullptr;
			if (!surround)
			{
				if (shown != nullptr)
					row->RemoveChild(shown);
				continue;
			}
			if (shown == nullptr)
			{
				Rml::XMLAttributes attributes;
				attributes["class"] = "send-panner-view";
				attributes["title"] = m_strings.text("mixer.sendSurroundPanner");
				shown = row->AppendChild(Rml::Factory::InstanceElement(row, "panner", "panner", attributes));
			}
			auto* view = dynamic_cast<PannerView*>(shown);
			if (view != nullptr && !m_binding.sending(stepKey(m_stepOwner, channel.id, pannerParam(source))))
				view->show(sendPannerState(m_binding, json, source, *destination, channelSurround));
		}
	}

	void Mixer::changePanner(Rml::Element& view, const Rml::Event& event)
	{
		const MixerChannel* channel = channelOf(&view);
		if (channel == nullptr || channel->channel == nullptr)
			return;
		const PannerSource source = pannerSource(view, channel->id);
		Json parameters = pannerChangeParameters(source, event);
		applyLinkModes(parameters);
		// A press and its drag are one undo step.
		const std::string what = stepKey(m_stepOwner, channel->id, pannerParam(source));
		m_binding.sendStep(event.GetParameter("gesture", 0), what, m_strings.text("undo.panInSurround"),
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}),
			whenAnswered(what, channel->id));
	}

	void Mixer::showButton(Rml::Element& strip, uint64_t channel, const Json& json, const std::string& control)
	{
		Rml::Element* button = strip.QuerySelector("button[control=" + control + "]");
		if (button == nullptr)
			return;
		bool checked = m_binding.playing(json, control).at(control).get<bool>();
		bool defeated = json.at("soloDefeat").get<bool>();
		if (control == "mute" || control == "solo")
			if (const PendingClick* pending = pendingClick(channel, control))
			{
				checked = pending->checked;
				defeated = pending->defeated;
			}
		button->SetClass("checked", checked);
		if (control == "solo")
			button->SetClass("defeated", defeated);
	}

	void Mixer::showPlaying()
	{
		bool shown = false;
		for (const MixerChannel& channel : m_channels)
		{
			const std::set<std::string>& moved = m_binding.moved(channel.id);
			const auto strip = m_stripOf.find(channel.id);
			const Json* json = channel.channel != nullptr ? channel.channel : channel.bus;
			if (moved.empty() || strip == m_stripOf.end() || strip->second == nullptr || json == nullptr)
				continue;
			shown = true;
			if (moved.count("volume") != 0)
				showFader(*strip->second, channel);
			if (moved.count("mute") != 0)
				showButton(*strip->second, channel.id, *json, "mute");
			if (moved.count("eq") != 0 || moved.count("pre") != 0)
				showEqualizer(*strip->second, channel);
			if (moved.count("strip") != 0)
				channelstrip::showModules(*strip->second, m_binding.playing(*json, "strip").at("strip"), "hidden");
			if (channel.channel != nullptr && (moved.count("pan") != 0 || moved.count("surround") != 0))
			{
				showPanner(*strip->second, channel, *json, pannerOf(m_project, *json));
				showSendPanners(*strip->second, channel, *json); // the linked ones follow
			}
			Rml::ElementList controls;
			strip->second->QuerySelectorAll(controls, "[param]");
			m_updating = true; // filling a drop-down list sends a change
			for (Rml::Element* control : controls)
			{
				const std::string param = attribute(*control, "param");
				const std::string key = param.substr(0, param.find('.'));
				if (moved.count(key) != 0 && plays(param) &&
					!m_binding.sending(stepKey(m_stepOwner, channel.id, param)))
					showParam(*control, param, paramValue(m_binding.playing(*json, key), param), m_strings);
			}
			m_updating = false;
		}
		// A quick control's parameter may be another track's (reference manual p. 1012).
		for (const auto& [track, slots] : m_quickControls)
			if (m_binding.movedSlots(slots))
			{
				shown = true;
				showQuickControls(track);
			}
		if (const Rml::Element* strips = m_strips.get(); shown && strips != nullptr && strips->GetContext() != nullptr)
			strips->GetContext()->RequestNextUpdate(0);
	}

	void Mixer::updateStrip(Rml::Element& strip, const MixerChannel& channel)
	{
		fillSections(strip, channel);
		if (channel.bus != nullptr)
			showHardwareRouting(strip, *channel.bus);
		if (Rml::Element* name = strip.QuerySelector(".mixer-channel-name"))
		{
			setValue(*name, channel.name);
			// The track's color (reference manual p. 1621) is user data, which the style sheets don't know; they
			// style the text over it by the classes.
			if (name->GetAttribute<Rml::String>("color", "") != channel.color)
			{
				if (channel.color.empty())
				{
					name->RemoveAttribute("color");
					name->RemoveProperty("background-color");
				}
				else
				{
					name->SetAttribute("color", channel.color);
					name->SetProperty("background-color", channel.color);
				}
				name->SetClass("colored", !channel.color.empty());
				name->SetClass("bright", bright(channel.color));
				tintStrip(strip);
			}
		}
		if (Rml::Element* picture = strip.QuerySelector(".mixer-picture"))
			showTrackPicture(*picture, channel.picture, channel.pictureSettings, channel.color);
		showFader(strip, channel);
		const Json* values = channel.channel != nullptr ? channel.channel : channel.bus;
		if (values == nullptr)
			return;
		if (channel.channel != nullptr || hasInserts(channel.bus))
			if (Rml::Element* section = strip.QuerySelector("[section=inserts]");
				section != nullptr && section->HasChildNodes())
				m_insertRack->show(m_project, *values, *section, m_binding.handed());
		const Json& json = *values;
		// The display line (reference manual p. 458): the number and the name of the channel's link group.
		if (Rml::Element* link = strip.QuerySelector(".mixer-link"); link != nullptr && !link->IsClassSet("editing"))
		{
			const auto [group, number] = linkGroup(m_project, channel.id, "channels");
			const std::string text =
				group != nullptr ? std::to_string(number) + " " + group->at("name").get<std::string>() : "";
			if (attribute(*link, "value") != text)
				link->SetAttribute("value", text);
			strip.SetClass("linked", group != nullptr);
		}
		if (Rml::Element* select = strip.QuerySelector(".mixer-vca-group"))
		{
			widgets::Options groups{{"0", m_strings.text("mixer.none")}};
			size_t number = 0;
			for (const Json& group : m_project.value("linkGroups", Json::array()))
				groups.emplace_back(std::to_string(group.at("id").get<uint64_t>()),
					std::to_string(++number) + " " + group.at("name").get<std::string>());
			const Json* controlled = linkGroup(m_project, channel.id, "vca").first;
			m_updating = true; // filling a drop-down list sends a change
			widgets::fill(*select, groups,
				controlled != nullptr ? std::to_string(controlled->at("id").get<uint64_t>()) : std::string("0"));
			widgets::markUserOptions(select, [](const std::string& value) { return value != "0"; });
			m_updating = false;
		}
		if (auto* notes = dynamic_cast<Rml::ElementFormControl*>(strip.QuerySelector(".mixer-notes-field")))
		{
			Rml::Context* context = strip.GetContext();
			const bool typing = context != nullptr && context->GetFocusElement() == notes;
			if (!typing && notes->GetValue() != json.value("notes", std::string()))
				notes->SetValue(json.value("notes", std::string()));
		}
		for (const char* control : {"mute", "solo", "listen"})
			showButton(strip, channel.id, json, control);
		// Channel Configuration (reference manual p. 209): the channel's count, and only a mono or stereo
		// channel switches.
		if (Rml::Element* button = strip.QuerySelector("button[control=channelConfiguration]"))
		{
			const std::string format = json.at("format").get<std::string>();
			const bool switchable = format == "mono" || format == "stereo";
			std::string text = formatLabel(format, m_strings);
			if (format == "mono")
				text = "1";
			else if (format == "stereo")
				text = "2";
			if (button->GetInnerRML() != text)
				button->SetInnerRML(text);
			if (switchable == button->HasAttribute("disabled"))
			{
				if (switchable)
					button->RemoveAttribute("disabled");
				else
					button->SetAttribute("disabled", "");
			}
		}
		// Freeze Channel (reference manual pp. 220, 991-993) lights up while the track plays its freeze file.
		if (Rml::Element* button = strip.QuerySelector("button[control=freeze]"))
			button->SetClass("checked", channel.frozen);
		const engine::Panner panner = channel.channel != nullptr ? pannerOf(m_project, json) : engine::Panner::None;
		strip.SetClass("combined", json.value("panner", std::string()) == "combined");
		strip.SetClass("no-panner",
			channel.channel != nullptr && json.at("format") != "none" &&
				(panner == engine::Panner::None || panner == engine::Panner::Decoder ||
					panner == engine::Panner::Converter));
		strip.SetClass("surround", panner == engine::Panner::Surround);
		strip.SetClass("decoder", panner == engine::Panner::Decoder);
		showPanner(strip, channel, json, panner);
		if (channel.channel != nullptr)
			showSendPanners(strip, channel, json);
		if (Rml::Element* link = strip.QuerySelector("[control=linkSendPanners]"))
		{
			const Json& sends = json.at("sends");
			link->SetClass("checked",
				std::all_of(sends.begin(), sends.end(), [](const Json& send) { return send.value("linkPan", false); }));
		}
		if (Rml::Element* panel = strip.QuerySelector("[section=devicePanel]");
			panel != nullptr && channel.type == "midi")
			m_devicePanels.show(*panel, json.value("device", std::string()));
		// The Cue Sends section (reference manual p. 492): a cue send for every cue mix, by its slot.
		std::map<std::string, const Json*> cues;
		if (const auto found = m_project.find("cueMixes"); found != m_project.end())
			for (const Json& cue : *found)
				cues[std::to_string(cue.at("slot").get<int>())] = &cue;
		Rml::ElementList cueRows;
		strip.QuerySelectorAll(cueRows, "[cue]");
		for (Rml::Element* row : cueRows)
		{
			const auto cue = cues.find(attribute(*row, "cue"));
			row->SetClass("hidden", cue == cues.end());
			if (Rml::Element* name = row->QuerySelector(".mixer-cue-name"); name != nullptr && cue != cues.end())
				setText(*name, cue->second->at("name").get<std::string>());
		}
		Rml::ElementList controls;
		strip.QuerySelectorAll(controls, "[param]");
		m_updating = true; // filling a drop-down list sends a change
		// A send level's Ctrl-click value follows the default send level, also while its knob is ahead, so that it
		// gives a send the level track.add gives it. The knob goes up to the project's maximum volume, as the fader
		// does.
		const std::string level = widgets::format(static_cast<float>(m_defaultSendLevel));
		const std::string highest = widgets::format(m_project.value("maxVolume", 6.0F));
		const widgets::Options destinations = sendDestinations(
			m_project, m_channels, channel.id, channel.track != 0 && m_actions.addEffectTrack, m_strings);
		const widgets::Options outputs =
			outputChoices(m_project, channel.type, channel.id, m_strings); // also the direct routes'
		for (Rml::Element* control : controls)
		{
			const std::string param = attribute(*control, "param");
			if (param.rfind("sends.", 0) == 0 && gnubase::text::endsWith(param, ".level"))
				for (const auto& [name, value] : {std::pair{"default", &level}, std::pair{"max", &highest}})
					if (attribute(*control, name) != *value)
						control->SetAttribute(name, *value);
			if (param.rfind("cueSends.", 0) == 0)
			{
				const std::vector<std::string> keys = paramPath(param);
				const auto cue = cues.find(keys[1]);
				if (keys[2] == "level" && attribute(*control, "max") != highest)
					control->SetAttribute("max", highest);
				else if (keys[2] == "pan" && cue != cues.end())
					setEnabled(*control,
						hasSendPanner(m_project, {{"format", json.at("format")}, {"output", cue->second->at("id")}}));
			}
			if (control->HasAttribute("value") && m_binding.sending(stepKey(m_stepOwner, channel.id, param)))
				continue; // the control is ahead of the engine
			Json value =
				paramValue(plays(param) ? m_binding.playing(json, param.substr(0, param.find('.'))) : json, param);
			if (param.rfind("sends.", 0) == 0)
			{
				const std::vector<std::string> keys = paramPath(param);
				const std::string& field = keys.back();
				if (field == "pan" || field == "panLeft" || field == "panRight" || field == "panner")
				{
					const Json& send = json.at("sends").at(std::stoul(keys[1]) - 1);
					const bool linked = send.value("linkPan", false);
					if (linked)
						value = m_binding.playing(json, field).at(field);
					const Json routed = {{"format", json.at("format")}, {"output", send.at("destination")}};
					setEnabled(*control, !linked && hasSendPanner(m_project, routed));
					// The surround panner has the pan and its view, whatever panner a stereo send has elsewhere.
					const bool surround = pannerOf(m_project, routed) == engine::Panner::Surround;
					const bool combined = !surround && json.at("format") == "stereo" &&
						(linked ? json.at("panner") : send.at("panner")) == "combined";
					bool hidden = !combined;
					if (field == "pan")
						hidden = combined;
					else if (field == "panner")
						hidden = surround || json.at("format") != "stereo";
					control->SetClass("hidden", hidden);
				}
			}
			if (param == "midiPan" && value.is_null())
				value = 64; // no MIDI pan, as before the first change: the knob shows its default, the center
			if (param == "input" || param == "output")
			{
				if (value.is_number())
				{
					widgets::fill(*control, param == "input" ? inputChoices(m_project, channel.id, m_strings) : outputs,
						param == "input" ? inputChoice(json) : outputChoice(json));
					widgets::markUserOptions(control, [](const std::string& value) { return value != "0"; });
				}
			}
			else if (param.rfind("directRouting.routes.", 0) == 0 && gnubase::text::endsWith(param, ".destination"))
			{
				if (value.is_number())
				{
					const std::vector<std::string> keys = paramPath(param);
					const size_t slot = std::stoul(keys[2]) - 1;
					widgets::fill(*control, directRoutingChoices(outputs, json, slot),
						routeChoice(json.at("directRouting").at("routes").at(slot)));
					widgets::markUserOptions(control, [](const std::string& value) { return value != "0"; });
				}
			}
			else if (control->GetTagName() == "select" && param.rfind("sends.", 0) == 0 &&
				!gnubase::text::endsWith(param, ".panner"))
			{
				if (value.is_number())
				{
					widgets::fill(*control, destinations,
						routeChoice(json.at("sends").at(std::stoul(paramPath(param).at(1)) - 1)));
					widgets::markUserOptions(
						control, [](const std::string& value) { return value != "0" && value != g_addEffect; });
				}
			}
			else
			{
				showParam(*control, param, value, m_strings);
			}
		}
		m_updating = false;
		if (json.contains("strip"))
			channelstrip::showModules(strip, m_binding.playing(json, "strip").at("strip"), "hidden");
		showEqualizer(strip, channel);
		showAutomation(strip, channel);
	}

	void Mixer::showAutomation(Rml::Element& strip, const MixerChannel& channel)
	{
		if (channel.track == 0 && channel.bus == nullptr)
			return;
		const Json& automation = listOf(m_project, "automation");
		bool any = false;
		bool allRead = true;
		bool writing = false;
		bool plugins = true;
		for (const Json& lane : automation)
			if (ownsLane(channel, lane))
			{
				any = true;
				allRead = allRead && lane.value("read", false);
				if (m_writing.count(lane.at("id").get<uint64_t>()) != 0)
				{
					writing = true;
					plugins = plugins && lane.at("target").value("type", std::string()) == "plugin";
				}
			}
		if (Rml::Element* read = strip.QuerySelector("button[control=read]"))
		{
			read->SetClass("checked", any && allRead);
			setEnabled(*read, any);
		}
		if (Rml::Element* write = strip.QuerySelector("button[control=write]"))
		{
			write->SetClass("checked", channel.writeAutomation);
			write->SetClass("writing", writing);
			write->SetClass("writing-plugin", writing && plugins);
		}
		if (Rml::Element* trim = strip.QuerySelector("button[control=trim]"))
		{
			trim->SetClass("checked", channel.trimAutomation);
			trim->SetClass("hidden", !m_showTrimAutomation);
			setEnabled(*trim, channel.channel != nullptr);
		}
	}

	void Mixer::showWriting(const Json& writingLanes)
	{
		m_writing.clear();
		for (const Json& lane : writingLanes)
			m_writing.insert(lane.get<uint64_t>());
		for (const auto& [id, strip] : m_stripOf)
			if (strip != nullptr)
				for (const MixerChannel& channel : m_channels)
					if (channel.id == id)
					{
						showAutomation(*strip, channel);
						break;
					}
		if (Rml::Context* context = m_strips.get() != nullptr ? m_strips->GetContext() : nullptr)
			context->RequestNextUpdate(0);
	}

	void Mixer::showTrack(uint64_t track)
	{
		leaveNotes(); // a name being typed is the track's shown until now
		m_track = track;
		show();
	}

	// Previous, next and Go to Output: the tracks they go to, in their goto attribute, and the names.
	void Mixer::showSettingsToolbar()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		std::vector<const MixerChannel*> tracks;
		for (const MixerChannel& channel : m_channels)
			if (channel.track != 0)
				tracks.push_back(&channel);
		const auto at = std::find_if(
			tracks.begin(), tracks.end(), [this](const MixerChannel* channel) { return channel->track == m_track; });
		const MixerChannel* shown = at != tracks.end() ? *at : nullptr;
		const auto point = [](Rml::Element* button, const MixerChannel* to)
		{
			if (button == nullptr)
				return;
			if (to != nullptr)
			{
				button->SetAttribute("goto", std::to_string(to->track));
				button->RemoveAttribute("disabled");
			}
			else
			{
				button->RemoveAttribute("goto");
				button->SetAttribute("disabled", "");
			}
		};
		point(
			root->QuerySelector("#settings-previous"), shown != nullptr && at != tracks.begin() ? *(at - 1) : nullptr);
		point(root->QuerySelector("#settings-next"),
			shown != nullptr && std::next(at) != tracks.end() ? *std::next(at) : nullptr);
		if (Rml::Element* name = root->QuerySelector(".settings-name"))
			setValue(*name, shown != nullptr ? shown->name : std::string());
		// Go to Output: the bus or the channel it plays into, which it goes to if that is a track's.
		const MixerChannel* output = nullptr;
		if (shown != nullptr && shown->channel != nullptr)
		{
			const Json destination = shown->channel->value("output", Json(0));
			for (const MixerChannel& channel : m_channels)
				if (destination == channel.id)
					output = &channel;
		}
		if (Rml::Element* button = root->QuerySelector("#settings-output"))
		{
			const std::string rml = output != nullptr && !output->name.empty()
				? R"(<span data-i18n-user="">)" + encode(output->name) + "</span>"
				: std::string();
			if (button->GetInnerRML() != rml)
				button->SetInnerRML(rml);
			point(button, output != nullptr && output->track != 0 ? output : nullptr);
		}
		showFunctions();
	}

	void Mixer::goTo(uint64_t track)
	{
		showTrack(track);
		if (m_follows && m_actions.wentTo) // without Follow, the selection is the project window's own
			m_actions.wentTo(track);
	}

	void Mixer::showVisibilityList()
	{
		Rml::Element* element = m_visibility.get();
		Rml::Element* list = element != nullptr ? element->QuerySelector(".mixer-visibility") : nullptr;
		if (list == nullptr)
			return;
		std::string rml;
		for (const MixerChannel& channel : m_channels)
			rml += R"(<button type="toggle" class="mixer-visibility-item" visibility=")" + std::to_string(channel.id) +
				'"' + (m_hidden.count(channel.id) == 0 ? R"( checked="")" : "") + R"( data-i18n-user="">)" +
				encode(channel.name) + "</button>";
		if (list->GetInnerRML() != rml)
			list->SetInnerRML(rml);
		if (Rml::Element* sync = element->QuerySelector("#mixer-visibility-sync"))
			sync->SetClass("checked", m_syncs);
	}

	void Mixer::setHidden(uint64_t id, bool hidden)
	{
		if (hidden)
			m_hidden.insert(id);
		else
			m_hidden.erase(id);
		sendView({{"hidden", m_hidden}});
	}

	void Mixer::setTypeHidden(const std::string& type, bool hidden)
	{
		if (hidden)
			m_hiddenTypes.insert(type);
		else
			m_hiddenTypes.erase(type);
		sendView({{"hiddenTypes", m_hiddenTypes}});
	}

	void Mixer::leaveNotes()
	{
		Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		if (Rml::Element* focus = context != nullptr ? context->GetFocusElement() : nullptr; focus != nullptr &&
			m_root->Contains(focus) &&
			(focus->IsClassSet("mixer-notes-field") || nameOf(focus, m_root.get()) != nullptr))
			focus->Blur();
	}

	void Mixer::sendView(Json parameters)
	{
		parameters["mixer"] = m_view;
		// The sets changed at once, so that the next change made before the answer keeps this one; their mixer.changed
		// would bring them back as they were for a moment, so once the last is answered the mixer reads the view and
		// shows it (not at once: a visibility check box's change would remake the list it is in).
		++m_viewSends;
		m_binding.send("mixer.set", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
			{
				if (!alive.expired() && --m_viewSends == 0)
					requestView();
			});
	}

	void Mixer::showSendMenu(Rml::Element& row)
	{
		m_sendSource.reset();
		m_sendNumber = row.GetAttribute<int>("send", 0);
		if (m_sendNumber < 1 || m_sendNumber > g_sends)
			return;
		Rml::Element* slotMenu = menu("mixer-send-slot-menu");
		if (slotMenu == nullptr)
			return;
		const Rml::Element* pre = row.QuerySelector("[param=\"sends." + std::to_string(m_sendNumber) + ".preFader\"]");
		Rml::Element* item = slotMenu->QuerySelector("#mixer-send-position");
		if (pre == nullptr || item == nullptr)
			return;
		m_sendSource = row.GetObserverPtr();
		m_sendPre = !pre->HasAttribute("checked");
		setText(*item, m_sendPre ? m_strings.text("mixer.moveToPreFader") : m_strings.text("mixer.moveToPostFader"));
	}

	void Mixer::sendMenuClick(bool addEffect)
	{
		Rml::Element* row = m_sendSource.get();
		if (row == nullptr || !m_root || !m_root->Contains(row))
			return;
		const MixerChannel* channel = channelOf(row);
		if (channel == nullptr || channel->channel == nullptr)
			return;
		if (addEffect)
		{
			if (m_actions.addEffectTrack)
				m_actions.addEffectTrack(*row, channel->track, m_sendNumber);
		}
		else
		{
			Json parameters = {
				{"channel", channel->id}, {"sends", {{{"send", m_sendNumber}, {"preFader", m_sendPre}}}}};
			applyLinkModes(parameters);
			m_binding.send("channel.set", std::move(parameters));
		}
		m_sendSource.reset();
	}

	void Mixer::showDirectRoutingMenu(Rml::Element& section)
	{
		m_directSource.reset();
		Rml::Element* slotMenu = menu("mixer-direct-routing-menu");
		Rml::Element* item = slotMenu != nullptr ? slotMenu->QuerySelector("[direct-routing=summing]") : nullptr;
		const MixerChannel* channel = channelOf(&section);
		if (item == nullptr || channel == nullptr ||
			(channel->channel == nullptr && (channel->bus == nullptr || !channel->bus->contains("directRouting"))))
			return;
		m_directSource = section.GetObserverPtr();
		const Json& json = channel->channel != nullptr ? *channel->channel : *channel->bus;
		setChecked(*item, json.value("directRouting", Json::object()).value("summing", false));
	}

	void Mixer::showPannerMenu(Rml::Element& control)
	{
		m_pannerSource.reset();
		const Rml::Element* pannerMenu = menu("mixer-panner-menu");
		const MixerChannel* channel = channelOf(&control);
		if (pannerMenu == nullptr || channel == nullptr || channel->channel == nullptr ||
			channel->channel->at("format") != "stereo")
			return;
		const std::string current = channel->channel->value("panner", std::string("balance"));
		for (int i = 0; i < pannerMenu->GetNumChildren(); ++i)
			if (Rml::Element* item = pannerMenu->GetChild(i); item->HasAttribute("panner-mode"))
				setChecked(*item, attribute(*item, "panner-mode") == current);
		m_pannerSource = control.GetObserverPtr();
	}

	void Mixer::openInsertPanel(uint64_t slot)
	{
		m_insertRack->openPanel(slot);
	}

	void Mixer::showModulatorMenu(Rml::Element& pressed)
	{
		const Rml::Element* owner = pressed.HasAttribute("contextmenu") ? &pressed : pressed.Closest("[contextmenu]");
		if (owner == nullptr)
			return;
		const auto shown = m_modulatorMenus.find(attribute(*owner, "contextmenu"));
		if (shown == m_modulatorMenus.end())
			return;
		const std::string param = owner->GetTagName() == "fader" ? "volume" : attribute(*owner, "param");
		const MixerChannel* channel = channelOf(&pressed);
		const bool audio =
			channel != nullptr && channel->channel != nullptr && channel->channel->at("format") != "none";
		shown->second->show(audio ? channel->track : 0, audio ? channel->name : std::string(), modulationTarget(param));
	}

	const MixerChannel* Mixer::channelOf(Rml::Element* element) const
	{
		const Rml::Element* strip = closest(element, "mixer-channel", m_root.get());
		if (strip == nullptr)
			return nullptr;
		const uint64_t id = idAttribute(*strip, "channel");
		const auto found =
			std::find_if(m_channels.begin(), m_channels.end(), [id](const MixerChannel& c) { return c.id == id; });
		return found == m_channels.end() ? nullptr : &*found;
	}

	void Mixer::select(uint64_t id, bool additive, bool range)
	{
		const auto at = [this](uint64_t which)
		{
			return std::find_if(
				m_channels.begin(), m_channels.end(), [which](const MixerChannel& c) { return c.id == which; });
		};
		// A channel of a link group that links the selection takes the group's channels along, into the selection and
		// out of it (reference manual p. 460).
		const auto takeAlong = [this](uint64_t channel, bool in)
		{
			if (const Json* group = linkGroup(m_project, channel, "channels").first;
				group != nullptr && group->value("selection", false))
				for (const Json& linked : group->at("channels"))
				{
					if (in)
						m_selected.insert(linked.get<uint64_t>());
					else
						m_selected.erase(linked.get<uint64_t>());
				}
		};
		// Decided before the branches below set the anchor: a Shift-click without one acts as a plain click.
		const bool ranged = range && m_anchor != 0;
		if (ranged)
		{
			// The channels from the anchor to this one, in the mixer's order (reference manual p. 219).
			const auto first = at(m_anchor);
			const auto last = at(id);
			if (first != m_channels.end() && last != m_channels.end())
			{
				const auto lo = std::min(first, last);
				const auto hi = std::max(first, last);
				m_selected.clear();
				for (auto channel = lo; channel <= hi; ++channel)
					m_selected.insert(channel->id);
				for (auto channel = lo; channel <= hi; ++channel)
					takeAlong(channel->id, true); // the groups of every channel in the range
			}
		}
		else if (additive)
		{
			if (m_selected.erase(id) == 0)
				m_selected.insert(id);
			m_anchor = id;
		}
		else
		{
			m_selected = {id};
			m_anchor = id;
		}
		if (!ranged)
			takeAlong(id, m_selected.count(id) != 0);
		showSelection();
		if (m_scrollToSelected) // Scroll to Selected Channel (reference manual p. 461)
		{
			m_revealing = id;
			scrollToRevealed();
		}
		reportSelection();
	}

	void Mixer::reportSelection()
	{
		m_awaited.clear();
		if (m_kind == MixerKind::ChannelSettings || !m_actions.selected)
			return;
		std::vector<uint64_t> tracks;
		for (const MixerChannel& channel : m_channels)
			if (channel.track != 0 && m_selected.count(channel.id) != 0)
				tracks.push_back(channel.track);
		if (!tracks.empty() || m_selected.empty()) // only busses selected, which have no track
			m_actions.selected(*this, tracks);
	}

	void Mixer::selectTracks(const std::vector<uint64_t>& tracks)
	{
		m_awaited.clear();
		std::set<uint64_t> channels;
		uint64_t first = 0;
		for (const uint64_t track : tracks)
		{
			const MixerChannel* channel = channelOfTrack(track);
			if (channel != nullptr && m_stripOf.count(channel->id) != 0)
			{
				channels.insert(channel->id);
				first = first != 0 ? first : channel->id;
			}
			else if (channel == nullptr && !hasTrack(m_project, track))
			{
				m_awaited = tracks; // just added: the next project read brings it (show)
			}
		}
		if ((channels.empty() && !tracks.empty()) || channels == m_selected)
			return;
		m_selected = std::move(channels);
		m_anchor = first;
		showSelection();
		if (m_scrollToSelected && first != 0)
		{
			m_revealing = first;
			scrollToRevealed();
		}
	}

	void Mixer::showSelection()
	{
		for (const auto& [id, strip] : m_stripOf)
		{
			strip->SetClass("selected", m_selected.count(id) != 0);
			tintStrip(*strip);
		}
		showOverviewSelection();
		// The toolbar's link group options: Link while channels are selected, Edit Link Group Settings while one of
		// them is in a group or controls one, Sus, Abs and Q-Link lit while on.
		if (Rml::Element* root = m_root.get())
		{
			if (Rml::Element* button = root->QuerySelector("#mixer-link-channels"))
				setEnabled(*button, !selectedChannels().empty());
			if (Rml::Element* button = root->QuerySelector("#mixer-link-settings"))
				setEnabled(*button, selectedGroup(true) != nullptr);
			for (const auto& [id, on] : {std::pair{"#mixer-link-suspend", m_suspended},
					 std::pair{"#mixer-link-absolute", m_absolute}, std::pair{"#mixer-link-quick", m_quickLink}})
				if (Rml::Element* button = root->QuerySelector(id))
					button->SetClass("checked", on);
		}
	}

	std::vector<uint64_t> Mixer::selectedChannels() const
	{
		std::vector<uint64_t> channels;
		for (const MixerChannel& channel : m_channels)
			if (channel.channel != nullptr && m_selected.count(channel.id) != 0)
				channels.push_back(channel.id);
		return channels;
	}

	const Json* Mixer::selectedGroup(bool controlled) const
	{
		for (const uint64_t channel : selectedChannels())
		{
			// A VCA fader's group is the one it controls, also when it is in another one (nested, p. 518).
			if (const Json* group = controlled ? linkGroup(m_project, channel, "vca").first : nullptr)
				return group;
			if (const Json* group = linkGroup(m_project, channel, "channels").first)
				return group;
		}
		return nullptr;
	}

	void Mixer::linkSelected(const std::string& command)
	{
		const std::map<std::string, bool*> modes = {
			{"suspend", &m_suspended}, {"absolute", &m_absolute}, {"quick", &m_quickLink}};
		if (const auto mode = modes.find(command); mode != modes.end())
		{
			*mode->second = !*mode->second;
			showSelection();
			return;
		}
		const std::vector<uint64_t> channels = selectedChannels();
		if (command == "vca")
		{
			// Add VCA Track to Selected Tracks: the engine links their channels in a group the new VCA fader controls.
			Json tracks = Json::array();
			for (const MixerChannel& channel : m_channels)
				if (channel.track != 0 && std::find(channels.begin(), channels.end(), channel.id) != channels.end())
					tracks.push_back(channel.track);
			if (!tracks.empty())
				m_binding.send("track.add", {{"type", "vca"}, {"tracks", tracks}});
		}
		else if (command == "settings")
		{
			if (const Json* group = selectedGroup(true))
				openLinkSettings(group->at("id").get<uint64_t>());
		}
		else if (const Json* group = command == "link" ? selectedGroup(false) : nullptr)
		{
			// Link on a linked channel unlinks, asking like Unlink Selected Channels when the group has a VCA fader
			// (pp. 459-461).
			sendLeavingVca("linkGroup.remove", {{"group", group->at("id")}}, group->at("vca") != 0);
		}
		else if (!channels.empty())
		{
			openLinkSettings(0, channels);
		}
	}

	void Mixer::applyLinkModes(Json& parameters, bool quick) const
	{
		// Alt held suspends the linking too (p. 460), but for an Alt-click's solo defeat (p. 466).
		if (m_suspended || (m_altHeld && !parameters.contains("soloDefeat")))
			parameters["linked"] = false;
		if (m_absolute)
			parameters["absolute"] = true;
		const uint64_t id = parameters.value("channel", uint64_t{0});
		if (!quick || (!m_quickLink && !m_routeAll) || m_selected.count(id) == 0)
			return;
		std::vector<uint64_t> others = selectedChannels();
		others.erase(std::remove(others.begin(), others.end(), id), others.end());
		if (!others.empty())
			parameters["quickLink"] = std::move(others);
	}

	void Mixer::tintStrip(Rml::Element& strip) const
	{
		const Rml::Element* name = strip.QuerySelector(".mixer-channel-name");
		const std::string color = name != nullptr ? name->GetAttribute<Rml::String>("color", "") : std::string();
		const bool selected = strip.IsClassSet("selected");
		if (!m_colorize || color.empty() || (selected && !m_showSelectedColor))
		{
			strip.RemoveProperty("background-color");
			return;
		}
		// The strength as the alpha; a selected strip's goes the selection brightness of the way on to opaque.
		double alpha = static_cast<double>(m_colorStrength) / 100.0;
		if (selected)
			alpha += (1.0 - alpha) * static_cast<double>(m_selectionBrightness) / 100.0;
		const auto byte = static_cast<size_t>(std::lround(alpha * 255.0));
		const std::string_view digits = "0123456789abcdef";
		strip.SetProperty("background-color", color + digits.at(byte / 16) + digits.at(byte % 16));
	}

	void Mixer::setRouting(const MixerChannel& source, const std::string& param, const std::string& destination)
	{
		const auto route = [&param](const std::string& value)
		{ return param == "input" ? inputRoute(value) : outputRoute(value); };
		const auto answered = [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (!alive.expired() && !result.ok())
				requestProject(); // a refused route restores the list's previous value too
		};
		if ((!m_routeAll && !m_routeIncrement) || m_selected.count(source.id) == 0)
		{
			Json parameters = route(destination);
			parameters["channel"] = source.id;
			applyLinkModes(parameters);
			m_binding.send("channel.set", std::move(parameters), answered);
			return;
		}
		Json commands = Json::array();
		// The opened list defines the sequence. No Bus disconnects the selection, without incrementing. A whole bus
		// goes on with whole busses, one channel of a bus with single channels.
		const bool increment = m_routeIncrement && destination != "0" && !destination.empty();
		widgets::Options destinations = param == "input" ? inputChoices(m_project, source.id, m_strings)
														 : outputChoices(m_project, source.type, source.id, m_strings);
		const auto isSingle = [](const std::string& value) { return value.find(':') != std::string::npos; };
		if (param == "input")
			destinations.erase(std::remove_if(destinations.begin(), destinations.end(),
								   [&](const auto& choice) { return isSingle(choice.first) != isSingle(destination); }),
				destinations.end());
		auto next = std::find_if(destinations.begin(), destinations.end(),
			[&destination](const auto& choice) { return choice.first == destination; });
		for (const MixerChannel& channel : m_channels)
		{
			if (m_selected.count(channel.id) == 0 || channel.channel == nullptr || channel.type == "vca")
				continue;
			// Only audio tracks have Input Routing; MIDI outputs take instruments instead of audio destinations.
			if (param == "input" ? channel.type != "audio" : (channel.type == "midi") != (source.type == "midi"))
				continue;
			std::string value = destination;
			if (increment)
			{
				// Our end-of-list policy: leave later routes unchanged. The manual does not specify this case.
				if (next == destinations.end())
					break;
				value = next->first;
				++next;
			}
			// A selected group keeps its output when the other selected channels are routed into it, as its own
			// list excludes itself. The input lists likewise exclude sources whose audio would come back.
			const widgets::Options choices = param == "input"
				? inputChoices(m_project, channel.id, m_strings)
				: outputChoices(m_project, channel.type, channel.id, m_strings);
			if (std::none_of(
					choices.begin(), choices.end(), [&value](const auto& choice) { return choice.first == value; }))
				continue;
			Json parameters = route(value);
			parameters["channel"] = channel.id;
			applyLinkModes(parameters, false); // the selection takes its routes from here, not from Q-Link
			commands.push_back({{"command", "channel.set"}, {"parameters", std::move(parameters)}});
		}
		if (!commands.empty())
			m_binding.send("history.transaction",
				{{"description",
					 m_strings.text(param == "input" ? "undo.changeInputRouting" : "undo.changeOutputRouting")},
					{"commands", std::move(commands)}},
				answered);
	}

	std::vector<uint64_t> Mixer::selectedTracks() const
	{
		std::map<uint64_t, uint64_t> parents;
		for (const Json& track : m_project.at("tracks"))
			parents[track.at("id").get<uint64_t>()] = track.at("parent").get<uint64_t>();
		std::set<uint64_t> selected;
		for (const MixerChannel& channel : m_channels)
			if (channel.track != 0 && m_selected.count(channel.id) != 0)
				selected.insert(channel.track);
		std::vector<uint64_t> tracks;
		for (const MixerChannel& channel : m_channels)
			if (channel.track != 0 && selected.count(channel.track) != 0)
			{
				// Not one inside another selected folder: moving the folder moves it.
				bool inside = false;
				for (uint64_t up = parents[channel.track]; up != 0 && !inside; up = parents[up])
					inside = selected.count(up) != 0;
				if (!inside)
					tracks.push_back(channel.track);
			}
		return tracks;
	}

	void Mixer::agent(const std::string& agent)
	{
		// The agents that pick channels by their data or connections are the engine's (reference manual p. 456).
		if (agent.rfind("data-", 0) == 0) // data-all, data-cursor or data-locators
		{
			m_binding.send("mixer.showTracksWithData", {{"mixer", m_view}, {"range", agent.substr(5)}});
			return;
		}
		if (agent == "connected")
		{
			// The first selected: the leftmost, as the mixer shows them.
			const auto first = std::find_if(m_channels.begin(), m_channels.end(),
				[this](const MixerChannel& channel) { return m_selected.count(channel.id) != 0; });
			if (first != m_channels.end())
				m_binding.send("mixer.showConnected", {{"mixer", m_view}, {"channel", first->id}});
			return;
		}
		if (agent != "showSelected" && agent != "hideSelected")
			return;
		const bool show = agent == "showSelected";
		for (const MixerChannel& channel : m_channels)
			if ((m_selected.count(channel.id) == 0) == show)
				m_hidden.insert(channel.id);
		sendView({{"hidden", m_hidden}});
	}

	void Mixer::showAgentsMenu()
	{
		const auto menu = std::find_if(m_menus.begin(), m_menus.end(),
			[](const Rml::ObserverPtr<Rml::Element>& each) { return each && each->GetId() == "mixer-agents-menu"; });
		if (menu == m_menus.end())
			return;
		for (const char* name : {"showSelected", "hideSelected", "connected"})
			if (Rml::Element* item = (*menu)->QuerySelector(std::string("[agent=") + name + "]"))
			{
				if (m_selected.empty())
					item->SetAttribute("disabled", "");
				else
					item->RemoveAttribute("disabled");
			}
	}

	// Move Selected Channels (reference manual p. 496): the selected channels move as one block to the position the
	// command names, among the tracks that have a channel, in the mixer's order.
	void Mixer::moveSelected(const std::string& command)
	{
		const std::vector<uint64_t> tracks = selectedTracks();
		if (tracks.empty())
			return;
		if (command == "newFolder")
		{
			m_binding.send("track.add", {{"type", "folder"}, {"tracks", tracks}});
			return;
		}
		std::vector<uint64_t> movable; // the tracks with a channel, in mixer order
		for (const MixerChannel& channel : m_channels)
			if (channel.track != 0)
				movable.push_back(channel.track);
		const auto at = [&movable](uint64_t track) { return std::find(movable.begin(), movable.end(), track); };
		const auto channelOfTrack = [this](uint64_t track)
		{
			const auto found = std::find_if(
				m_channels.begin(), m_channels.end(), [track](const MixerChannel& c) { return c.track == track; });
			return found != m_channels.end() ? found->id : 0;
		};
		const auto first = at(tracks.front());
		const auto last = at(tracks.back());
		if (first == movable.end() || last == movable.end())
			return;
		const size_t i = static_cast<size_t>(first - movable.begin());
		const size_t j = static_cast<size_t>(last - movable.begin());
		if (command == "first" && i != 0)
			dropTracks(channelOfTrack(movable.front()), false);
		else if (command == "last" && j + 1 != movable.size())
			dropTracks(channelOfTrack(movable.back()), true);
		else if (command == "previous" && i > 0)
			dropTracks(channelOfTrack(movable[i - 1]), false);
		else if (command == "next" && j + 1 < movable.size())
			dropTracks(channelOfTrack(movable[j + 1]), true);
	}

	bool Mixer::dropAfter(uint64_t onto) const
	{
		// The dragged channels go after the strip they are dropped on when they came from the left, before it
		// otherwise (reference manual p. 496).
		const auto position = [this](uint64_t id)
		{
			const auto at =
				std::find_if(m_channels.begin(), m_channels.end(), [id](const MixerChannel& c) { return c.id == id; });
			return at == m_channels.end() ? m_channels.size() : static_cast<size_t>(at - m_channels.begin());
		};
		return position(m_dragged) < position(onto);
	}

	// The selected channels take the place of the one they are dropped on (reference manual pp. 496-497): their tracks
	// move into that track's folder, after it when they came from the left, before it otherwise, in one undo step.
	void Mixer::dropTracks(uint64_t onto, bool after)
	{
		const auto find = [this](uint64_t id)
		{
			return std::find_if(
				m_channels.begin(), m_channels.end(), [id](const MixerChannel& c) { return c.id == id; });
		};
		const auto to = find(onto);
		if (to == m_channels.end() || to->track == 0)
			return; // busses keep their places
		const std::vector<uint64_t> moving = selectedTracks();
		const std::set<uint64_t> movingSet(moving.begin(), moving.end());
		if (movingSet.count(to->track) != 0)
			return; // dropped onto one of them
		std::map<uint64_t, uint64_t> parents;
		std::map<uint64_t, std::vector<uint64_t>> children;
		for (const Json& track : m_project.at("tracks"))
		{
			const auto id = track.at("id").get<uint64_t>();
			parents[id] = track.at("parent").get<uint64_t>();
			children[parents[id]].push_back(id);
		}
		const uint64_t parent = parents[to->track];
		// Not into a folder that is itself moved, or into itself.
		for (uint64_t up = parent; up != 0; up = parents[up])
			if (movingSet.count(up) != 0)
				return;
		Json commands = Json::array();
		size_t inserted = 0; // after the anchor: each one goes behind the ones before it
		for (const uint64_t track : moving)
		{
			// Simulates the moves, so that each track.move's index counts the tracks as the moves before left them,
			// as track.move counts it without the moved track.
			std::vector<uint64_t>& from = children[parents[track]];
			from.erase(std::find(from.begin(), from.end(), track));
			std::vector<uint64_t>& into = children[parent];
			const auto at = std::find(into.begin(), into.end(), to->track);
			if (at == into.end())
				continue;
			const auto index = static_cast<size_t>(at - into.begin()) + (after ? 1 + inserted : 0);
			into.insert(into.begin() + static_cast<std::ptrdiff_t>(index), track);
			++inserted;
			commands.push_back(
				{{"command", "track.move"}, {"parameters", {{"track", track}, {"parent", parent}, {"index", index}}}});
		}
		if (!commands.empty())
			m_binding.send("history.transaction",
				{{"description", m_strings.text("undo.moveChannels")}, {"commands", std::move(commands)}});
	}

	void Mixer::showDropLine(uint64_t onto, bool after)
	{
		const auto strip = m_stripOf.find(onto);
		Rml::Element* line = m_dropLine.get();
		if (strip == m_stripOf.end() || line == nullptr || m_strips == nullptr)
		{
			hideDropLine();
			return;
		}
		Rml::Element& target = *strip->second;
		float left = target.GetAbsoluteLeft() - m_strips->GetAbsoluteLeft() + m_strips->GetScrollLeft() +
			(after ? target.GetOffsetWidth() : 0.0F);
		// A strip locked to a side of the fader section is outside the scrolled part: the line stays at its edge.
		left = std::clamp(left, 0.0F, m_strips->GetOffsetWidth());
		line->SetProperty(Rml::PropertyId::Left, Rml::Property(left, Rml::Unit::PX));
		line->SetClass("shown", true);
		m_dropTarget = onto;
		m_dropAfter = after;
		m_dragMoved = true;
	}

	void Mixer::hideDropLine()
	{
		if (Rml::Element* line = m_dropLine.get())
			line->SetClass("shown", false);
		m_dropTarget = 0;
	}

	void Mixer::showFindMenu()
	{
		const auto menu = std::find_if(m_menus.begin(), m_menus.end(),
			[](const Rml::ObserverPtr<Rml::Element>& each) { return each && each->GetId() == "mixer-find-menu"; });
		if (menu == m_menus.end())
			return;
		std::string rml = R"(<input type="text" class="mixer-find-search" placeholder=")" +
			encode(m_strings.text("mixer.search")) + R"("/>)";
		for (const MixerChannel& channel : m_channels)
			if (m_hiddenTypes.count(channel.type) == 0)
				rml += R"(<menuitem find=")" + std::to_string(channel.id) + R"(" data-i18n-user="">)" +
					encode(channel.name) + "</menuitem>";
		(*menu)->SetInnerRML(rml);
	}

	void Mixer::find(const std::string& text)
	{
		const auto menu = std::find_if(m_menus.begin(), m_menus.end(),
			[](const Rml::ObserverPtr<Rml::Element>& each) { return each && each->GetId() == "mixer-find-menu"; });
		if (menu == m_menus.end())
			return;
		for (int i = 0; i < (*menu)->GetNumChildren(); ++i)
			if (Rml::Element* item = (*menu)->GetChild(i); item->HasAttribute("find"))
			{
				// Matched against the names, not the items' RML, where & < > are entities.
				const uint64_t id = idAttribute(*item, "find");
				const auto channel = std::find_if(
					m_channels.begin(), m_channels.end(), [id](const MixerChannel& each) { return each.id == id; });
				item->SetClass("hidden",
					channel == m_channels.end() ||
						gnubase::text::asciiLower(channel->name).find(gnubase::text::asciiLower(text)) ==
							std::string::npos);
			}
	}

	void Mixer::reveal(uint64_t channel)
	{
		if (m_hidden.count(channel) != 0)
			setHidden(channel, false);
		select(channel, false, false); // Find Track/Channel selects the channel it finds (pp. 449-450)
		m_revealing = channel;
		scrollToRevealed();
	}

	void Mixer::scrollToRevealed()
	{
		const auto strip = m_stripOf.find(m_revealing);
		if (strip == m_stripOf.end())
			return;
		if (Rml::ElementDocument* document = strip->second->GetOwnerDocument())
			document->UpdateDocument(); // lays out a strip just made
		strip->second->ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
			Rml::ScrollBehavior::Instant, Rml::ScrollParentage::Closest});
		m_revealing = 0;
	}

	int Mixer::mixerNumber() const
	{
		return m_view.rfind("window", 0) == 0 ? std::stoi(m_view.substr(6)) : 0;
	}

	int Mixer::scrolledChannels() const
	{
		return static_cast<int>(
			std::count(m_shownSides.begin(), m_shownSides.end(), 0)); // the Zones tab's locked ones stay put
	}

	std::vector<int> Mixer::scrolledIndices() const
	{
		std::vector<int> indices;
		for (size_t i = 0; i < m_shown.size() && i < m_shownSides.size(); ++i)
			if (m_shownSides[i] == 0)
				indices.push_back(static_cast<int>(i));
		return indices;
	}

	float Mixer::stripWidth() const
	{
		if (m_strips.get() == nullptr)
			return 0.0F;
		for (size_t i = 0; i < m_shown.size(); ++i)
		{
			if (i >= m_shownSides.size() || m_shownSides[i] != 0)
				continue;
			const auto strip = m_stripOf.find(m_shown[i]);
			if (strip != m_stripOf.end() && strip->second != nullptr)
				return strip->second->GetOffsetWidth();
		}
		return 0.0F;
	}

	int Mixer::firstVisibleChannel() const
	{
		return m_chainStart;
	}

	int Mixer::visibleChannels() const
	{
		const std::vector<int> scrolled = scrolledIndices();
		const auto begin = std::lower_bound(scrolled.begin(), scrolled.end(), m_chainStart);
		if (begin == scrolled.end())
			return 0;
		const float width = stripWidth();
		int fit = m_channelCount;
		if (fit <= 0)
			fit = width > 0.0F && m_strips.get() != nullptr ? static_cast<int>(m_strips->GetClientWidth() / width) : 0;
		const auto end = begin + std::min(fit, static_cast<int>(scrolled.end() - begin));
		const int endChannel = end == scrolled.end() ? static_cast<int>(m_shown.size()) : *end;
		return std::max(0, endChannel - m_chainStart);
	}

	void Mixer::scrollToChannel(int index)
	{
		const float width = stripWidth();
		if (width <= 0.0F || m_strips.get() == nullptr)
			return;
		const std::vector<int> scrolled = scrolledIndices();
		const auto first = std::lower_bound(scrolled.begin(), scrolled.end(), index);
		m_chainStart = std::clamp(index, 0, static_cast<int>(m_shown.size()));
		m_strips->SetScrollLeft(static_cast<float>(first - scrolled.begin()) * width);
	}

	void Mixer::syncChainStart()
	{
		const float width = stripWidth();
		if (width <= 0.0F || m_strips.get() == nullptr)
			return;
		const std::vector<int> scrolled = scrolledIndices();
		if (scrolled.empty())
			return;
		const int pos = std::clamp(
			static_cast<int>(std::lround(m_strips->GetScrollLeft() / width)), 0, static_cast<int>(scrolled.size()));
		m_chainStart = pos < static_cast<int>(scrolled.size()) ? scrolled[pos] : static_cast<int>(m_shown.size());
	}

	void Mixer::showLinkMenu(uint64_t channel, bool vca)
	{
		const auto menu = std::find_if(m_menus.begin(), m_menus.end(),
			[](const Rml::ObserverPtr<Rml::Element>& each) { return each && each->GetId() == "mixer-link-menu"; });
		if (menu == m_menus.end())
			return;
		m_linkChannel = channel;
		m_linkVca = vca;
		const Json* group = linkGroup(m_project, channel, vca ? "vca" : "channels").first;
		const auto item = [](const std::string& link, const std::string& label, bool checked, bool user = false)
		{
			return R"(<menuitem type="toggle" link=")" + link + '"' + (user ? R"( data-i18n-user="")" : "") +
				(checked ? R"( checked="")" : "") + ">" + encode(label) + "</menuitem>";
		};
		const auto t = [this](const char* id) { return encode(m_strings.text(id)); };
		std::string rml;
		if (vca) // the group the VCA fader controls, which the strip's drop-down list picks
		{
			const std::string open = group != nullptr ? "<menuitem" : R"(<menuitem disabled="")";
			rml = open + R"( link="settings">)" + t("mixer.editLinkGroup") + "</menuitem>" + open +
				R"( link="combine">)" + t("mixer.combineAutomation") + "</menuitem>";
		}
		else
		{
			// Unlink Selected Channels unlinks the line's group (p. 459).
			if (group != nullptr)
				rml = R"(<menuitem link="unlink">)" + t("mixer.unlinkSelected") +
					R"(</menuitem><menuitem link="settings">)" + t("mixer.editLinkGroup") + "</menuitem>";
			rml += "<menuitem>" +
				(group != nullptr ? localizedRml(m_strings, "mixer.includedInGroup",
										{{"name", group->at("name").get<std::string>()}})
								  : t("mixer.includedInGroupNone")) +
				"<menu>" + item("0", m_strings.text("mixer.none"), group == nullptr);
			size_t number = 0;
			for (const Json& each : m_project.value("linkGroups", Json::array()))
				if (++number; each.at("vca") != channel) // a VCA fader can't be in the group it controls
					rml += item(each.at("id").dump(), std::to_string(number) + " " + each.at("name").get<std::string>(),
						group != nullptr && each.at("id") == group->at("id"), true);
			rml += "</menu></menuitem>";
		}
		if (group != nullptr)
		{
			const Json& channels = group->at("channels");
			rml += "<menuitem>" + t("mixer.linkedChannels") + "<menu>";
			for (const MixerChannel& linked : m_channels)
				if (std::find(channels.begin(), channels.end(), Json(linked.id)) != channels.end())
					rml += R"(<menuitem disabled="" data-i18n-user="">)" + encode(linked.name) + "</menuitem>";
			rml += "</menu></menuitem>";
		}
		(*menu)->SetInnerRML(rml);
	}

	// Included in Link Group (pp. 460-461) moves the channel into the group chosen, or with None out of its group,
	// which goes with its last channel; Unlink Selected Channels removes the group.
	void Mixer::link(const std::string& item)
	{
		const Json* group = linkGroup(m_project, m_linkChannel, m_linkVca ? "vca" : "channels").first;
		if (item == "settings" || item == "combine")
		{
			if (group != nullptr && item == "settings")
				openLinkSettings(group->at("id").get<uint64_t>());
			else if (group != nullptr) // Combine Automation of VCA and Linked Channels (p. 516)
				m_binding.send("linkGroup.combineAutomation", {{"group", group->at("id")}});
			return;
		}

		// A channel leaving a group with a VCA fader asks whether it keeps the combined automation (p. 461).
		const bool asks = group != nullptr && group->at("vca") != 0;
		if (item == "unlink" || item == "0")
		{
			if (group == nullptr)
				return;
			std::vector<uint64_t> channels = group->at("channels").get<std::vector<uint64_t>>();
			channels.erase(std::remove(channels.begin(), channels.end(), m_linkChannel), channels.end());
			if (item == "unlink" || channels.empty())
				sendLeavingVca("linkGroup.remove", {{"group", group->at("id")}}, asks);
			else
				sendLeavingVca("linkGroup.set", {{"group", group->at("id")}, {"channels", channels}}, asks);
			return;
		}
		for (const Json& each : m_project.value("linkGroups", Json::array()))
			if (each.at("id").dump() == item && (group == nullptr || each.at("id") != group->at("id")))
			{
				std::vector<uint64_t> channels = each.at("channels").get<std::vector<uint64_t>>();
				channels.push_back(m_linkChannel);
				sendLeavingVca("linkGroup.set", {{"group", each.at("id")}, {"channels", channels}}, asks);
			}
	}

	void Mixer::openLinkSettings(uint64_t id, const std::vector<uint64_t>& channels)
	{
		// A new group starts with what one links by default (reference manual p. 458), and without a name, which the
		// engine then gives it.
		Json groups = Json::array({Json{{"id", 0}, {"name", ""}, {"channels", channels}, {"vca", 0}, {"volume", true},
			{"sends", true}, {"routing", true}, {"selection", true}}});
		if (id != 0)
			groups = m_project.value("linkGroups", Json::array());
		const auto group =
			std::find_if(groups.begin(), groups.end(), [id](const Json& each) { return each.at("id") == id; });
		if (m_linkDialog || group == groups.end() || !m_root || m_root->GetContext() == nullptr)
			return;
		m_linkDialogChannels = channels;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("link-group-settings.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_linkDialog = dialog->GetObserverPtr();
		m_linkDialogGroup = id;
		const auto field = [dialog](const std::string& link) { return dialog->QuerySelector("[link=" + link + "]"); };
		if (auto* name = dynamic_cast<Rml::ElementFormControl*>(field("name")))
			name->SetValue(group->at("name").get<std::string>());
		// The VCA faders that can control the group: not those in it (p. 515).
		const Json& linked = group->at("channels");
		widgets::Options faders;
		for (const MixerChannel& channel : m_channels)
			if (channel.type == "vca" && std::find(linked.begin(), linked.end(), Json(channel.id)) == linked.end())
				faders.emplace_back(std::to_string(channel.id), channel.name);
		const auto vca = group->at("vca").get<uint64_t>();
		std::string fader = vca != 0 ? std::to_string(vca) : std::string();
		faders.emplace_back("new", m_strings.text("linkGroup.newVca")); // or a new one (p. 517)
		if (fader.empty())
			fader = faders.front().first;
		if (Rml::Element* select = field("vcaFader"))
		{
			widgets::fill(*select, faders, fader);
			if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(select))
				for (int i = 0; i < list->GetNumOptions(); ++i)
					if (Rml::Element* option = list->GetOption(i);
						option != nullptr && option->GetAttribute<Rml::String>("value", "") != "new")
						option->SetAttribute("data-i18n-user", "");
		}
		for (const std::string link : {"vca", "volume", "pan", "eq", "dynamics", "sends", "inserts", "mute",
				 "automation", "routing", "selection", "record"})
			if (Rml::Element* box = field(link))
			{
				if (link == "vca" ? vca != 0 : group->value(link, false))
					box->SetAttribute("checked", "");
				else
					box->RemoveAttribute("checked");
			}
		showLinkSettings(false);
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->AddEventListener(Rml::EventId::Change, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void Mixer::showLinkSettings(bool vcaChanged)
	{
		Rml::Element* dialog = m_linkDialog.get();
		const Rml::Element* vca = dialog != nullptr ? dialog->QuerySelector("[link=vca]") : nullptr;
		if (vca == nullptr)
			return;
		const bool on = vca->HasAttribute("checked");
		const auto enable = [](Rml::Element* element, bool enabled)
		{
			if (element == nullptr)
				return;
			if (enabled)
				element->RemoveAttribute("disabled");
			else
				element->SetAttribute("disabled", "");
		};
		enable(dialog->QuerySelector("[link=vcaFader]"), on);
		// With a VCA fader, only the sends and the routing stay on (reference manual p. 458): the dialog turns the
		// others off and disables them, and turning Use VCA Fader off again turns the volume back on (p. 517).
		for (const std::string link : {"volume", "pan", "eq", "dynamics", "sends", "inserts", "mute", "automation",
				 "routing", "selection", "record"})
			if (Rml::Element* box = dialog->QuerySelector("[link=" + link + "]"))
			{
				const bool stays = link == "sends" || link == "routing";
				enable(box, stays || !on);
				if (vcaChanged && !stays)
				{
					if (on)
						box->RemoveAttribute("checked");
					else if (link == "volume")
						box->SetAttribute("checked", "");
				}
			}
	}

	// The Channel Latency section and overview (#119, reference manual pp. 498-499): channel.latency for the shown
	// channels and busses, kept in m_latency by channel or bus id.
	void Mixer::requestLatencies()
	{
		std::vector<uint64_t> channels;
		for (const MixerChannel& channel : m_channels)
			if ((channel.channel != nullptr || channel.bus != nullptr) &&
				std::find(m_shown.begin(), m_shown.end(), channel.id) != m_shown.end())
				channels.push_back(channel.id);
		if (channels.empty())
		{
			m_latency.clear();
			showLatencies();
			return;
		}
		m_binding.send("channel.latency", Json{{"channels", std::move(channels)}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_latency.clear();
				for (const Json& channel : result.value.at("channels"))
					m_latency[channel.at("channel").get<uint64_t>()] = channel;
				showLatencies();
			});
	}

	// Each strip's Channel Latency readout, from m_latency: the channel's total latency in ms, with the samples in
	// its tooltip, and the overview button disabled while there is no latency to show (reference manual p. 498).
	void Mixer::showLatencies()
	{
		const Json empty = {{"total", 0}, {"totalMs", 0.0}};
		for (const auto& [id, strip] : m_stripOf)
		{
			Rml::Element* value = strip->QuerySelector(".mixer-latency-value");
			Rml::Element* button = strip->QuerySelector(".mixer-latency-overview");
			if (value == nullptr && button == nullptr)
				continue;
			const auto found = m_latency.find(id);
			const Json& latency = found != m_latency.end() ? found->second : empty;
			if (value != nullptr)
			{
				std::ostringstream text;
				text.imbue(std::locale::classic());
				text << std::fixed << std::setprecision(2) << latency.at("totalMs").get<double>();
				setText(*value, m_strings.text("mixer.milliseconds", {{"value", text.str()}}));
				value->SetAttribute(
					"title", m_strings.plural("mixer.sampleCount", latency.at("total").get<uint64_t>(), {}));
			}
			if (button != nullptr)
			{
				if (latency.at("total").get<uint64_t>() == 0)
					button->SetAttribute("disabled", "");
				else
					button->RemoveAttribute("disabled");
			}
		}
	}

	// Open Channel Latency Overview (reference manual p. 498): the dialog for the channel, filled from
	// channel.latency as it answers.
	void Mixer::openLatencyOverview(uint64_t channel)
	{
		if (m_latencyDialog || !m_root || m_root->GetContext() == nullptr)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("channel-latency.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_latencyDialog = dialog->GetObserverPtr();
		m_latencyDialogChannel = channel;
		if (Rml::Element* bar = dialog->QuerySelector(".dialog-titlebar"))
			if (const auto found = std::find_if(m_channels.begin(), m_channels.end(),
					[channel](const MixerChannel& each) { return each.id == channel; });
				found != m_channels.end())
				bar->SetInnerRML(localizedRml(m_strings, "latency.titleNamed", {{"name", found->name}}));
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_binding.send("channel.latency", Json{{"channels", {channel}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_latencyDialog == nullptr ||
					result.value.at("channels").empty())
					return;
				fillLatencyOverview(result.value.at("channels").at(0));
			});
	}

	// The overview dialog's rows (reference manual p. 499): one per source, with its name, its type, and its latency
	// in ms and samples — the ms value marked (*) when the plugin has a low-latency mode, which constraining switches
	// on, and (**) when it has none, which constraining turns off above the threshold, whether or not it is on —
	// then the total in the table's foot.
	void Mixer::fillLatencyOverview(const Json& latency)
	{
		Rml::Element* dialog = m_latencyDialog.get();
		Rml::Element* body = dialog != nullptr ? dialog->QuerySelector(".latency-rows") : nullptr;
		Rml::Element* foot = dialog != nullptr ? dialog->QuerySelector(".latency-total") : nullptr;
		if (body == nullptr || foot == nullptr)
			return;
		const auto cell = [](std::string& rml, const std::string& text, const char* cls, bool user = false)
		{
			rml += "<td class=\"" + std::string(cls) + "\"" + (user ? " data-i18n-user=\"\"" : "") + ">" +
				encode(text) + "</td>";
		};
		const auto ms = [](double value)
		{
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::fixed << std::setprecision(2) << value;
			return text.str();
		};
		std::string rml;
		for (const Json& source : latency.at("sources"))
		{
			std::string type = m_strings.text("latency.panner");
			std::string msText = ms(source.at("ms").get<double>());
			if (source.at("type") == "insert")
			{
				type = m_strings.text("latency.insert");
				msText += source.value("hasLowLatency", false) ? " (*)" : " (**)";
			}
			else if (source.at("type") == "strip")
			{
				type = m_strings.text("latency.strip");
			}
			rml += "<tr>";
			cell(rml, source.at("name").get<std::string>(), "name", true);
			cell(rml, type, "type");
			cell(rml, msText, "ms");
			cell(rml, std::to_string(source.at("latency").get<uint64_t>()), "samples");
			rml += "</tr>";
		}
		body->SetInnerRML(rml);
		std::string total;
		total += R"(<tr><td class="name">)" + encode(m_strings.text("latency.total")) +
			R"(</td><td class="type"></td><td class="ms">)" + encode(ms(latency.at("totalMs").get<double>())) +
			R"(</td><td class="samples">)" + std::to_string(latency.at("total").get<uint64_t>()) + "</td></tr>";
		foot->SetInnerRML(total);
	}

	void Mixer::linkSettingsEvent(Rml::Event& event)
	{
		Rml::Element* dialog = m_linkDialog.get();
		if (event.GetType() != g_dialogCloseEvent)
		{
			if (const Rml::Element* target = event.GetTargetElement();
				target != nullptr && attribute(*target, "link") == "vca")
				showLinkSettings(true);
			return;
		}
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		dialog->RemoveEventListener(Rml::EventId::Change, this);
		m_linkDialog.reset();
		if (event.GetParameter<Rml::String>("result", "") != "ok")
			return;
		const auto field = [dialog](const std::string& link) { return dialog->QuerySelector("[link=" + link + "]"); };
		const auto checked = [&field](const std::string& link)
		{
			const Rml::Element* box = field(link);
			return box != nullptr && box->HasAttribute("checked");
		};
		// For a new group (m_linkDialogGroup 0) linkGroup.add with the channels it is for.
		const bool add = m_linkDialogGroup == 0;
		Json parameters = add ? Json{{"channels", m_linkDialogChannels}} : Json{{"group", m_linkDialogGroup}};
		if (const auto* name = dynamic_cast<Rml::ElementFormControl*>(field("name"));
			name != nullptr && !name->GetValue().empty())
			parameters["name"] = name->GetValue();
		const auto* fader = dynamic_cast<Rml::ElementFormControl*>(field("vcaFader"));
		const bool vca = checked("vca") && fader != nullptr && !fader->GetValue().empty();
		if (vca && fader->GetValue() == "new")
			parameters["newVca"] = true; // a new VCA fader controls the group (p. 517)
		else if (vca || !add)
			parameters["vca"] = vca ? std::stoull(fader->GetValue()) : 0;
		for (const char* link :
			{"pan", "eq", "dynamics", "sends", "inserts", "mute", "automation", "routing", "selection", "record"})
			parameters[link] = checked(link);
		if (!vca)
			parameters["volume"] = checked("volume");
		// Taking the group from its VCA fader asks whether its channels keep the combined automation (p. 518).
		Json vcaBefore = 0;
		for (const Json& each : m_project.value("linkGroups", Json::array()))
			if (!add && each.at("id") == m_linkDialogGroup)
				vcaBefore = each.at("vca");
		const bool asks = vcaBefore != 0 && parameters.value("vca", Json()) != vcaBefore;
		sendLeavingVca(add ? "linkGroup.add" : "linkGroup.set", std::move(parameters), asks);
	}

	void Mixer::sendLeavingVca(const std::string& command, Json parameters, bool asks)
	{
		if (!asks || m_keepDialog || !m_root || m_root->GetContext() == nullptr)
		{
			if (!asks)
				m_binding.send(command, std::move(parameters));
			return;
		}
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("link-group-automation.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_keepDialog = dialog->GetObserverPtr();
		m_keepCommand = {command, std::move(parameters)};
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void Mixer::keepAutomationEvent(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		m_keepDialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_keepDialog.reset();
		auto [command, parameters] = std::move(m_keepCommand);
		const auto result = event.GetParameter<Rml::String>("result", "");
		if (result == "keep" || result == "revert")
		{
			if (result == "keep")
				parameters["keepAutomation"] = true;
			m_binding.send(command, std::move(parameters));
		}
		else
		{
			requestProject(); // a drop-down that picked the change shows the group it still controls
		}
	}

	void Mixer::OnDetach(Rml::Element* element)
	{
		if (element != m_strips.get())
			return;
		m_strips.reset();
		m_stripOf.clear();
		m_unfilled.clear();
	}

	void Mixer::ProcessEvent(Rml::Event& event)
	{
		if (m_latencyDialog && event.GetCurrentElement() == m_latencyDialog.get())
		{
			if (event.GetType() == g_dialogCloseEvent)
			{
				m_latencyDialog->RemoveEventListener(g_dialogCloseEvent, this);
				m_latencyDialog.reset();
			}
			return;
		}
		if (m_linkDialog && event.GetCurrentElement() == m_linkDialog.get())
		{
			linkSettingsEvent(event);
			return;
		}
		if (m_keepDialog && event.GetCurrentElement() == m_keepDialog.get())
		{
			keepAutomationEvent(event);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Click && target->GetTagName() != "button" &&
			target->GetTagName() != "menuitem")
			if (Rml::Element* button = target->Closest("button, menuitem"))
				target = button;
		if (event.GetId() == Rml::EventId::Scroll && target == m_strips.get())
		{
			// A linked mixer's fader section scrolled: the windows after it move along (reference manual p. 462).
			if (m_actions.link)
				m_actions.link->scrolled(*this);
			return;
		}
		if (event.GetId() == Rml::EventId::Mousedown || event.GetId() == Rml::EventId::Keydown)
		{
			m_routeAll = held(event, "shift_key") && held(event, "alt_key");
			m_routeIncrement = held(event, "shift_key") && !held(event, "alt_key");
			m_altHeld = held(event, "alt_key") && !held(event, "shift_key");
		}
		if (event.GetId() == Rml::EventId::Click && event.GetPhase() == Rml::EventPhase::Capture)
		{
			// RmlUi sends no change when the chosen option already has the list's value, but a shared routing
			// choice still changes the other selected channels. Capture it before the drop-down consumes the click.
			const Rml::Element* option = target->GetTagName() == "option" ? target : target->Closest("option");
			Rml::Element* control = option != nullptr ? option->Closest("select") : nullptr;
			if ((m_routeAll || m_routeIncrement) && control != nullptr && !option->HasAttribute("disabled"))
			{
				const std::string param = attribute(*control, "param");
				const bool same = attribute(*option, "value") == attribute(*control, "value");
				if ((param == "input" || param == "output") && same)
				{
					if (const MixerChannel* channel = channelOf(control))
						setRouting(*channel, param, attribute(*option, "value"));
				}
				else if (m_routeAll && same && param.rfind("directRouting.routes.", 0) == 0 &&
					gnubase::text::endsWith(param, ".destination"))
				{
					// The same destination again for the selected channels (reference manual p. 493).
					if (const MixerChannel* channel = channelOf(control);
						channel != nullptr && channel->channel != nullptr)
					{
						Json parameters = destinationChange(param, attribute(*option, "value"));
						parameters["channel"] = channel->id;
						applyLinkModes(parameters);
						m_binding.send("channel.set", std::move(parameters));
					}
				}
			}
			return;
		}
		switch (event.GetId())
		{
		case Rml::EventId::Change:
			if (target->HasAttribute("trim-toggle"))
			{
				m_binding.send("settings.set",
					{{"key", "mixer.showTrimAutomation"}, {"value", event.GetParameter("value", false)}});
			}
			else if (target->HasAttribute("hardware-route") && !m_updating)
			{
				changeHardwareRoute(*target, event);
			}
			else if (target->HasAttribute("direct-routing"))
			{
				Rml::Element* source = m_directSource.get();
				m_directSource.reset();
				if (source == nullptr || !m_root || !m_root->Contains(source))
					break;
				const MixerChannel* channel = channelOf(source);
				if (channel == nullptr)
					break;
				const bool bus = channel->bus != nullptr;
				Json parameters = {{bus ? "bus" : "channel", channel->id},
					{"directRouting", {{"summing", event.GetParameter("value", true)}}}};
				if (!bus)
					applyLinkModes(parameters); // a link group with Routing, or Shift+Alt, takes it along (p. 494)
				m_binding.send(bus ? "bus.set" : "channel.set", std::move(parameters));
			}
			else if (target->GetId() == "mixer-channel-count") // Set Number of Channels (reference manual p. 448)
			{
				const int count = std::clamp(static_cast<int>(std::lround(event.GetParameter("value", 0.0F))), 1,
					engine::g_mixerMaxChannelCount);
				if (count != m_channelCount)
				{
					m_channelCount = count;
					fitStrips();
					sendView({{"channelCount", count}});
				}
			}
			else if (target->HasAttribute("channel-type"))
			{
				setTypeHidden(attribute(*target, "channel-type"), !event.GetParameter("value", true));
			}
			else if (target->HasAttribute("visibility"))
			{
				const uint64_t id = idAttribute(*target, "visibility");
				setHidden(id, !event.GetParameter("value", true));
				// While Scroll to Selected Channel is on, picking a channel on the Visibility tab that the change
				// shows displays it in the fader section and selects it (reference manual p. 461); hiding one selects
				// nothing.
				if (m_scrollToSelected && event.GetParameter("value", true))
					select(id, false, false);
			}
			else if (target->HasAttribute("zone-lock"))
			{
				// The Zones tab's dot (reference manual pp. 436-437, 443): lock the channel to that side of the
				// fader section, or take it off.
				setLocked(idAttribute(*target, "zone-channel"), attribute(*target, "zone-lock"),
					event.GetParameter("value", true));
			}
			else if (target->IsClassSet("mixer-find-search"))
			{
				find(event.GetParameter<Rml::String>("value", ""));
			}
			else if (attribute(*target, "function") == "follow")
			{
				m_follows = event.GetParameter("value", true);
			}
			else if (attribute(*target, "function") == "constrain") // Constrain Delay Compensation (p. 462)
			{
				m_binding.send(
					"settings.set", {{"key", "audio.constrainLatency"}, {"value", event.GetParameter("value", true)}});
			}
			else if (attribute(*target, "function") == "summing") // Direct Routing: Summing Mode On/Off (p. 462)
			{
				// The selected channels and output busses with direct routing, in one undo step.
				Json commands = Json::array();
				for (const MixerChannel& channel : m_channels)
					if (m_selected.count(channel.id) != 0 && hasDirectRouting(channel))
					{
						const bool bus = channel.channel == nullptr;
						Json parameters = {{bus ? "bus" : "channel", channel.id},
							{"directRouting", {{"summing", event.GetParameter("value", true)}}}};
						if (!bus)
							parameters["linked"] = false;
						commands.push_back({{"command", bus ? "bus.set" : "channel.set"}, {"parameters", parameters}});
					}
				if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description", m_strings.text("undo.changeSummingMode")}, {"commands", std::move(commands)}});
			}
			else if (attribute(*target, "function") == "listenAfterFader") // After Fader Listen Mode (pp. 461-462)
			{
				m_binding.send("controlRoom.set", {{"listenMode", event.GetParameter("value", true) ? "afl" : "pfl"}});
			}
			else if (target->HasAttribute("cue-on")) // Control Room Cue Channels (reference manual p. 462)
			{
				m_binding.send("controlRoom.setChannel",
					{{"type", "cue"}, {"number", idAttribute(*target, "cue-on")},
						{"on", event.GetParameter("value", true)}});
			}
			else if (attribute(*target, "function") == "scrollToSelected") // Scroll to Selected Channel (p. 461)
			{
				m_binding.send("settings.set",
					{{"key", "mixer.scrollToSelectedChannel"}, {"value", event.GetParameter("value", true)}});
			}
			else if (attribute(*target, "function") == "linkMixers") // Link Mixer Windows (p. 462)
			{
				sendView({{"linked", event.GetParameter("value", true)}});
			}
			else if (target->HasAttribute("meter") && attribute(*target, "meter") != "reset")
			{
				m_binding.send("settings.set",
					{{"key", "meter." + attribute(*target, "meter")}, {"value", event.GetParameter("value", true)}});
			}
			else if (target->IsClassSet("mixer-link"))
			{
				// The name typed into the display line (p. 459), which starts with the group's number and the name.
				const MixerChannel* channel = channelOf(target);
				const auto [group, number] = channel != nullptr ? linkGroup(m_project, channel->id, "channels")
																: std::pair<const Json*, size_t>{nullptr, 0};
				auto name = event.GetParameter<Rml::String>("value", "");
				if (const std::string prefix = std::to_string(number) + " "; name.rfind(prefix, 0) == 0)
					name.erase(0, prefix.size());
				if (group != nullptr && !name.empty() && name != group->at("name"))
					m_binding.send("linkGroup.set", {{"group", group->at("id")}, {"name", name}});
			}
			else if (nameOf(target, m_root.get()) == target)
			{
				// The channel's name typed (docs/features/mixer-window.md): the track's, as the track list renames it,
				// or the bus's.
				const MixerChannel* channel =
					target->IsClassSet("settings-name") ? channelOfTrack(m_track) : channelOf(target);
				const auto name = event.GetParameter<Rml::String>("value", "");
				if (channel != nullptr && !name.empty() && name != channel->name && !m_dropping)
				{
					if (channel->bus != nullptr)
						m_binding.send("bus.set", {{"bus", channel->id}, {"name", name}});
					else
						m_binding.send("track.set", {{"track", channel->track}, {"name", name}});
				}
			}
			else if (target->IsClassSet("mixer-vca-group") && !m_updating)
			{
				// Assigns the VCA fader to a link group, or with None takes it from its group (reference manual p.
				// 515).
				if (const MixerChannel* channel = channelOf(target))
				{
					const uint64_t group = std::stoull(event.GetParameter<Rml::String>("value", "0"));
					const Json* controlled = linkGroup(m_project, channel->id, "vca").first;
					// Its channels then leave it: are they to keep the combined automation (p. 516)?
					if (group != 0)
						sendLeavingVca(
							"linkGroup.set", {{"group", group}, {"vca", channel->id}}, controlled != nullptr);
					else if (controlled != nullptr)
						sendLeavingVca("linkGroup.set", {{"group", controlled->at("id")}, {"vca", 0}}, true);
				}
			}
			else if (target->IsClassSet("mixer-volume")) // a volume typed under the fader, which takes it
			{
				Rml::Element* section = target->Closest(".mixer-fader");
				auto* fader = dynamic_cast<widgets::NumberWidget*>(
					section != nullptr ? section->QuerySelector("fader") : nullptr);
				if (fader != nullptr)
					fader->enter(event.GetParameter<Rml::String>("value", ""));
			}
			else if (target->GetTagName() == "fader")
			{
				if (const MixerChannel* channel = channelOf(target)) // a drag is one undo step
				{
					const float volume = event.GetParameter("value", 0.0F);
					showVolume(*target, m_strings); // with the fader, ahead of the engine
					const std::string what = stepKey(m_stepOwner, channel->id, "volume");
					// A bus's fader sends bus.set (reference manual p. 440), a channel's channel.set.
					const bool bus = channel->channel == nullptr;
					Json parameters = bus ? Json{{"bus", channel->id}, {"volume", volume}}
										  : Json{{"channel", channel->id}, {"volume", volume}};
					if (!bus)
						applyLinkModes(parameters);
					m_binding.sendStep(event.GetParameter("gesture", 0), what, m_strings.text("undo.changeVolume"),
						Json::array({Json{{"command", bus ? "bus.set" : "channel.set"}, {"parameters", parameters}}}),
						whenAnswered(what, channel->id));
				}
			}
			else if (target->HasAttribute("control") && attribute(*target, "control").rfind("quickControl-", 0) == 0 &&
				!m_updating)
			{
				changeQuickControl(*target, event);
			}
			else if (target->GetTagName() == "eqdisplay")
			{
				changeEqualizer(*target, event);
			}
			else if (target->GetTagName() == "panner")
			{
				changePanner(*target, event);
			}
			else if (target->HasAttribute("param") && !m_updating)
			{
				if (const MixerChannel* channel = channelOf(target))
				{
					const Rml::Variant* given =
						event.GetParameters().count("value") != 0 ? &event.GetParameters().at("value") : nullptr;
					if (given == nullptr)
						break;
					const std::string param = attribute(*target, "param");
					const bool bus = channel->bus != nullptr;
					const std::string command = bus ? "bus.set" : "channel.set";
					if (param == "input" || param == "output")
					{
						setRouting(*channel, param, given->Get<Rml::String>("0"));
						break;
					}
					if (target->GetTagName() == "select" && given->Get<Rml::String>() == g_addEffect)
					{
						// Add Effect Track to Send; the list shows the send's destination again once the project
						// comes back.
						if (m_actions.addEffectTrack)
							m_actions.addEffectTrack(*target, channel->track, std::stoi(paramPath(param).at(1)));
						requestProject();
						break;
					}
					if (given->GetType() == Rml::Variant::BOOL || target->GetTagName() == "select")
					{
						// A toggle, an EQ band's type, a send's or direct route's destination, or a cut's slope.
						Json parameters;
						if (given->GetType() == Rml::Variant::BOOL)
							parameters = paramChange(param, given->Get<bool>());
						else if (gnubase::text::endsWith(param, ".type") || gnubase::text::endsWith(param, ".panner"))
							parameters = paramChange(param, given->Get<Rml::String>());
						else if (gnubase::text::endsWith(param, ".destination"))
							parameters = destinationChange(param, given->Get<Rml::String>("0"));
						else
							parameters = paramChange(param, std::stoull(given->Get<Rml::String>("0")));
						parameters[bus ? "bus" : "channel"] = channel->id;
						if (!bus)
							applyLinkModes(parameters);
						m_binding.send(command, std::move(parameters));
						break;
					}
					// A knob's or a value field's drag, wheel turns or held arrow key: one undo step. MIDI pan is a
					// MIDI value.
					Json parameters = paramChange(param,
						param == "midiPan" ? Json(std::lround(given->Get<double>())) : Json(given->Get<double>()));
					parameters[bus ? "bus" : "channel"] = channel->id;
					if (!bus)
						applyLinkModes(parameters);
					const std::string what = stepKey(m_stepOwner, channel->id, param);
					m_binding.sendStep(event.GetParameter("gesture", 0), what,
						m_strings.text("undo.changeControl", {{"field", attribute(*target, "title")}}),
						Json::array({Json{{"command", command}, {"parameters", std::move(parameters)}}}),
						whenAnswered(what, channel->id));
				}
			}
			break;
		case Rml::EventId::Click:
			if (attribute(*target, "control") == "sendPanning")
			{
				Rml::Element* section = target->GetParentNode();
				while (section != nullptr && attribute(*section, "section") != "sends")
					section = section->GetParentNode();
				if (section != nullptr)
				{
					const bool panning = !section->IsClassSet("panning");
					section->SetClass("panning", panning);
					target->SetClass("checked", panning);
					Rml::ElementList rows;
					section->QuerySelectorAll(rows, "[send], [send-pan]");
					for (Rml::Element* row : rows)
						row->SetClass("hidden", row->HasAttribute("send-pan") != panning);
				}
			}
			else if (attribute(*target, "control") == "linkSendPanners")
			{
				if (const MixerChannel* channel = channelOf(target); channel != nullptr && channel->channel != nullptr)
				{
					const Json& sends = channel->channel->at("sends");
					const bool linked = std::all_of(
						sends.begin(), sends.end(), [](const Json& send) { return send.value("linkPan", false); });
					Json changes = Json::array();
					for (size_t n = 0; n < sends.size(); ++n)
						changes.push_back({{"send", n + 1}, {"linkPan", !linked}});
					m_binding.send("channel.set", {{"channel", channel->id}, {"sends", std::move(changes)}});
				}
			}
			else if (target->GetId() == "mixer-send-position" || target->GetId() == "mixer-send-add-effect")
			{
				sendMenuClick(target->GetId() == "mixer-send-add-effect");
			}
			else if (const Rml::Element* button = historyButton(*target); button != nullptr)
			{
				// The mixer history's Undo and Redo (reference manual pp. 443-444, 450); the click may be on
				// the button's icon.
				if (!button->HasAttribute("disabled"))
					m_binding.send(button->GetId() == "mixer-undo" ? "mixer.undo" : "mixer.redo");
			}
			else if (m_history && event.GetCurrentElement() == m_history.get())
			{
				// The History tab: a click on a row undoes or redoes up to it (reference manual pp. 443-444).
				if (const Rml::Element* row = closest(target, "mixer-history-step", m_history.get()))
					historyJump(
						attribute(*row, "history-step").empty() ? 0 : std::stoi(attribute(*row, "history-step")));
			}
			else if (m_visibility && event.GetCurrentElement() == m_visibility.get())
			{
				// Sync Visibility of Project and Mixer (reference manual p. 442): one window at a time.
				for (const Rml::Element* up = target; up != nullptr; up = up->GetParentNode())
					if (up->GetId() == "mixer-visibility-sync")
						m_binding.send("trackVisibility.set", {{"sync", m_syncs ? std::string() : m_view}});
			}
			else if (attribute(*target, "agent") == "showAll")
			{
				m_hidden.clear();
				sendView({{"hidden", Json::array()}});
			}
			else if (const std::string agent = attribute(*target, "agent"); !agent.empty())
			{
				if (agent == "undo" || agent == "redo")
					m_binding.send(
						agent == "undo" ? "mixer.undoVisibility" : "mixer.redoVisibility", {{"mixer", m_view}});
				else if (!target->HasAttribute("disabled"))
					this->agent(agent); // the selection's and the data's agents (reference manual p. 456)
			}
			else if (target->HasAttribute("move-selected"))
			{
				moveSelected(attribute(*target, "move-selected")); // Move Selected Channels (p. 496)
			}
			else if (target->HasAttribute("link"))
			{
				link(attribute(*target, "link"));
			}
			else if (target->HasAttribute("link-selected") && !target->HasAttribute("disabled"))
			{
				linkSelected(attribute(*target, "link-selected"));
			}
			else if (target->HasAttribute("add-track"))
			{
				m_binding.send("track.add", {{"type", attribute(*target, "add-track")}});
			}
			else if (target->HasAttribute("find"))
			{
				reveal(idAttribute(*target, "find"));
			}
			else if (const std::string function = attribute(*target, "function");
				(function == "copy" || function == "paste") && !target->HasAttribute("disabled"))
			{
				// The channel settings window's channel, or the first selected channel's and the selected ones.
				const std::vector<uint64_t> channels = settingsChannels();
				if (!channels.empty() && function == "copy")
					m_binding.send("channel.copySettings", {{"channel", channels.front()}});
				else if (!channels.empty())
					m_binding.send("channel.pasteSettings", {{"channels", channels}});
			}
			else if (function == "audioConnections" && m_actions.openAudioConnections)
			{
				m_actions.openAudioConnections(*target);
			}
			else if ((function == "saveChannels" || function == "loadChannels") && !target->HasAttribute("disabled") &&
				m_actions.chooseChannelsFile)
			{
				// Save and Load Selected Channels (reference manual pp. 462-463): the file dialog, then the command
				// with the channels selected now, in the mixer's order.
				const bool save = function == "saveChannels";
				std::vector<uint64_t> channels = settingsChannels();
				if (!channels.empty())
					m_actions.chooseChannelsFile(*target, save,
						[this, alive = std::weak_ptr<bool>(m_alive), save, channels = std::move(channels)](
							const std::string& path)
						{
							if (alive.expired() || path.empty())
								return;
							m_binding.send(save ? "mixer.saveChannels" : "mixer.loadChannels",
								{{"channels", channels}, {"path", path}});
						});
			}
			else if (function == "resetChannels") // Reset Mixer Channels (reference manual p. 462)
			{
				// The selected channels, in the mixer's order, or all when none is selected.
				Json channels = Json::array();
				for (const MixerChannel& channel : m_channels)
					if (m_selected.count(channel.id) != 0)
						channels.push_back(channel.id);
				m_binding.send(
					"mixer.resetChannels", channels.empty() ? Json::object() : Json{{"channels", std::move(channels)}});
			}
			else if (target->HasAttribute("cue-level") || target->HasAttribute("cue-click-pan"))
			{
				// A cue channel's Level or Click Pan of the Control Room Cue Channels submenu (reference manual
				// p. 462): the value dialog asks for it. A cue channel has no pan of its own, only its click's (p.
				// 524).
				const bool level = target->HasAttribute("cue-level");
				openCueValue(static_cast<int>(idAttribute(*target, level ? "cue-level" : "cue-click-pan")),
					level ? "level" : "clickPan");
			}
			else if (target->HasAttribute("zoom") && !target->HasAttribute("disabled"))
			{
				zoom(attribute(*target, "zoom")); // the zoom palette (reference manual p. 448)
			}
			else if (target->HasAttribute("goto"))
			{
				goTo(idAttribute(*target, "goto"));
			}
			else if (target->HasAttribute("edit"))
			{
				if (const MixerChannel* channel = channelOf(target); channel != nullptr && m_actions.editChannel)
					m_actions.editChannel(channel->track);
			}
			else if (target->HasAttribute("latency-overview"))
			{
				// Open Channel Latency Overview (reference manual p. 498).
				if (const MixerChannel* channel = channelOf(target))
					openLatencyOverview(channel->id);
			}
			else if (target->HasAttribute("meter-position"))
			{
				m_binding.send(
					"settings.set", {{"key", "meter.position"}, {"value", attribute(*target, "meter-position")}});
			}
			else if (target->HasAttribute("panner-mode"))
			{
				Rml::Element* source = m_pannerSource.get();
				m_pannerSource.reset();
				if (source != nullptr && m_root && m_root->Contains(source))
					if (const MixerChannel* channel = channelOf(source);
						channel != nullptr && channel->channel != nullptr && channel->channel->at("format") == "stereo")
					{
						const std::string mode = attribute(*target, "panner-mode");
						if (mode != channel->channel->value("panner", std::string("balance")))
						{
							Json parameters = {{"channel", channel->id}, {"panner", mode}};
							applyLinkModes(parameters);
							m_binding.send("channel.set", std::move(parameters));
						}
					}
			}
			else if (target->HasAttribute("quick-controls-view"))
			{
				m_quickControlsView = attribute(*target, "quick-controls-view") == "combined"
					? QuickControlsView::Combined
					: QuickControlsView::Separate;
				showQuickControlsView();
			}
			else if (target->HasAttribute("quick-controls-show-automated"))
			{
				Rml::Element* source = m_quickSource.get();
				m_quickSource.reset();
				if (source != nullptr && m_root && m_root->Contains(source))
				{
					if (const MixerChannel* channel = channelOf(source); channel != nullptr && channel->track != 0)
						showAutomatedQuickControls(channel->track);
				}
			}
			else if (target->HasAttribute("eq-transition")) // EQ/Filter Transition (pp. 461-462)
			{
				m_binding.send(
					"settings.set", {{"key", "audio.eqTransition"}, {"value", attribute(*target, "eq-transition")}});
			}
			else if (target->IsClassSet("mixer-peak") || target->IsClassSet("mixer-clip") ||
				attribute(*target, "meter") == "reset")
			{
				m_binding.send("meter.reset", {{"meters", "channels"}}); // the peak level or a clipping indicator
			}
			else if (target->HasAttribute("deactivate"))
			{
				m_binding.send("channel.deactivateAll", {{"state", attribute(*target, "deactivate")}});
			}
			else if (const Rml::Element* box = closest(target, "mixer-overview-box", m_root.get());
				box != nullptr && target->HasAttribute("overview-channel"))
			{
				// The Channel Overview (reference manual p. 439): a click selects the channel and scrolls the fader
				// section to its strip; Ctrl/Cmd-click toggles it, Shift-click selects the range from the anchor.
				const uint64_t id = idAttribute(*target, "overview-channel");
				if (held(event, "ctrl_key") || held(event, "meta_key"))
					select(id, true, false);
				else if (held(event, "shift_key"))
					select(id, false, true);
				else
					select(id, false, false);
				m_revealing = id;
				scrollToRevealed();
				target->ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
					Rml::ScrollBehavior::Instant, Rml::ScrollParentage::Closest});
			}
			else if (target->HasAttribute("bridge-type"))
			{
				// The Meter Bridge's context menu (reference manual p. 439): PPM or Wave.
				const std::string type = attribute(*target, "bridge-type");
				if (type != m_bridgeType)
					m_binding.send("settings.set", {{"key", "mixer.meterBridgeType"}, {"value", type}});
			}
			else if (Rml::Element* controlElement = controlOf(target, m_root.get()))
			{
				const MixerChannel* channel = channelOf(controlElement);
				const std::string control = channel != nullptr ? attribute(*controlElement, "control") : "";
				// An input or output bus has Read and Write for its section parameters' lanes (#2339).
				const bool busAutomation =
					channel != nullptr && channel->bus != nullptr && (control == "read" || control == "write");
				if (channel != nullptr && (channel->channel != nullptr || busAutomation))
				{
					if (control.rfind("inserts-", 0) == 0)
						break; // the shared insert rack handles its own controls
					if (control == "read" && (channel->track != 0 || busAutomation))
					{
						// Every lane of the track reads, or none does, in one undo step (reference manual p. 870).
						const Json automation = m_project.value("automation", Json::array());
						bool any = false;
						bool allRead = true;
						for (const Json& lane : automation)
							if (ownsLane(*channel, lane))
							{
								any = true;
								allRead = allRead && lane.value("read", false);
							}
						if (any)
						{
							Json commands = Json::array();
							for (const Json& lane : automation)
								if (ownsLane(*channel, lane))
									commands.push_back({{"command", "automationLane.set"},
										{"parameters", {{"lane", lane.at("id")}, {"read", !allRead}}}});
							m_binding.send("history.transaction",
								{{"description", m_strings.text("undo.readAutomation")},
									{"commands", std::move(commands)}});
						}
					}
					// Write Automation (reference manual pp. 870-872): a click while a pass runs punches it out;
					// otherwise W switches the track's or the bus's write enable, which turns reading on for its lanes
					// (p. 871).
					else if (control == "write" && (channel->track != 0 || busAutomation))
					{
						if (controlElement->IsClassSet("writing"))
							m_binding.send("automation.punchOut",
								channel->bus != nullptr ? Json{{"bus", channel->id}} : Json{{"track", channel->track}});
						else if (channel->bus != nullptr)
							m_binding.send(
								"bus.set", {{"bus", channel->id}, {"writeAutomation", !channel->writeAutomation}});
						else
							m_binding.send("track.set",
								{{"track", channel->track}, {"writeAutomation", !channel->writeAutomation}});
					}
					// Trim Automation (reference manual p. 888): switches the track's own trim mode.
					else if (control == "trim" && channel->track != 0)
					{
						if (!controlElement->HasAttribute("disabled"))
							m_binding.send(
								"track.set", {{"track", channel->track}, {"trimAutomation", !channel->trimAutomation}});
					}
					// Channel Configuration (reference manual p. 209) switches the channel between mono and
					// stereo; the button is disabled where it can't.
					else if (control == "channelConfiguration")
					{
						if (!controlElement->HasAttribute("disabled"))
							m_binding.send("channel.switchMonoStereo", {{"channel", channel->id}});
					}
					// Freeze Channel (reference manual pp. 220, 991-993) goes to the strip's track, through the app's
					// freeze or unfreeze options.
					else if (control == "freeze")
					{
						if (channel->track != 0 && m_actions.freezeChannel)
							m_actions.freezeChannel(*controlElement, channel->track);
					}
					else
					{
						// Mute and Solo go from what their buttons show and show the click at once, as the track list's
						// do (#1880). Solo: Ctrl-click (Cmd on macOS) solos exclusively, Alt-click and click and hold
						// switch solo defeat (p. 466).
						const bool toggle = control == "mute" || control == "solo";
						Json parameters;
						bool checked = false;
						bool defeated = false;
						if (toggle)
						{
							const bool on = controlElement->IsClassSet("checked");
							if (control == "solo")
							{
								const bool nowDefeated = controlElement->IsClassSet("defeated");
								parameters = soloClick({{"solo", on}, {"soloDefeat", nowDefeated}},
									held(event, "ctrl_key") || held(event, "meta_key"),
									held(event, "alt_key") || m_soloHold.held(*controlElement));
								checked = parameters.value("solo", on);
								defeated = parameters.value("soloDefeat", nowDefeated);
							}
							else
							{
								checked = !on;
								parameters = {{control, checked}};
							}
						}
						else
						{
							parameters = {{control, !channel->channel->at(control).get<bool>()}};
						}
						parameters["channel"] = channel->id;
						applyLinkModes(parameters);
						std::function<void(const engine::Result&)> done;
						if (toggle)
							done = showClick(*controlElement, channel->id, control, checked, defeated);
						m_binding.send("channel.set", std::move(parameters), std::move(done));
					}
				}
			}
			break;
		case Rml::EventId::Dblclick:
			// A double click with a modifier key on the display line opens the Link Group Settings dialog (p. 459)
			// instead of typing the group's name, the text display's default action.
			if (Rml::Element* line = closest(target, "mixer-link", m_root.get()); line != nullptr &&
				(held(event, "ctrl_key") || held(event, "meta_key") || held(event, "alt_key") ||
					held(event, "shift_key")))
			{
				if (const MixerChannel* channel = channelOf(line))
					if (const Json* group = linkGroup(m_project, channel->id, "channels").first)
					{
						event.StopPropagation();
						openLinkSettings(group->at("id").get<uint64_t>());
					}
				break;
			}
			if (Rml::Element* picture = closest(target, "mixer-picture", m_root.get()))
			{
				if (const MixerChannel* channel = channelOf(picture); channel != nullptr && channel->track != 0)
					if (m_actions.choosePicture)
					{
						std::vector<uint64_t> tracks{channel->track};
						if (held(event, "shift_key"))
						{
							const std::vector<uint64_t> selected = selectedTracks();
							if (std::find(selected.begin(), selected.end(), channel->track) != selected.end())
								tracks = selected;
						}
						m_actions.choosePicture(*target, tracks);
					}
			}
			// A double click on a strip's panner miniature opens the panner's window (p. 815), also on a send's,
			// not on a speaker button: two clicks there solo, mute or disable the speaker instead (p. 829).
			else if (const Rml::Element* view = pannerViewAt(*target);
				view != nullptr && !target->HasAttribute("speaker"))
			{
				if (const MixerChannel* channel = channelOf(target); channel != nullptr && channel->channel != nullptr)
				{
					if (m_actions.openPanner)
						m_actions.openPanner(pannerSource(*view, channel->id));
				}
			}
			break;
		case Rml::EventId::Mousedown:
		{
			const int button = event.GetParameter<int>("button", 0);
			if (button == 1)
			{
				m_quickSource.reset();
				if (Rml::Element* header = closest(target, "mixer-quick-controls-header", m_root.get()))
					m_quickSource = header->GetObserverPtr();
				if (Rml::Element* section = closest(target, "mixer-direct-routing", m_root.get()))
					showDirectRoutingMenu(*section);
			}
			if (button == 1)
				if (Rml::Element* row = closest(target, "mixer-row", m_root.get());
					row != nullptr && row->HasAttribute("send"))
					showSendMenu(*row);
			if (button == 1)
				if (Rml::Element* pan = closest(target, "mixer-pan", m_root.get()))
					showPannerMenu(*pan);
			if (button == 1)
				showModulatorMenu(*target);
			if (Rml::Element* control = target->GetTagName() == "select" ? target : target->Closest("select");
				button == 0 && control != nullptr &&
				(attribute(*control, "param") == "input" || attribute(*control, "param") == "output"))
			{
				// Using a selected channel's routing controls keeps the selection, including on the option press:
				// Shift here is a routing modifier, rather than a new range selection.
				m_pressed = 0;
				m_dragged = 0;
				if (const MixerChannel* channel = channelOf(control);
					channel != nullptr && m_selected.count(channel->id) == 0)
					select(channel->id, false, false);
				break;
			}
			const Rml::Element* strip = closest(target, "mixer-channel", m_root.get());
			Rml::Element* soloButton = target->HasAttribute("control") && attribute(*target, "control") == "solo"
				? target
				: target->Closest("[control=solo]");
			// Select Channel/Track on Solo off (reference manual p. 1600): a click on Solo leaves the selection as it
			// is.
			if (strip != nullptr && button == 0 && soloButton != nullptr && !m_selectOnSolo &&
				strip->Contains(soloButton))
			{
				m_pressed = 0;
				m_pressedPlain = false;
				m_pressedSelected = false;
			}
			// With Q-Link on or Shift+Alt held (p. 461), pressing a selected channel's controls keeps the selection
			// that their changes go on to.
			else if (strip != nullptr && (m_quickLink || m_routeAll) &&
				m_selected.count(idAttribute(*strip, "channel")) != 0 &&
				closest(target, "mixer-channel-name", m_root.get()) == nullptr)
			{
				m_pressed = 0;
			}
			else if (strip != nullptr && held(event, "shift_key") &&
				m_selected.count(idAttribute(*strip, "channel")) != 0 &&
				closest(target, "mixer-picture", m_root.get()) != nullptr)
			{
				// Shift with a double click on a selected channel's picture section gives the picture to all selected
				// channels (reference manual p. 467): the press leaves the selection as it is.
				m_pressed = 0;
				m_pressedPlain = false;
				m_pressedSelected = false;
			}
			else if (strip != nullptr)
			{
				// A click selects the channel, Ctrl/Cmd-click toggles it, Shift-click the range from the anchor; a
				// right click on one that isn't selected selects it alone, for the context menu (pp. 219, 496). A
				// plain press on one that is selected keeps the selection, until the release tells it was no drag.
				const uint64_t id = idAttribute(*strip, "channel");
				m_pressed = button == 0 ? id : 0;
				m_pressedPlain =
					button == 0 && !held(event, "ctrl_key") && !held(event, "meta_key") && !held(event, "shift_key");
				m_pressedSelected = m_selected.count(id) != 0;
				m_dragMoved = false;
				if (button == 1)
				{
					if (!m_pressedSelected)
						select(id, false, false);
				}
				else if (button == 0)
				{
					if (held(event, "ctrl_key") || held(event, "meta_key"))
						select(id, true, false);
					else if (held(event, "shift_key"))
						select(id, false, true);
					else if (!m_pressedSelected)
						select(id, false, false);
				}
			}
			else if (button == 0 && m_faderSection && m_faderSection->Contains(target))
			{
				m_pressed = 0;
				m_selected.clear(); // a click in the fader section outside the strips
				showSelection();
				reportSelection();
			}
			const Rml::Element* name = closest(target, "mixer-channel-name", m_root.get());
			const MixerChannel* channel = name != nullptr ? channelOf(target) : nullptr;
			// A drag in a name being typed selects its text.
			m_dragged = channel != nullptr && !name->IsClassSet("editing") ? channel->id : 0;
			// Dragging a channel that isn't selected moves it alone; a Ctrl/Cmd-click that took it out of the
			// selection leaves it out.
			if (channel != nullptr && button == 0 && m_selected.count(channel->id) == 0 && !held(event, "ctrl_key") &&
				!held(event, "meta_key"))
				select(channel->id, false, false);
			m_soloHold.pressed(target);
			if (target->GetId() == "mixer-find" ||
				(target->GetParentNode() != nullptr && target->GetParentNode()->GetId() == "mixer-find"))
				showFindMenu(); // before the popup behavior opens it on the click
			if (target->GetId() == "mixer-agents" ||
				(target->GetParentNode() != nullptr && target->GetParentNode()->GetId() == "mixer-agents"))
				showAgentsMenu(); // the selection agents are disabled while nothing is selected
			if (target->GetId() == "mixer-functions" ||
				(target->GetParentNode() != nullptr && target->GetParentNode()->GetId() == "mixer-functions"))
				showFunctions(); // Copy and Paste are disabled without a selected channel that has settings
			// The press fills the display line's or the VCA fader's menu, which the popup behavior opens on the click,
			// as the list editor's menus do.
			if (Rml::Element* line = closest(target, "mixer-link", m_root.get()); line != nullptr && button == 0)
				if (const MixerChannel* pressed = channelOf(line); pressed != nullptr && pressed->channel != nullptr)
					showLinkMenu(pressed->id);
			if (Rml::Element* vcaButton = closest(target, "mixer-vca-menu", m_root.get());
				vcaButton != nullptr && event.GetParameter<int>("button", 0) == 0)
				if (const MixerChannel* pressed = channelOf(vcaButton))
					showLinkMenu(pressed->id, true);
			break;
		}
		case Rml::EventId::Mousemove:
			if (m_dragged == 0)
				break;
			// The green line where the dragged channels go (reference manual p. 496).
			if (const Rml::Element* strip = closest(target, "mixer-channel", m_faderSection.get()))
			{
				const uint64_t onto = idAttribute(*strip, "channel");
				if (onto != m_dragged)
					showDropLine(onto, dropAfter(onto));
				else
					hideDropLine();
			}
			else
			{
				hideDropLine();
			}
			break;
		case Rml::EventId::Mouseup: // anywhere in the window
			if (event.GetParameter<int>("button", 0) == 0 && m_pressed != 0 && m_pressedPlain && m_pressedSelected &&
				!m_dragMoved)
				select(m_pressed, false, false); // a click on a selected channel selects it alone
			m_pressed = 0;
			if (m_dragged != 0)
			{
				uint64_t onto = m_dropTarget;
				bool after = m_dropAfter;
				if (onto == 0 && m_root && m_root->Contains(target))
					if (const MixerChannel* channel = channelOf(target))
					{
						onto = channel->id;
						after = dropAfter(onto);
					}
				if (onto != 0)
					dropTracks(onto, after);
				hideDropLine();
				m_dragged = 0;
			}
			break;
		case Rml::EventId::Keydown:
			// Escape closes the notepad (reference manual p. 498), keeping what was typed.
			if (target->IsClassSet("mixer-notes-field") &&
				event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
			{
				target->Blur();
				event.StopPropagation();
			}
			break;
		case Rml::EventId::Dragstart:
		case Rml::EventId::Drag:
			historyDrag(event); // the History tab's line (reference manual pp. 443-444)
			break;
		case Rml::EventId::Dragend:
			if (m_historyDragging)
				historyDrag(event);
			// The fader may show a value that came during the drag now.
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->GetTagName() == "fader")
				{
					showVolume(*up, m_strings);
					break;
				}
			break;
		case Rml::EventId::Blur:
			if (target->IsClassSet("mixer-notes-field") && !m_dropping)
				if (const MixerChannel* channel = channelOf(target); channel != nullptr && channel->channel != nullptr)
					if (auto* field = dynamic_cast<Rml::ElementFormControl*>(target);
						field != nullptr && field->GetValue() != channel->channel->value("notes", std::string()))
						m_binding.send("channel.set", {{"channel", channel->id}, {"notes", field->GetValue()}});
			break;
		default:
			break;
		}
	}

	void MixerLink::add(Mixer& mixer)
	{
		m_mixers.erase(std::remove(m_mixers.begin(), m_mixers.end(), &mixer), m_mixers.end());
		m_mixers.push_back(&mixer);
		std::sort(m_mixers.begin(), m_mixers.end(),
			[](const Mixer* a, const Mixer* b) { return a->mixerNumber() < b->mixerNumber(); });
		update();
	}

	void MixerLink::remove(Mixer& mixer)
	{
		m_mixers.erase(std::remove(m_mixers.begin(), m_mixers.end(), &mixer), m_mixers.end());
		update();
	}

	void MixerLink::update()
	{
		if (m_aligning)
			return;
		// The first linked window keeps its place; the others continue from it.
		for (Mixer* mixer : m_mixers)
			if (mixer->m_linked && mixer->m_kind == MixerKind::Window)
			{
				mixer->syncChainStart();
				align(mixer->firstVisibleChannel());
				return;
			}
	}

	void MixerLink::scrolled(Mixer& from)
	{
		if (m_aligning || !from.m_linked)
			return;
		from.syncChainStart();
		int before = 0;
		for (const Mixer* mixer : m_mixers)
		{
			if (mixer == &from)
				break;
			if (mixer->m_linked)
				before += mixer->visibleChannels();
		}
		align(from.firstVisibleChannel() - before);
	}

	void MixerLink::align(int start)
	{
		if (m_aligning)
			return;
		m_aligning = true;
		int next = std::max(0, start);
		for (Mixer* mixer : m_mixers)
		{
			if (!mixer->m_linked || mixer->m_kind != MixerKind::Window)
				continue;
			mixer->scrollToChannel(next);
			next = mixer->firstVisibleChannel() + mixer->visibleChannels();
		}
		m_aligning = false;
	}
}
