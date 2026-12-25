// SPDX-License-Identifier: GPL-3.0-or-later
// Fades and crossfades (#138): audioEvent.setFades, clip.setFades, crossfade.set, crossfade.remove, autoFades.set,
// the Fades menu's range.fades, event.crossfade and event.removeFades, and the crossfade editor's crossfade.nudge.
// Like every command that changes the project, each is one undo step and changes nothing if it fails
// (ProjectModel::add). Playback applies them (makePlaylist in src/engine/audio/playback.cpp).
#include "engine/audio/fades.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/rulepresets.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		template <typename Map> auto& find(Map& objects, const Json& parameters, const char* key, const char* what)
		{
			const auto id = parameters.at(key).get<ObjectId>();
			const auto found = objects.find(id);
			require(found != objects.end(), std::string("no ") + what + " " + idText(id));
			return found->second;
		}

		// A fade with what the parameter changes; lengths in sample frames.
		Fade fade(const Json& parameters, const char* key, const Fade& current)
		{
			if (!parameters.contains(key))
				return current;
			Fade result;
			try
			{
				result = fadeFromJson(parameters.at(key), current);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(std::string(key) + ": " + error.what());
			}
			require(result.length >= 0, std::string(key) + ".length must not be negative");
			return result;
		}

		// The parameters of a crossfade's fade in and, after them, of its fade out.
		struct CurveKeys
		{
			const char* in;
			const char* out;
		};
		constexpr std::array<CurveKeys, 3> g_curveKeys = {
			{{"shape", "outShape"}, {"points", "outPoints"}, {"interpolation", "outInterpolation"}}};

		// A crossfade's fade in or fade out with what the parameters change of its curve.
		Fade curve(const Json& parameters, bool out, const Fade& current)
		{
			Json changes = Json::object();
			for (const auto& [inKey, outKey] : g_curveKeys)
				if (parameters.contains(out ? outKey : inKey))
					changes[inKey] = parameters.at(out ? outKey : inKey);
			try
			{
				return fadeFromJson(changes, current);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(std::string(out ? "the fade out: " : "the fade in: ") + error.what());
			}
		}

		// Fades that no longer fit, as a warped event's after a tempo change, may still change as long as they don't
		// grow together.
		void checkFades(const Fade& in, const Fade& out, const Fade& wasIn, const Fade& wasOut, time::Samples length,
			const std::string& what)
		{
			require(in.length + out.length <= std::max(length, wasIn.length + wasOut.length),
				"the fade in and the fade out together must fit into the " + what + " (" + std::to_string(length) +
					" sample frames)");
		}

		Json setEventFades(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AudioEvent& event = find(project.audioEvents, parameters, "event", "audio event");
			const Fade in = fade(parameters, "fadeIn", event.fadeIn);
			const Fade out = fade(parameters, "fadeOut", event.fadeOut);
			checkFades(in, out, event.fadeIn, event.fadeOut, fadeRoom(project, event), "event");
			event.fadeIn = in;
			event.fadeOut = out;
			Json result = {{"event", toJson(event)}};
			context.emit("audioEvent.changed", result);
			if (!parameters.value("wholeGroups", false) || event.group == 0 || project.inEditGroup(event.track))
				return result;
			// The other audio events of its group (#2908) get the same fades, as long in seconds, as far as they fit.
			const auto rate = [&project](const AudioEvent& of)
			{ return project.media.at(project.clips.at(of.clip).media).sampleRate; };
			for (auto& [id, mate] : project.audioEvents)
			{
				if (mate.group != event.group || id == event.id || project.inEditGroup(mate.track))
					continue;
				const time::Samples room = fadeRoom(project, mate);
				for (const auto& [key, own, other] : {std::tuple{"fadeIn", &AudioEvent::fadeIn, &AudioEvent::fadeOut},
						 std::tuple{"fadeOut", &AudioEvent::fadeOut, &AudioEvent::fadeIn}})
				{
					if (!parameters.contains(key))
						continue;
					Fade changed = fade(parameters, key, mate.*own);
					if (parameters.at(key).contains("length"))
						changed.length = std::llround(static_cast<double>(changed.length) * rate(mate) / rate(event));
					changed.length = std::clamp<time::Samples>(
						changed.length, 0, std::max<time::Samples>(room - (mate.*other).length, 0));
					mate.*own = changed;
				}
				context.emit("audioEvent.changed", {{"event", toJson(mate)}});
			}
			return result;
		}

		Json setClipFades(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Clip& clip = find(project.clips, parameters, "clip", "clip");
			const Fade in = fade(parameters, "fadeIn", clip.fadeIn);
			const Fade out = fade(parameters, "fadeOut", clip.fadeOut);
			checkFades(in, out, clip.fadeIn, clip.fadeOut, project.media.at(clip.media).length, "clip");
			clip.fadeIn = in;
			clip.fadeOut = out;
			Json result = {{"clip", toJson(project, clip)}};
			context.emit("clip.changed", result);
			return result;
		}

		// Clears the crossfades into and out of an event.
		void clearCrossfades(Project& project, ObjectId id, CommandContext& context)
		{
			for (auto& [eventId, event] : project.audioEvents)
				if (event.crossfade.from == id || (eventId == id && event.crossfade.from != 0))
				{
					event.crossfade = Crossfade();
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
				}
		}

		// New crossfades are the default crossfade (the user setting editing.defaultCrossfade, reference manual p.
		// 391), with its points as crossfade.set has them: equal gain mirrors the fade in's, equal power has none.
		Crossfade defaultCrossfade(CommandContext& context)
		{
			const Json made = context.call("settings.get", {{"key", "editing.defaultCrossfade"}}).at("value");
			Crossfade fresh;
			fresh.mode = crossfadeModeFromName(made.at("mode").get<std::string>()).value_or(fresh.mode);
			fresh.shape = fadeShapeFromName(made.at("shape").get<std::string>()).value_or(fresh.shape);
			fresh.outShape = fadeShapeFromName(made.at("outShape").get<std::string>()).value_or(fresh.outShape);
			// Its splice points, the middle where the setting has none.
			for (const auto& [key, splicePoint] : {std::pair<const char*, double*>{"splicePoint", &fresh.splicePoint},
					 {"outSplicePoint", &fresh.outSplicePoint}})
			{
				*splicePoint = made.value(key, 0.5);
				require(*splicePoint > 0.0 && *splicePoint < 1.0,
					std::string("editing.defaultCrossfade: ") + key + " must be between 0 and 1");
			}
			// Equal gain and equal power give the fade out the fade in's splice point, as its curve follows the fade
			// in's; only a custom crossfade keeps splice points of its own.
			if (fresh.mode != CrossfadeMode::Custom)
				fresh.outSplicePoint = fresh.splicePoint;
			if (fresh.mode == CrossfadeMode::EqualPower)
				return fresh;
			const auto curveOf = [&made](const char* points, const char* interpolation)
			{
				Json fade = Json::object();
				if (made.contains(points))
					fade["points"] = made.at(points);
				if (made.contains(interpolation))
					fade["interpolation"] = made.at(interpolation);
				try
				{
					return fadeFromJson(fade);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(std::string("editing.defaultCrossfade: ") + error.what());
				}
			};
			const Fade in = curveOf("points", "interpolation");
			const Fade out = fresh.mode == CrossfadeMode::Custom ? curveOf("outPoints", "outInterpolation") : Fade();
			fresh.points = in.points;
			fresh.interpolation = in.interpolation;
			fresh.outPoints = fresh.mode == CrossfadeMode::Custom ? out.points : mirroredPoints(in.points);
			fresh.outInterpolation = fresh.mode == CrossfadeMode::Custom ? out.interpolation : in.interpolation;
			return fresh;
		}

		// Two events that don't overlap but whose clips do are lengthened until they overlap, by the default
		// crossfade's length centred where they meet, or over the range (reference manual p. 388); as far as the
		// clips reach, and only longer. Returns whether they overlap now.
		bool lengthen(Project& project, ProjectModel& model, AudioEvent& from, AudioEvent& to,
			const std::optional<std::pair<time::Samples, time::Samples>>& range, CommandContext& context)
		{
			if (isLocked(project, from) || isLocked(project, to) || from.part != to.part || from.lane != to.lane)
				return false;
			const EventSpan out = eventSpan(project, from);
			const EventSpan in = eventSpan(project, to);
			// A range lengthens them only where it reaches across where they meet, or the gap between them.
			if (range && (range->first > in.start || range->second < out.end))
				return false;
			const auto media = static_cast<double>(project.media.at(project.clips.at(from.clip).media).length);
			const time::Samples first = std::max<time::Samples>(
				out.start + 1, in.start + std::llround(eventSamples(project, to, -static_cast<double>(to.offset))));
			const time::Samples last = std::min<time::Samples>(in.end - 1,
				out.start + std::llround(eventSamples(project, from, media - static_cast<double>(from.offset))));
			time::Samples start = 0;
			time::Samples end = 0;
			if (range)
			{
				std::tie(start, end) = *range;
			}
			else
			{
				const double seconds = context.call("settings.get", {{"key", "editing.defaultCrossfade"}})
										   .at("value")
										   .value("length", 0.01);
				const auto length = static_cast<time::Samples>(std::llround(seconds * project.sampleRate));
				start = std::max(first, (out.end + in.start - length) / 2);
				end = std::min(last, start + length);
				start = std::max(first, end - length);
			}
			start = std::min(std::max(start, first), in.start);
			end = std::max(std::min(end, last), out.end);
			if (start >= end)
				return false;
			if (end > out.end)
				model.runEdit("event.resize", project,
					{{"events", {from.id}}, {"edge", "end"}, {"delta", end - out.end}}, context);
			if (start < in.start)
				model.runEdit("event.resize", project,
					{{"events", {to.id}}, {"edge", "start"}, {"delta", start - in.start}}, context);
			return true;
		}

		Json setCrossfade(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const AudioEvent& from = find(project.audioEvents, parameters, "from", "audio event");
			AudioEvent& to = find(project.audioEvents, parameters, "to", "audio event");
			require(from.id != to.id, "an event can't crossfade with itself");
			require(from.track == to.track, "crossfades are between events on the same track");
			const EventSpan out = eventSpan(project, from);
			const EventSpan in = eventSpan(project, to);
			require(out.start < in.start && in.start < out.end && out.end <= in.end,
				"event " + idText(to.id) + " must start inside event " + idText(from.id) + " and end after it");

			// A crossfade that is there already keeps what the parameters don't change; a new one without a mode is the
			// default crossfade.
			Crossfade crossfade = to.crossfade;
			if (to.crossfade.from != from.id)
				crossfade = parameters.contains("mode") ? Crossfade() : defaultCrossfade(context);
			crossfade.from = from.id;
			if (parameters.contains("mode"))
			{
				const auto mode = crossfadeModeFromName(parameters.at("mode").get<std::string>());
				if (!mode)
					throw CommandError("unknown crossfade mode " + parameters.at("mode").dump());
				crossfade.mode = *mode;
			}
			// Each fade's curve: a shape, or points with their interpolation, as a fade's (audioEvent.setFades).
			const auto given = [&parameters](bool out)
			{
				return std::any_of(g_curveKeys.begin(), g_curveKeys.end(),
					[&](const CurveKeys& keys) { return parameters.contains(out ? keys.out : keys.in); });
			};
			Fade fadeIn = crossfadeCurve(crossfade, false);
			Fade fadeOut = crossfadeCurve(crossfade, true);
			switch (crossfade.mode)
			{
			case CrossfadeMode::EqualPower:
				require(!given(false) && !given(true),
					"equal power crossfades are quarter sines; curves are for equal gain and custom ones");
				fadeIn = shapedFade(FadeShape::EqualPower);
				fadeOut = fadeIn;
				break;
			case CrossfadeMode::EqualGain:
				require(!given(true),
					"an equal gain crossfade's fade out mirrors its fade in; outShape, outPoints and outInterpolation "
					"are for custom ones");
				fadeIn = curve(parameters, false, fadeIn);
				fadeOut = shapedFade(FadeShape::Linear);
				if (!mirrorShape(fadeIn.shape, fadeOut.shape))
				{
					require(!parameters.contains("shape"),
						"an equal gain crossfade is linear, exponential, logarithmic or sCurve");
					fadeIn.shape = FadeShape::Linear;
					fadeOut.shape = FadeShape::Linear;
				}
				fadeOut.points = mirroredPoints(fadeIn.points);
				fadeOut.interpolation = fadeIn.interpolation;
				break;
			case CrossfadeMode::Custom:
				fadeIn = curve(parameters, false, fadeIn);
				fadeOut = curve(parameters, true, fadeOut);
				break;
			}
			crossfade.shape = fadeIn.shape;
			crossfade.points = fadeIn.points;
			crossfade.interpolation = fadeIn.interpolation;
			crossfade.outShape = fadeOut.shape;
			crossfade.outPoints = fadeOut.points;
			crossfade.outInterpolation = fadeOut.interpolation;

			// Lengths in each event's clip frames, up to the overlap.
			const time::Samples overlap = out.end - in.start;
			const auto length = [&parameters, overlap](const char* key, time::Samples current, double ratio)
			{
				if (!parameters.contains(key))
					return current;
				const auto value = parameters.at(key).get<time::Samples>();
				const auto most = static_cast<time::Samples>(std::floor(static_cast<double>(overlap) / ratio));
				require(value >= 0 && value <= most,
					std::string(key) + " must be 0 (the whole overlap) to " + std::to_string(most) + " sample frames");
				return value;
			};
			crossfade.length = length("length", crossfade.length, in.ratio);
			crossfade.outLength = length("outLength", crossfade.outLength, out.ratio);

			// The splice points (reference manual pp. 390, 392): where each fade's curve is halfway, through the
			// fade's stretch, which the editor shows as its Overlap control and, for both, the Splice Point Offset.
			const auto splicePoint = [&parameters](const char* key, double current)
			{
				if (!parameters.contains(key))
					return current;
				const double value = parameters.at(key).get<double>();
				require(value > 0.0 && value < 1.0,
					std::string(key) + " must be between 0 and 1, through the fade's curve");
				return value;
			};
			crossfade.splicePoint = splicePoint("splicePoint", crossfade.splicePoint);
			crossfade.outSplicePoint = splicePoint("outSplicePoint", crossfade.outSplicePoint);
			// An equal gain crossfade's fade out follows the fade in's curve, and an equal power one keeps the powers
			// adding up to 1, only where both are halfway at the same sample. So they give the fade out the fade in's
			// splice point; only a custom crossfade has two (reference manual p. 392).
			if (crossfade.mode != CrossfadeMode::Custom)
			{
				require(!parameters.contains("outSplicePoint") || crossfade.outSplicePoint == crossfade.splicePoint,
					"an equal gain or equal power crossfade gives the fade out the fade in's splice point; "
					"outSplicePoint is for custom ones");
				crossfade.outSplicePoint = crossfade.splicePoint;
			}

			// An event fades out into one event only.
			for (auto& [id, event] : project.audioEvents)
				if (id != to.id && event.crossfade.from == from.id)
				{
					event.crossfade = Crossfade();
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
				}
			to.crossfade = crossfade;
			Json result = {{"event", toJson(to)}};
			context.emit("audioEvent.changed", result);
			return result;
		}

		Json removeCrossfades(Project& project, CommandContext& context)
		{
			const AudioEvent& event = find(project.audioEvents, context.parameters(), "event", "audio event");
			const bool any = event.crossfade.from != 0 ||
				std::any_of(project.audioEvents.begin(), project.audioEvents.end(),
					[&event](const auto& entry) { return entry.second.crossfade.from == event.id; });
			require(any, "audio event " + idText(event.id) + " has no crossfade");
			clearCrossfades(project, event.id, context);
			return Json::object();
		}

		AudioEvent& audioEvent(Project& project, ObjectId id)
		{
			const auto found = project.audioEvents.find(id);
			require(found != project.audioEvents.end(), "no audio event " + idText(id));
			return found->second;
		}

		void changed(const AudioEvent& event, CommandContext& context)
		{
			context.emit("audioEvent.changed", {{"event", toJson(event)}});
		}

		// Fits a crossfade to a range, as Adjust Fades to Range does it (reference manual p. 389): its fade in up to
		// the range's end and its fade out from its start, within where its events overlap.
		void fitCrossfade(Project& project, AudioEvent& to, time::Samples start, time::Samples end)
		{
			const EventSpan in = eventSpan(project, to);
			const EventSpan out = eventSpan(project, project.audioEvents.at(to.crossfade.from));
			to.crossfade.length = std::max<time::Samples>(
				1, std::llround(static_cast<double>(std::min(end, out.end) - in.start) / in.ratio));
			to.crossfade.outLength = std::max<time::Samples>(
				1, std::llround(static_cast<double>(out.end - std::max(start, in.start)) / out.ratio));
		}

		// Crossfade (reference manual p. 388): each event given with the events next to it on its track that it
		// overlaps, as crossfade.set does it with the default settings; crossfades there already stay. With a range,
		// only where the range touches the overlap, and the crossfades are fitted to the range.
		Json crossfade(Project& project, ProjectModel& model, std::vector<ObjectId> given, CommandContext& context,
			const std::optional<std::pair<time::Samples, time::Samples>>& range = std::nullopt)
		{
			for (const ObjectId id : given)
				audioEvent(project, id);
			std::sort(given.begin(), given.end());
			const auto isGiven = [&given](ObjectId id) { return std::binary_search(given.begin(), given.end(), id); };
			// Several events crossfade with each other, one event with its neighbours.
			const bool single = given.size() == 1;
			// Each track's events by start, and by id where they start together, so that it doesn't depend on the
			// standard library.
			std::map<ObjectId, std::vector<std::pair<EventSpan, AudioEvent*>>> tracks;
			for (auto& [id, event] : project.audioEvents)
				tracks[event.track].emplace_back(eventSpan(project, event), &event);
			std::vector<ObjectId> events;
			const Crossfade fresh = defaultCrossfade(context);
			for (auto& [track, row] : tracks)
			{
				std::sort(row.begin(), row.end(), [](const auto& a, const auto& b)
					{ return std::tie(a.first.start, a.second->id) < std::tie(b.first.start, b.second->id); });
				for (size_t i = 1; i < row.size(); ++i)
				{
					AudioEvent& from = *row[i - 1].second;
					AudioEvent& to = *row[i].second;
					const bool chosen =
						single ? isGiven(from.id) || isGiven(to.id) : isGiven(from.id) && isGiven(to.id);
					if (chosen && row[i - 1].first.start < row[i].first.start &&
						row[i - 1].first.end <= row[i].first.start &&
						lengthen(project, model, from, to, range, context))
					{
						row[i - 1].first = eventSpan(project, from);
						row[i].first = eventSpan(project, to);
					}
					const EventSpan& out = row[i - 1].first;
					const EventSpan& in = row[i].first;
					if (!chosen || out.start >= in.start || in.start >= out.end || out.end > in.end ||
						(range && (range->first >= out.end || range->second <= in.start)))
						continue;
					if (to.crossfade.from != from.id)
					{
						for (auto& [id, other] : project.audioEvents)
							if (other.crossfade.from == from.id)
							{
								other.crossfade = Crossfade();
								changed(other, context);
							}
						to.crossfade = fresh;
						to.crossfade.from = from.id;
						if (!range)
							changed(to, context);
					}
					if (range)
					{
						fitCrossfade(project, to, range->first, range->second);
						changed(to, context);
					}
					events.push_back(to.id);
				}
			}
			require(!events.empty(), "the events don't overlap an event next to them on their track");
			std::sort(events.begin(), events.end());
			return {{"events", events}};
		}

		// The crossfades that play on the tracks (all with none) where their events overlap within start to end.
		std::vector<AudioEvent*> crossfadesIn(
			Project& project, const std::vector<ObjectId>& tracks, time::Samples start, time::Samples end)
		{
			std::vector<AudioEvent*> found;
			for (auto& [id, to] : project.audioEvents)
				if ((tracks.empty() || std::find(tracks.begin(), tracks.end(), to.track) != tracks.end()) &&
					crossfadeApplies(project, to) &&
					start < eventSpan(project, project.audioEvents.at(to.crossfade.from)).end &&
					end > eventSpan(project, to).start)
					found.push_back(&to);
			return found;
		}

		// The Fades menu's range functions (reference manual pp. 384-385, 388-389, 396): fade in to the range's start
		// or from its end, fade out from its end or start, or both to fit it; crossfade the events where the range
		// touches their overlap, or remove the crossfades that play in it.
		Json fadesToRange(Project& project, ProjectModel& model, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto start = parameters.at("start").get<time::Samples>();
			const auto end = parameters.at("end").get<time::Samples>();
			require(start >= 0 && end > start, "the range is empty");
			const std::string kind = parameters.at("fade").get<std::string>();
			const bool fadeIn = kind == "in" || kind == "adjust";
			const bool fadeOut = kind == "out" || kind == "adjust";
			std::vector<ObjectId> tracks;
			if (parameters.contains("tracks"))
				tracks = parameters.at("tracks").get<std::vector<ObjectId>>();
			const auto onTracks = [&tracks](const AudioEvent& event)
			{ return tracks.empty() || std::find(tracks.begin(), tracks.end(), event.track) != tracks.end(); };
			std::string locked; // the name of a locked track whose events the edit leaves alone
			const auto leave = [&project, &locked](const AudioEvent& event)
			{
				const bool on = trackLocked(project, event.track);
				if (on)
					locked = project.trackById.at(event.track).name;
				return on;
			};
			Json events = Json::array();
			if (kind == "crossfade")
			{
				std::vector<ObjectId> crossing;
				for (const auto& [id, event] : project.audioEvents)
					if (const EventSpan span = eventSpan(project, event);
						onTracks(event) && start < span.end && end > span.start && !leave(event))
						crossing.push_back(id);
				require(!crossing.empty() || locked.empty(), locked + " is locked");
				require(!crossing.empty(), "no audio event on the range's tracks crosses the range");
				return crossfade(project, model, crossing, context, std::pair{start, end});
			}
			// A crossfade that plays in the range: removed, or fitted to it, its fade in up to the range's end and
			// its fade out from its start, instead of its events' own fades.
			std::set<ObjectId> crossfaded;
			for (AudioEvent* to : crossfadesIn(project, tracks, start, end))
			{
				if (leave(*to))
					continue;
				const AudioEvent& from = project.audioEvents.at(to->crossfade.from);
				if (kind == "remove")
				{
					to->crossfade = Crossfade();
				}
				else if (kind == "adjust")
				{
					fitCrossfade(project, *to, start, end);
				}
				else
				{
					continue;
				}
				crossfaded.insert({to->id, from.id});
				changed(*to, context);
				events.push_back(to->id);
			}
			if (kind == "remove")
			{
				require(!events.empty() || locked.empty(), locked + " is locked");
				require(!events.empty(), "no crossfade plays in the range");
				return {{"events", events}};
			}
			for (auto& [id, event] : project.audioEvents)
			{
				if (!onTracks(event) || crossfaded.count(id) != 0)
					continue;
				const EventSpan span = eventSpan(project, event);
				const bool coversStart = start <= span.start;
				const bool coversEnd = end >= span.end;
				if (end <= span.start || start >= span.end || (coversStart && coversEnd))
					continue;
				// An event's own fades play their length in frames at the clip's sample rate from its edges, also on
				// a warped event (playback.cpp, warpEvent), so a distance from an edge becomes frames at that ratio.
				const auto frames = [ratio = span.ratio](time::Samples samples)
				{ return std::max<time::Samples>(std::llround(static_cast<double>(samples) / ratio), 0); };
				const time::Samples length = fadeRoom(project, event);
				Fade in = event.fadeIn;
				Fade out = event.fadeOut;
				// Adjust sets only the fades at the edges the range crosses, both when it is inside the event.
				const bool inSet = fadeIn && (coversStart || kind == "in" || !coversEnd);
				const bool outSet = fadeOut && (coversEnd || kind == "out" || !coversStart);
				if ((!inSet && !outSet) || leave(event))
					continue;
				if (inSet)
					in.length = std::min(frames(coversStart ? end - span.start : start - span.start), length);
				if (outSet)
					out.length = std::min(frames(coversEnd ? span.end - start : span.end - end), length);
				// A fade that no longer fits next to the one set gets shorter.
				if (in.length + out.length > length)
				{
					if (inSet)
						out.length = length - in.length;
					else
						in.length = length - out.length;
				}
				event.fadeIn = in;
				event.fadeOut = out;
				changed(event, context);
				events.push_back(id);
			}
			require(!events.empty() || locked.empty(), locked + " is locked");
			require(!events.empty(), "no audio event on the range's tracks crosses the range");
			return {{"events", events}};
		}

		Json crossfadeEvents(Project& project, ProjectModel& model, CommandContext& context)
		{
			return crossfade(project, model, context.parameters().at("events").get<std::vector<ObjectId>>(), context);
		}

		// Nudge in the crossfade editor (reference manual pp. 390-394): moves a crossfade's area, the overlap of its
		// events, by delta project samples with event.resize, or the event fading in with its audio with event.move.
		Json nudgeCrossfade(Project& project, ProjectModel& model, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const AudioEvent& to = find(project.audioEvents, parameters, "event", "audio event");
			require(to.crossfade.from != 0 && crossfadeApplies(project, to),
				"audio event " + idText(to.id) + " has no crossfade that plays");
			const AudioEvent& from = project.audioEvents.at(to.crossfade.from);
			const ObjectId toId = to.id;
			const ObjectId fromId = from.id;
			const auto delta = parameters.at("delta").get<time::Samples>();
			const std::string move = parameters.value("move", std::string("fade"));
			const std::string chaining = parameters.value("chaining", std::string("none"));
			require(move == "audio" || chaining == "none", "chaining is for moving the audio");
			const EventSpan out = eventSpan(project, from);
			const EventSpan in = eventSpan(project, to);

			// The audio after the one fading in on its lane that moves with it, until the end or until a gap: its
			// events, and the track's audio parts when it is in none (reference manual p. 391). Start, end and id.
			std::vector<std::tuple<time::Samples, time::Samples, ObjectId>> after;
			if (chaining != "none")
			{
				for (const auto& [id, event] : project.audioEvents)
					if (id != toId && id != fromId && event.track == to.track && event.part == to.part &&
						event.lane == to.lane && eventSpan(project, event).start > in.start)
						after.emplace_back(eventSpan(project, event).start, eventSpan(project, event).end, id);
				if (to.part == 0)
					for (const auto& [id, part] : project.audioParts)
					{
						const time::Samples start = time::toSamples(part.position, project.tempo, project.sampleRate);
						if (part.track == to.track && part.lane == to.lane && start > in.start)
							after.emplace_back(start,
								time::toSamples({part.position.base, part.position.value + part.length}, project.tempo,
									project.sampleRate),
								id);
					}
			}
			std::sort(after.begin(), after.end());
			std::vector<ObjectId> moved = {toId};
			time::Samples reach = in.end;
			for (const auto& [start, end, id] : after)
			{
				if (chaining == "untilGap" && start > reach)
					break;
				reach = std::max(reach, end);
				moved.push_back(id);
			}

			const auto resize = [&](ObjectId id, const char* edge)
			{ model.runEdit("event.resize", project, {{"events", {id}}, {"edge", edge}, {"delta", delta}}, context); };
			if (move == "audio")
				model.runEdit("event.move", project, {{"events", moved}, {"delta", delta}}, context);
			if (move != "fadeIn")
				resize(fromId, "end");
			if (move == "fade" || move == "fadeIn")
				resize(toId, "start");

			// Neither may have stopped short: at the clip's edge, at the project's start or locked.
			AudioEvent& nudged = project.audioEvents.at(toId);
			const EventSpan outNow = eventSpan(project, project.audioEvents.at(fromId));
			const EventSpan inNow = eventSpan(project, nudged);
			require(outNow.end == out.end + (move == "fadeIn" ? 0 : delta) &&
					inNow.start == in.start + (move == "fadeOut" ? 0 : delta),
				"the crossfade can't move that far: its events can't follow (their clips end there, or one of them is "
				"locked)");
			require(crossfadeApplies(project, nudged), "the nudge would end the crossfade");
			// Fades longer than the overlap now get shorter.
			const time::Samples overlap = outNow.end - inNow.start;
			const auto fit = [overlap](time::Samples& length, double ratio)
			{
				length = std::min(length, static_cast<time::Samples>(std::floor(static_cast<double>(overlap) / ratio)));
			};
			fit(nudged.crossfade.length, inNow.ratio);
			fit(nudged.crossfade.outLength, outNow.ratio);
			changed(nudged, context);
			moved.insert(moved.begin(), fromId);
			return {{"events", moved}};
		}

		// Remove Fade In, Remove Fade Out and Remove Fades (reference manual pp. 385, 395).
		Json removeEventFades(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const bool fadeIn = parameters.value("fadeIn", true);
			const bool fadeOut = parameters.value("fadeOut", true);
			std::vector<ObjectId> ids = parameters.at("events").get<std::vector<ObjectId>>();
			std::sort(ids.begin(), ids.end());
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			for (const ObjectId id : ids)
			{
				AudioEvent& event = audioEvent(project, id);
				if (fadeIn)
				{
					event.fadeIn.length = 0;
					event.crossfade = Crossfade();
				}
				if (fadeOut)
				{
					event.fadeOut.length = 0;
					for (auto& [otherId, other] : project.audioEvents)
						if (other.crossfade.from == id)
						{
							other.crossfade = Crossfade();
							changed(other, context);
						}
				}
				changed(event, context);
			}
			return {{"events", ids}};
		}

		Json setAutoFades(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Track* track = nullptr;
			if (parameters.contains("track"))
			{
				track = &find(project.trackById, parameters, "track", "track");
				require(track->type == TrackType::Audio, "only audio tracks have auto fades");
			}
			const bool useProject = parameters.value("useProject", false);
			require(track != nullptr || !parameters.contains("useProject"), "useProject is for tracks");

			std::optional<AutoFades> settings;
			if (!useProject)
			{
				const AutoFades current =
					track != nullptr ? track->autoFades.value_or(project.autoFades) : project.autoFades;
				try
				{
					settings = autoFadesFromJson(parameters, current);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				require(settings->length >= g_minAutoFadeLength && settings->length <= g_maxAutoFadeLength,
					"length must be 1 to 500 ms");
				require(
					settings->crossfadeMode != CrossfadeMode::Custom, "auto crossfades are equal gain or equal power");
				FadeShape mirror = FadeShape::Linear;
				require(settings->crossfadeMode == CrossfadeMode::EqualPower ||
						mirrorShape(settings->crossfadeShape, mirror),
					"an equal gain crossfade is linear, exponential, logarithmic or sCurve");
			}
			else
			{
				require(parameters.size() == 2, "with useProject, a track takes the project's settings as they are");
			}

			if (track == nullptr)
			{
				project.autoFades = settings.value_or(project.autoFades); // useProject is for tracks only
				context.emit("project.changed",
					{{"name", project.name}, {"sampleRate", project.sampleRate},
						{"autoFades", toJson(project.autoFades)}});
				return {{"autoFades", toJson(project.autoFades)}};
			}
			track->autoFades = settings;
			context.emit("track.changed", {{"track", toJson(*track)}});
			return {{"autoFades", toJson(track->autoFades.value_or(project.autoFades))}};
		}
	}

	EventSpan eventSpan(const Project& project, const AudioEvent& event)
	{
		EventSpan result;
		result.ratio = project.sampleRate / project.media.at(project.clips.at(event.clip).media).sampleRate;
		result.start = time::toSamples(event.position, project.tempo, project.sampleRate);
		result.end = result.start + std::llround(eventSamples(project, event, static_cast<double>(event.length)));
		return result;
	}

	time::Samples fadeRoom(const Project& project, const AudioEvent& event)
	{
		if (!warped(project.clips.at(event.clip)))
			return event.length;
		const EventSpan span = eventSpan(project, event);
		return std::max<time::Samples>(std::llround(static_cast<double>(span.end - span.start) / span.ratio), 0);
	}

	double eventSamples(const Project& project, const AudioEvent& event, double frames)
	{
		if (warped(project.clips.at(event.clip)))
			return warpedOffset(project, event, static_cast<double>(event.offset) + frames);
		return frames * project.sampleRate / project.media.at(project.clips.at(event.clip).media).sampleRate;
	}

	double eventFrames(const Project& project, const AudioEvent& event, double samples)
	{
		if (warped(project.clips.at(event.clip)))
			return warpedFrameAt(project, event, samples) - static_cast<double>(event.offset);
		return samples * project.media.at(project.clips.at(event.clip).media).sampleRate / project.sampleRate;
	}

	bool crossfadeApplies(const Project& project, const AudioEvent& to)
	{
		const auto from = project.audioEvents.find(to.crossfade.from);
		if (to.crossfade.from == 0 || from == project.audioEvents.end())
			return false;
		const AudioEvent& out = from->second;
		if (out.track != to.track || out.mute || to.mute)
			return false;
		const EventSpan a = eventSpan(project, out);
		const EventSpan b = eventSpan(project, to);
		return a.start < b.start && b.start < a.end && a.end <= b.end;
	}

	namespace
	{
		// A preset of the fade dialog (its fades) or of the crossfade editor (its settings), reference manual pp. 386
		// and 391. RulePresets keeps them in a settings file of their own; their rules are the settings as JSON.
		struct FadePreset
		{
			std::string name;
			Json rules;
		};

		// <area>.presets, <area>.savePreset and <area>.removePreset for one library of presets, the user's only, kept
		// in the file of format, whose one setting is <area>.presets. what is the presets' name in messages ("fade
		// preset"), field the key of a preset's settings ("fades"), schema the settings' schema and settingsText their
		// description in <area>.presets.
		void registerPresets(Engine& engine, const settings::Format& format, const std::string& area,
			const std::string& what, const std::string& field, const Json& schema, const std::string& settingsText)
		{
			static const std::vector<FadePreset> none;
			const std::string key = area + ".presets";
			const auto presets = std::make_shared<RulePresets<FadePreset>>(
				RulePresetKind<FadePreset>{key, &format, what, area + ".presetsChanged", &none,
					[](const Json& rules) { return rules; },
					[schema, field](const Json& rules)
					{
						const std::string problem = validate(rules, schema, field);
						if (!problem.empty())
							throw std::invalid_argument(problem);
						return rules;
					},
					field},
				engine.settingsDirectory());
			const Json name = {{"type", "string"}};
			const auto object = [](Json properties, std::vector<std::string> required)
			{
				return Json{{"type", "object"}, {"properties", std::move(properties)},
					{"required", std::move(required)}, {"additionalProperties", false}};
			};
			engine.registerCommand(
				{key, 1,
					"The " + what + "s, each with its name, factory (false: they are all the user's) and " + field +
						": " + settingsText +
						" They are kept in the settings folder, so they come back when GNUbase starts again: file is "
						"where (null if they are kept in memory only), readOnly whether changes are saved, and "
						"problems what was wrong with it, such as presets that this GNUbase can't read and skips; "
						"they stay in the file.",
					object(Json::object(), {}),
					{{"type", "object"},
						{"properties",
							{{"presets", {{"type", "array"}}}, {"file", {{"type", {"string", "null"}}}},
								{"readOnly", {{"type", "boolean"}}}, {"problems", {{"type", "array"}}}}},
						{"required", {"presets", "file", "readOnly", "problems"}}},
					true},
				[presets](CommandContext&) { return presets->toJson(); });
			engine.registerCommand(
				{area + ".savePreset", 1,
					"Saves " + field + " as the " + what + " named name, replacing the one of that name. " + area +
						".presetsChanged announces the presets' names.",
					object({{"name", name}, {field, schema}}, {"name", field}),
					{{"type", "object"}, {"properties", {{"preset", {{"type", "object"}}}}}, {"required", {"preset"}}},
					false},
				[presets, field](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const FadePreset preset{parameters.at("name").get<std::string>(), parameters.at(field)};
					presets->save(preset);
					presets->announce(context);
					return Json{{"preset", presets->presetJson(preset, false)}};
				});
			engine.registerCommand(
				{area + ".removePreset", 1,
					"Removes the " + what + " named name, and those of that name that this GNUbase can't read (see " +
						key + ").",
					object({{"name", name}}, {"name"}), Json::object(), false},
				[presets](CommandContext& context)
				{
					presets->remove(context.parameters().at("name").get<std::string>());
					presets->announce(context);
					return Json::object();
				});
		}
	}

	void ProjectModel::registerFadeCommands(Engine& engine)
	{
		const Json id = {{"type", "integer"}};
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json shapes = {{"type", "string"}, {"enum", fadeShapeNames()}};
		const Json modes = {{"type", "string"}, {"enum", crossfadeModeNames()}};
		const auto object = [](Json properties, std::vector<std::string> required)
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		};
		const auto result = [](const char* key)
		{ return Json{{"type", "object"}, {"properties", {{key, {{"type", "object"}}}}}, {"required", {key}}}; };
		const Json point =
			object({{"position", {{"type", "number"}}}, {"gain", {{"type", "number"}}}}, {"position", "gain"});
		const Json points = {{"type", "array"}, {"items", point}};
		const Json interpolation = {{"type", "string"}, {"enum", fadeInterpolationNames()}};
		const Json fade =
			object({{"length", integer}, {"shape", shapes}, {"points", points}, {"interpolation", interpolation}}, {});

		add(engine,
			{"audioEvent.setFades", 1,
				"Changes an audio event's fade in (from its start) or fade out (up to its end): length in the clip's "
				"sample frames (0: none) and shape: linear, exponential (slow, then fast), logarithmic (fast, then "
				"slow), sCurve (half a cosine) or equalPower (a quarter sine). Or a curve drawn with points: from "
				"silence at the start through points {position, gain} (position rising from above 0 to below 1 "
				"through the fade, gain from 0 to 1 as for a fade in, at most 64) to full volume at the end, drawn "
				"with interpolation spline (the default), dampedSpline (never beyond the points on either side) or "
				"linear; a fade out plays it backwards. A shape without points drops the points; points [] go back to "
				"the shape. What isn't given stays. Together they fit into the event (on a warped event, into the "
				"sample frames it plays for at the clip's sample rate); fades that no longer "
				"fit, as a warped event's after a tempo change or a warp marker move, may still change if they don't "
				"grow together. A crossfade replaces the fades at the ends it joins while it plays. With wholeGroups, "
				"the other audio events of its group (event.group) get the same fades, as long in seconds, as far as "
				"they fit.",
				object({{"event", id}, {"fadeIn", fade}, {"fadeOut", fade}, {"wholeGroups", {{"type", "boolean"}}}},
					{"event"}),
				result("event"), false},
			setEventFades);
		add(engine,
			{"clip.setFades", 1,
				"Changes a clip's fade in or fade out, at its media file's start and end: length in sample frames (0: "
				"none), shape or points and interpolation, as for audioEvent.setFades. Every event that plays the clip "
				"gets them.",
				object({{"clip", id}, {"fadeIn", fade}, {"fadeOut", fade}}, {"clip"}), result("clip"), false},
			setClipFades);
		add(engine,
			{"crossfade.set", 1,
				"Crossfades from an audio event into the next one on its track, where they overlap: to must start "
				"inside from and end after it. Both play there; from fades out up to its end over outLength (from's "
				"clip frames), to fades in from its start over length (to's clip frames); 0, the default, is the whole "
				"overlap, so the crossfade is symmetric. A new crossfade without mode is the default crossfade (the "
				"user setting editing.defaultCrossfade). mode equalGain: the fade out mirrors the fade in "
				"(shape linear, exponential, logarithmic or sCurve), so their gains add up to 1; equalPower: quarter "
				"sines whose power adds up to 1; custom: shape and outShape of their own. Instead of a shape, the fade "
				"in's curve can be drawn with points and interpolation, the fade out's with outPoints and "
				"outInterpolation (custom only; equal gain mirrors the fade in's points), as for "
				"audioEvent.setFades. splicePoint and outSplicePoint are where the fade in's and the fade out's "
				"curves are halfway, their middle handles (reference manual pp. 390, 392), as a fraction of each "
				"fade's stretch from above 0 to below 1; the editor's Overlap controls show where they land in the "
				"crossfade area, and their distance is the Splice Point Offset. 0.5, the middle, plays the curve "
				"straight. An equal gain or equal power crossfade gives the fade out the fade in's splice point, as "
				"its curve follows the fade in's, and refuses outSplicePoint when it differs; only a custom crossfade "
				"has two. An event fades out into one event only. Changing a crossfade keeps what isn't "
				"given. After an edit that moves the events apart, the crossfade rests and both play their own fades "
				"until they overlap like that again. Returns to.",
				object({{"from", id}, {"to", id}, {"mode", modes}, {"shape", shapes}, {"outShape", shapes},
						   {"points", points}, {"interpolation", interpolation}, {"outPoints", points},
						   {"outInterpolation", interpolation}, {"length", integer}, {"outLength", integer},
						   {"splicePoint", {{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1}}},
						   {"outSplicePoint",
							   {{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1},
								   {"description",
									   "the fade out's, for a custom crossfade only: equal gain and equal power "
									   "give the fade out the fade in's splice point, and refuse one that differs"}}}},
					{"from", "to"}),
				result("event"), false},
			setCrossfade);
		add(engine,
			{"crossfade.remove", 1, "Removes the crossfades into and out of an audio event.",
				object({{"event", id}}, {"event"}), Json::object(), false},
			removeCrossfades);
		add(engine,
			{"autoFades.set", 1,
				"Changes the auto fades and crossfades of the project, or of an audio track: fadeIn and fadeOut where "
				"an event has no fade of its own at that end (they never stack), crossfades where an event starts on "
				"top of another one or ends above one that goes on, unless they crossfade already; there an event's "
				"own fade is the crossfade's, mirrored by the event behind. length is 1 to 500 ms; shapes as for "
				"audioEvent.setFades; crossfadeMode equalGain or equalPower, with crossfadeShape the fade in as for "
				"crossfade.set. A track uses the project's settings until it gets its own; useProject: true goes back "
				"to them. Returns the settings that apply.",
				object({{"track", id}, {"useProject", boolean}, {"fadeIn", boolean}, {"fadeOut", boolean},
						   {"crossfades", boolean}, {"length", number}, {"fadeInShape", shapes},
						   {"fadeOutShape", shapes}, {"crossfadeMode", modes}, {"crossfadeShape", shapes}},
					{}),
				result("autoFades"), false},
			setAutoFades);

		const Json ids = {{"type", "array"}, {"items", id}};
		const Json eventsResult = object({{"events", ids}}, {"events"});
		addEdit(engine,
			{"range.fades", 1,
				"The Fades menu's range functions on the audio events on tracks (ids, default every track) that cross "
				"the range from start to end (project samples). fade in (Fade In to Range Start): fades in from the "
				"event's start to the range's start, or to its end where the range covers the event's start. out "
				"(Fade Out from Range End): fades out from the range's end to the event's end, or from its start where "
				"the range covers the event's end. adjust (Adjust Fades to Range): the fades at the edges of the event "
				"that the range covers, both when the range is inside it; a crossfade that plays where its events "
				"overlap within the range instead gets its fade in up to the range's end and its fade out from the "
				"range's start, and its events' own fades stay. Shapes stay; a fade that no longer fits next to the "
				"one set gets shorter. crossfade (Crossfade): the events on the tracks where the range touches their "
				"overlap, as event.crossfade does it with them (events next to each other that don't overlap but "
				"whose clips do, unlocked and in the same part and lane, are lengthened over a range that reaches "
				"across where they meet), with the crossfades fitted to the range as adjust does it; a range that "
				"touches no overlap is refused. remove (Remove Fades): the crossfades that play "
				"within the range. Events on locked tracks (track.set lock) stay as they are; a range with nothing "
				"else to change is refused. Returns the events changed, for crossfade and remove those that fade in.",
				object({{"start", integer}, {"end", integer}, {"tracks", ids},
						   {"fade", {{"type", "string"}, {"enum", {"in", "out", "adjust", "crossfade", "remove"}}}}},
					{"start", "end", "fade"}),
				eventsResult, false},
			"Fades to Range",
			[this](Project& project, CommandContext& context) { return fadesToRange(project, *this, context); });
		addEdit(engine,
			{"event.crossfade", 1,
				"Crossfades audio events with the overlapping ones next to them on their tracks, with the default "
				"crossfade (the user setting editing.defaultCrossfade) over the whole overlap: several events with "
				"each other where one starts inside the one before it "
				"and ends after it, one event with the events on either side of it like that. Events next to each "
				"other that don't overlap but whose clips do are lengthened until they overlap by the default "
				"crossfade's length, centred where they meet, as far as their clips reach (unlocked events in the "
				"same part and lane). Crossfades there already stay as they are. Returns the events that fade in.",
				object({{"events", ids}}, {"events"}), eventsResult, false},
			"Crossfade",
			[this](Project& project, CommandContext& context) { return crossfadeEvents(project, *this, context); });
		addEdit(engine,
			{"crossfade.nudge", 1,
				"Nudge in the crossfade editor: moves the area of the crossfade into an audio event (event), where it "
				"overlaps the event it crossfades from, by delta project samples. move fade (the default): the area, "
				"the audio stays where it is; fadeOut or fadeIn: only that fade's end of the area, so it gets longer "
				"or shorter, and fades longer than the overlap get shorter; audio: event with its audio, and the end "
				"of the event fading out with it, so the area keeps its size. chaining (for audio): none (the "
				"default), untilGap moves the events after event on its lane up to the next gap with it, and the "
				"track's audio parts there when event is in none, untilEnd all of them. Refused if the events can't "
				"follow, as far as their clips reach and unlocked, or if the "
				"crossfade would no longer play. Returns the events changed: the one fading out, event and those that "
				"moved.",
				object({{"event", id}, {"delta", integer},
						   {"move", {{"type", "string"}, {"enum", {"fade", "fadeOut", "fadeIn", "audio"}}}},
						   {"chaining", {{"type", "string"}, {"enum", {"none", "untilGap", "untilEnd"}}}}},
					{"event", "delta"}),
				eventsResult, false},
			"Nudge Crossfade",
			[this](Project& project, CommandContext& context) { return nudgeCrossfade(project, *this, context); });
		addEdit(engine,
			{"event.removeFades", 1,
				"Removes the fade in (fadeIn, default true) and the fade out (fadeOut, default true) of audio events, "
				"with the crossfades at those ends. Returns the events.",
				object({{"events", ids}, {"fadeIn", boolean}, {"fadeOut", boolean}}, {"events"}), eventsResult, false},
			"Remove Fades", removeEventFades);

		const Json seconds = {{"type", "number"}, {"minimum", 0}};
		const Json presetFade =
			object({{"shape", shapes}, {"length", seconds}, {"points", points}, {"interpolation", interpolation}},
				{"shape", "length"});
		const auto presetFormat = [](const char* name, const char* key, const char* description)
		{ return settings::Format{name, 1, {{key, description, Json{{"type", "array"}}, Json::array()}}, {}}; };
		static const settings::Format fadePresets =
			presetFormat("fade-presets", "fade.presets", "The user's fade presets.");
		static const settings::Format crossfadePresets =
			presetFormat("crossfade-presets", "crossfade.presets", "The user's crossfade presets.");
		registerPresets(engine, fadePresets, "fade", "fade preset", "fades",
			object({{"fadeIn", presetFade}, {"fadeOut", presetFade}}, {"fadeIn", "fadeOut"}),
			"the fade dialog's fade in and fade out, each a shape, plus the points and interpolation of a curve drawn "
			"with points, and a length in "
			"seconds, as the user settings editing.defaultFadeIn and editing.defaultFadeOut have them.");
		registerPresets(engine, crossfadePresets, "crossfade", "crossfade preset", "crossfade",
			object({{"mode", modes}, {"shape", shapes}, {"outShape", shapes}, {"points", points},
					   {"interpolation", interpolation}, {"outPoints", points}, {"outInterpolation", interpolation},
					   {"length", seconds},
					   {"splicePoint", {{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1}}},
					   {"outSplicePoint", {{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1}}}},
				{"mode", "shape", "outShape", "length"}),
			"the crossfade editor's mode, the curves of its fade in and fade out (a shape each, plus the points and "
			"interpolation of a curve drawn with points), its splice points and its length in seconds, as the user "
			"setting editing.defaultCrossfade has them.");
	}
}
