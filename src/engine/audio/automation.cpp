// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/automation.h"
#include "engine/audio/headtracking.h"
#include "engine/audio/sequencer.h"
#include "engine/document/stripparameters.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/midieffects.h"

#include "engine/graph/graph.h"
#include "engine/midi/midivalues.h"
#include "plugin/events.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// How strongly a curve of 1 or -1 bends.
		constexpr double g_curveBend = 6.0;
	}

	double automationBend(double x, double curve)
	{
		const double k = g_curveBend * curve;
		if (std::abs(k) < 1e-9)
			return x;
		return (1.0 - std::exp(-k * x)) / (1.0 - std::exp(-k));
	}

	double automationCurveAt(double middle)
	{
		// automationBend(0.5, curve) is 1 / (1 + e^(-k / 2)).
		const double bounded = std::clamp(middle, 1e-6, 1.0 - 1e-6);
		return std::clamp(2.0 * std::log(bounded / (1.0 - bounded)) / g_curveBend, -1.0, 1.0);
	}

	namespace
	{
		// A stereo channel's balance: the side the pan moves away from is turned down.
		double balance(int channel, double pan)
		{
			if (channel == 0)
				return pan > 0.0 ? 1.0 - pan : 1.0;
			return pan < 0.0 ? 1.0 + pan : 1.0;
		}

		// Applies the fader's gain and panner to frames begin to end.
		void applyGains(const graph::ProcessContext& context, const Panning& panning, uint32_t begin, uint32_t end,
			double gain, double pan, double panLeft, double panRight) noexcept
		{
			float* const* audio = context.audio;
			if (panning.panner == Panner::Mono)
			{
				const auto [left, right] = panGains(panning.law, panning.bypass ? 0.0 : pan);
				const auto toLeft = static_cast<float>(gain * left);
				const auto toRight = static_cast<float>(gain * right);
				for (uint32_t i = begin; i < end; ++i)
				{
					audio[1][i] = audio[0][i] * toRight;
					audio[0][i] *= toLeft;
				}
				return;
			}
			const bool stereo = panning.panner == Panner::Stereo && !panning.bypass;
			if (stereo && panning.stereo == StereoPanner::Combined)
			{
				const auto [leftToLeft, leftToRight] = panGains(panning.law, panLeft);
				const auto [rightToLeft, rightToRight] = panGains(panning.law, panRight);
				const auto ll = static_cast<float>(gain * leftToLeft);
				const auto rl = static_cast<float>(gain * rightToLeft);
				const auto lr = static_cast<float>(gain * leftToRight);
				const auto rr = static_cast<float>(gain * rightToRight);
				for (uint32_t i = begin; i < end; ++i)
				{
					const float left = audio[0][i];
					const float right = audio[1][i];
					audio[0][i] = (left * ll) + (right * rl);
					audio[1][i] = (left * lr) + (right * rr);
				}
				return;
			}
			if (gain == 1.0 && (pan == 0.0 || !stereo))
				return;
			for (int c = 0; c < context.channels; ++c)
			{
				const auto factor = static_cast<float>(stereo ? gain * balance(c, pan) : gain);
				for (uint32_t i = begin; i < end; ++i)
					audio[c][i] *= factor;
			}
		}

		// Applies the fader's gain and the surround panner to frames begin to end: the channel's one or two channels
		// become the panner's output's.
		void applySurround(const graph::ProcessContext& context, ChannelFormat output, uint32_t begin, uint32_t end,
			double gain, const SurroundGains& gains) noexcept
		{
			float* const* audio = context.audio;
			const auto factor = static_cast<float>(gain);
			const auto outputs = static_cast<size_t>(channelCount(output));
			for (uint32_t i = begin; i < end; ++i)
			{
				const float left = audio[0][i] * factor;
				const float right = context.channels > 1 ? audio[1][i] * factor : 0.0f;
				for (size_t c = 0; c < outputs; ++c)
					audio[c][i] = (left * gains[0][c]) + (right * gains[1][c]);
			}
		}

		// Applies the channel's format converter to frames begin to end (#188, reference manual pp. 834-835): the
		// channel's channels, filtered by its LFE low-pass and its phase shift, become its downmix's output channels,
		// which start at the node's first one. The gains are the converter's, so it adds nothing up; whatever the
		// channel's own channels are beyond the downmix's output stay silent. pannedAudio, if any, gets the downmix
		// without the gain and the mute, which go on the node's own channels alone.
		void applyConverter(const graph::ProcessContext& context, const Panning& panning, uint32_t begin, uint32_t end,
			double gain, float* const* pannedAudio, int pannedChannels) noexcept
		{
			const ConverterMatrix& converter = *panning.converter;
			ConverterGains& glide = *panning.converterGains;
			const downmix::Filters& filters = converter.filters;
			downmix::FilterStates& states = *panning.converterState;
			const size_t inputs = std::min(converter.inputs, static_cast<size_t>(std::max(context.channels, 0)));
			const size_t outputs = std::min(converter.outputs, static_cast<size_t>(g_maxFormatSpeakers));
			const size_t cells = std::min(converter.gains.size(), g_maxFormatSpeakers * g_maxFormatSpeakers);
			if (inputs == 0 || outputs == 0 || cells == 0)
				return;
			const auto factor = static_cast<float>(gain);
			states.settle(converter.from, converter.sampleRate, filters);
			// The gains of the graph the channel played before glide to this one's over g_faderSmoothing, so that a
			// level, a solo or a mute doesn't jump at a block's edge: the channel's state keeps where the glide
			// started, and prepareConverterGains sized it with the graph, so nothing here allocates.
			const bool glides = glide.played.size() == cells && glide.to.size() == cells;
			if (glides && !std::equal(glide.to.begin(), glide.to.end(), converter.gains.begin()))
			{
				const auto smoothing = static_cast<uint32_t>(std::llround(converter.sampleRate * g_faderSmoothing));
				// A glide that is still on turns from where it is, not from where it started: the frames it went
				// on by stay as even as they were.
				if (glide.length > 0 && glide.done > 0)
				{
					const float reached = static_cast<float>(glide.done) / static_cast<float>(glide.length);
					for (size_t g = 0; g < cells; ++g)
						glide.played[g] += (glide.to[g] - glide.played[g]) * reached;
				}
				std::copy(converter.gains.begin(), converter.gains.begin() + static_cast<std::ptrdiff_t>(cells),
					glide.to.begin());
				glide.length = smoothing;
				glide.done = 0;
				if (smoothing == 0)
					std::copy(glide.to.begin(), glide.to.end(), glide.played.begin());
			}
			std::array<float, g_maxFormatSpeakers * g_maxFormatSpeakers> ramping{};
			std::array<float, g_maxFormatSpeakers> source{};
			for (uint32_t frame = begin; frame < end; ++frame)
			{
				for (size_t c = 0; c < inputs; ++c)
				{
					const float sample = context.audio[c][frame];
					source[c] = filters.active() ? states.filter(filters, c, sample) : sample;
				}
				const float* gains = converter.gains.data();
				if (glide.length > 0)
				{
					glide.done = std::min(glide.done + 1, glide.length);
					const float done = static_cast<float>(glide.done) / static_cast<float>(glide.length);
					for (size_t g = 0; g < cells; ++g)
						ramping[g] = glide.played[g] + ((glide.to[g] - glide.played[g]) * done);
					gains = ramping.data();
					if (glide.done == glide.length)
					{
						std::copy(glide.to.begin(), glide.to.end(), glide.played.begin());
						glide.length = 0;
					}
				}
				for (size_t t = 0; t < outputs; ++t)
				{
					float sum = 0.0f;
					const float* row = gains + (t * converter.inputs);
					for (size_t c = 0; c < inputs; ++c)
					{
						const float tap = row[c];
						if (tap != 0.0f)
							sum += source[c] * tap;
					}
					if (pannedChannels > 0 && t < static_cast<size_t>(pannedChannels))
						pannedAudio[t][frame] = sum;
					context.audio[t][frame] = sum * factor;
				}
				for (int c = static_cast<int>(outputs); c < context.channels; ++c)
					context.audio[c][frame] = 0.0f;
			}
		}

		bool pannerRampsGliding(const PannerRamps& ramps) noexcept
		{
			return std::any_of(ramps.pan.begin(), ramps.pan.end(),
					   [](const ParameterRamp& ramp) { return ramp.length != 0; }) ||
				std::any_of(ramps.surround.begin(), ramps.surround.end(),
					[](const ParameterRamp& ramp) { return ramp.length != 0; }) ||
				ramps.gainRampLength != 0;
		}

		// Sets the gains that a send's or cue send's surround panner applies: with glide, they go there over smoothing
		// frames from the ones the frame before had, which a change of the destination speakers' states calls for
		// (reference manual p. 829).
		void setSendGains(PannerRamps& ramps, const SurroundGains& gains, uint32_t smoothing, bool glide) noexcept
		{
			if (!ramps.gainsPrimed || !glide)
			{
				ramps.gains = gains;
				ramps.gainTarget = gains;
				ramps.gainRampLength = 0;
				ramps.gainRampDone = 0;
				ramps.gainsPrimed = true;
				return;
			}
			if (gains == ramps.gainTarget)
				return;
			if (smoothing == 0)
			{
				ramps.gains = gains;
				ramps.gainTarget = gains;
				ramps.gainRampLength = 0;
				ramps.gainRampDone = 0;
				return;
			}
			ramps.gainStart = ramps.gains;
			ramps.gainTarget = gains;
			ramps.gainRampLength = smoothing;
			ramps.gainRampDone = 0;
		}

		// The step of that glide that the frames after begin take.
		void stepSendGains(PannerRamps& ramps) noexcept
		{
			if (ramps.gainRampLength == 0)
				return;
			++ramps.gainRampDone;
			if (ramps.gainRampDone >= ramps.gainRampLength)
			{
				ramps.gains = ramps.gainTarget;
				ramps.gainRampLength = 0;
				ramps.gainRampDone = 0;
				return;
			}
			const float t = static_cast<float>(ramps.gainRampDone) / static_cast<float>(ramps.gainRampLength);
			for (size_t source = 0; source < ramps.gains.size(); ++source)
				for (size_t c = 0; c < ramps.gains[source].size(); ++c)
					ramps.gains[source][c] =
						ramps.gainStart[source][c] + ((ramps.gainTarget[source][c] - ramps.gainStart[source][c]) * t);
		}

		void setPannerRamps(PannerRamps& ramps, double pan, double panLeft, double panRight,
			const SurroundPan& surround, uint32_t smoothing, bool fresh) noexcept
		{
			const std::array<double, 3> values{pan, panLeft, panRight};
			const uint32_t length = fresh ? 0 : smoothing;
			for (size_t c = 0; c < ramps.pan.size(); ++c)
				if (fresh || ramps.pan[c].target != values[c])
					ramps.pan[c].set(values[c], length);
			for (size_t field = 0; field < g_pannerFieldCount; ++field)
			{
				const double value = surround.*g_surroundFields[field].member;
				if (fresh || ramps.surround[field].target != value)
					ramps.surround[field].set(value, length);
			}
		}

		// Applies a send's or cue send's panner ramps to frames begin to end. Bypassed, the surround panner plays as
		// the channel's does: pan at the center and the default surround settings.
		void applySendPanner(const graph::ProcessContext& context, const Panning& panning, PannerRamps& ramps,
			uint32_t begin, uint32_t end, uint32_t smoothing) noexcept
		{
			const double pan = ramps.pan[0].next();
			const double panLeft = ramps.pan[1].next();
			const double panRight = ramps.pan[2].next();
			SurroundPan settings;
			for (size_t field = 0; field < g_pannerFieldCount; ++field)
				settings.*g_surroundFields[field].member = ramps.surround[field].next();
			if (panning.panner == Panner::Surround)
			{
				const SpeakerStates states = panning.bypass ? SpeakerStates{} : panning.speakers;
				const bool statesMoved = !panning.bypass && ramps.statesPrimed && !(states == ramps.states);
				ramps.states = states;
				ramps.statesPrimed = true;
				SurroundGains gains{};
				surroundGains(panning.output, context.channels, panning.bypass ? 0.0 : pan,
					panning.bypass ? SurroundPan{} : settings, gains, states);
				setSendGains(ramps, gains, smoothing, statesMoved || ramps.gainRampLength != 0);
				applySurround(context, panning.output, begin, end, 1.0, ramps.gains);
				stepSendGains(ramps);
			}
			else
			{
				applyGains(context, panning, begin, end, 1.0, pan, panLeft, panRight);
			}
		}

		using Points = std::vector<RenderAutomationPoint>;
		using Kind = PlayedLane::Kind;

		// A lane of a parameter that a plugin plays, in a slot or of a hosted plugin instrument.
		bool pluginLane(const PlayedLane& lane) noexcept
		{
			return lane.kind == Kind::Plugin || lane.hostedInstrument;
		}

		// Where a block's automation events go: see AutomationPlayer::play.
		struct Outputs
		{
			graph::EventBuffer& source;
			graph::EventBuffer& fader;
			graph::EventBuffer& plugins;
			uint32_t declick = 0;                // how many frames mute glides
			uint8_t key = 0;                     // a plugin lane's: its slot's index in the program that plays
			graph::EventBuffer* again = nullptr; // see AutomationPlayer::play

			graph::EventBuffer& of(const PlayedLane& lane) const noexcept
			{
				if (lane.kind == Kind::Fader || lane.kind == Kind::Strip)
					return fader;
				return lane.kind == Kind::Plugin ? plugins : source;
			}

			// Adds an event to the lane's events, and with sentAgain (a value set again, not a lane's new one) one for
			// source also to again.
			void add(const PlayedLane& lane, const graph::ProcessEvent& event, bool sentAgain) const noexcept
			{
				graph::EventBuffer& events = of(lane);
				if (events.add(event) && sentAgain && again != nullptr && &events == &source)
					again->add(event);
			}
		};

		// A point on the bent curve between two points.
		double bent(const RenderAutomationPoint& from, const RenderAutomationPoint& to, int64_t position)
		{
			const double x =
				static_cast<double>(position - from.position) / static_cast<double>(to.position - from.position);
			return from.value + ((to.value - from.value) * automationBend(x, from.curve));
		}

		// The value between two points, at a position from the first one up to the second one. Curves are played as
		// straight pieces between the points of the curve every g_automationInterval frames from its start, so the
		// value is the same whatever the block size and wherever playback jumps to.
		double between(const RenderAutomationPoint& from, const RenderAutomationPoint& to, int64_t position)
		{
			if (position >= to.position)
				return to.value;
			switch (from.shape)
			{
			case AutomationShape::Step:
				return from.value;
			case AutomationShape::Linear:
				return from.value +
					((to.value - from.value) *
						(static_cast<double>(position - from.position) /
							static_cast<double>(to.position - from.position)));
			case AutomationShape::Curve:
			{
				const int64_t start =
					from.position + (((position - from.position) / g_automationInterval) * g_automationInterval);
				const int64_t end = std::min<int64_t>(start + g_automationInterval, to.position);
				const double a = bent(from, to, start);
				const double b = end == to.position ? to.value : bent(from, to, end);
				return a + ((b - a) * (static_cast<double>(position - start) / static_cast<double>(end - start)));
			}
			}
			return from.value;
		}

		// The value between two points for a plugin's parameter, up to position: like between(), but curved segments
		// are broken into straight pieces every plugin::g_minParameterSubBlock frames (32), matching the minimum
		// automation sub-block.
		double betweenPlugin(const RenderAutomationPoint& from, const RenderAutomationPoint& to, int64_t position)
		{
			if (position >= to.position)
				return to.value;
			switch (from.shape)
			{
			case AutomationShape::Step:
				return from.value;
			case AutomationShape::Linear:
				return from.value +
					((to.value - from.value) *
						(static_cast<double>(position - from.position) /
							static_cast<double>(to.position - from.position)));
			case AutomationShape::Curve:
			{
				constexpr int64_t interval = plugin::g_minParameterSubBlock;
				const int64_t start = from.position + (((position - from.position) / interval) * interval);
				const int64_t end = std::min<int64_t>(start + interval, to.position);
				const double a = bent(from, to, start);
				const double b = end == to.position ? to.value : bent(from, to, end);
				return a + ((b - a) * (static_cast<double>(position - start) / static_cast<double>(end - start)));
			}
			}
			return from.value;
		}

		// The first point after position.
		size_t after(const Points& points, int64_t position)
		{
			return static_cast<size_t>(
				std::upper_bound(points.begin(), points.end(), position,
					[](int64_t at, const RenderAutomationPoint& point) { return at < point.position; }) -
				points.begin());
		}

		// Whether a position lies in a gap of a lane that keeps its gap points, a MIDI lane without a static value of
		// the channel (see channelAutomation()), which sends nothing there. points aren't empty.
		bool inGap(const Points& points, int64_t position)
		{
			const size_t next = after(points, position);
			return points[next == 0 ? 0 : next - 1].gap;
		}

		// The value of a plugin lane's points at a position, like automationValue() for plugin lanes.
		double pluginValue(const Points& points, int64_t position)
		{
			if (points.empty())
				return 0.0;
			const size_t next = after(points, position);
			if (next == 0)
				return points.front().value;
			if (next == points.size())
				return points.back().value;
			return betweenPlugin(points[next - 1], points[next], position);
		}

		uint32_t midiValue(double value)
		{
			return static_cast<uint32_t>(std::llround(std::clamp(value, 0.0, 1.0) * 4294967295.0));
		}

		// A MIDI lane's value at MIDI 1.0's resolution: 7 bits, 14 for pitch bend.
		uint32_t midi1Value(const PlayedLane& lane, double value)
		{
			const uint32_t full = midiValue(value);
			return lane.target.type == AutomationTargetType::PitchBend ? midi::pitchBendToMidi1(full)
																	   : midi::controllerToMidi1(full);
		}

		// Whether the events have room for a step of a ramp: ramps leave half of them to the source's own events, the
		// notes. The steps they skip only delay the value; the end of a ramp always arrives.
		bool roomForRamp(const graph::EventBuffer& events) noexcept
		{
			return events.size() < events.capacity() / 2;
		}

		// Adds an event that sets the lane's parameter to value at offset, gliding there over ramp frames if the
		// parameter glides; again: it sets the value again (see AutomationPlayer::play).
		void emit(const PlayedLane& lane, uint32_t offset, double value, uint32_t ramp, const Outputs& out,
			bool again = false) noexcept
		{
			using Type = graph::ProcessEvent::Type;
			value = std::clamp(value, lane.minimum, lane.maximum);
			graph::ProcessEvent event;
			event.offset = offset;
			if (lane.kind != Kind::Midi && lane.kind != Kind::Program)
			{
				event.type = Type::Parameter;
				event.parameter = lane.parameter;
				event.parameterValue = value;
				event.ramp = (lane.target.type == AutomationTargetType::Mute ||
								 lane.target.type == AutomationTargetType::SendOn ||
								 lane.target.type == AutomationTargetType::SendPreFader ||
								 lane.target.type == AutomationTargetType::DirectRoute)
					? std::max(ramp, out.declick)
					: ramp;
				event.key = out.key;
				out.add(lane, event, again);
				return;
			}
			if (lane.kind == Kind::Program)
			{
				event.type = Type::Program;
				event.channel = lane.target.channel;
				event.key = static_cast<uint8_t>(lane.parameter);
				event.value = value < 0.0 ? g_noBank : static_cast<uint32_t>(value);
				out.add(lane, event, again);
				return;
			}
			event.channel = lane.target.channel;
			event.value = midiValue(value);
			if (lane.target.type == AutomationTargetType::PitchBend)
			{
				event.type = Type::PitchBend;
			}
			else if (lane.target.type == AutomationTargetType::ChannelPressure)
			{
				event.type = Type::ChannelPressure;
			}
			else if (lane.target.type == AutomationTargetType::PolyPressure)
			{
				event.type = Type::PolyPressure;
				event.key = lane.target.number;
			}
			else
			{
				event.type = Type::Controller;
				event.key = lane.target.number;
			}
			out.add(lane, event, again);
		}

		// Whether a MIDI lane plays one of the controls that a stop puts back to rest (ControlReset).
		bool playsControl(const PlayedLane& lane) noexcept
		{
			graph::ProcessEvent event;
			event.type = lane.target.type == AutomationTargetType::PitchBend ? graph::ProcessEvent::Type::PitchBend
																			 : graph::ProcessEvent::Type::Controller;
			event.key = lane.target.number;
			return (lane.target.type == AutomationTargetType::PitchBend ||
					   lane.target.type == AutomationTargetType::Controller) &&
				controlIndex(event) >= 0;
		}

		// The value a lane sends where it arrives at points at a position (a step, the end of a ramp or a jump between
		// points at one position), if there are points there and they send one: the value from there on, or a
		// terminator's that a gap follows; nothing where a gap starts or where the value doesn't change, unless every:
		// a lane side by side with others (PlayedLane::shared), one of which may have changed the controller since, and
		// whose chase counts that point also where a gap follows.
		std::optional<double> arriving(const Points& points, int64_t at, bool glides, bool every)
		{
			const size_t next = after(points, at);
			if (next == 0 || points[next - 1].position != at)
				return std::nullopt;
			const size_t first = static_cast<size_t>(
				std::lower_bound(points.begin(), points.end(), at,
					[](const RenderAutomationPoint& point, int64_t position) { return point.position < position; }) -
				points.begin());
			size_t last = next;
			while (last > first && points[last - 1].gap)
				--last;
			const bool fromRamp = first > 0 && points[first - 1].shape != AutomationShape::Step;
			// Nothing was sent in a gap, also in virgin territory before the first point, whose gap point is
			// points[0].
			const bool fromGap = points[first == 0 ? 0 : first - 1].gap;
			const double approached = first == 0 || fromRamp ? points[first].value : points[first - 1].value;
			// Otherwise a terminator sends its value only if it changes: one that ends a lane doesn't play it again.
			if (last > first && (every || points[last - 1].value != approached || (fromRamp && !glides) || fromGap))
				return points[last - 1].value;
			return std::nullopt;
		}

		// The value of a lane's latest point at or before position that isn't a gap's, or none before its first point:
		// in a gap after its points the value that playback sent last, which still stands.
		std::optional<double> lastValue(const Points& points, int64_t position)
		{
			size_t next = after(points, position);
			while (next > 0 && points[next - 1].gap)
				--next;
			if (next == 0)
				return std::nullopt;
			return points[next - 1].value;
		}

		// The value a lane with points sets at a start, a locate or a jump to position, or while stopped there: its
		// value there, nothing in a gap, but the value that stands there in a gap after the points of a lane side by
		// side with others (PlayedLane::shared), which another lane's would otherwise replace.
		std::optional<double> chasedValue(const Points& points, bool shared, int64_t position)
		{
			if (!inGap(points, position))
				return automationValue(points, position);
			return shared ? lastValue(points, position) : std::nullopt;
		}

		std::optional<double> chasedValue(const PlayedLane& lane, int64_t position)
		{
			if (pluginLane(lane) && !inGap(lane.points, position))
				return pluginValue(lane.points, position);
			return chasedValue(lane.points, lane.shared, position);
		}

		// The position of a lane's latest point at or before position, or the lowest position before its first point.
		int64_t latestPoint(const Points& points, int64_t position) noexcept
		{
			const size_t next = after(points, position);
			return next == 0 ? std::numeric_limits<int64_t>::min() : points[next - 1].position;
		}

		// Whether a lane sends its value at a start, a locate or a jump to position: of lanes of one target side by
		// side (PlayedLane::shared) that send one there, not before their first points, only the one whose latest
		// point lies latest, the last of them on a tie, as a part's events are chased by position. A lane in a gap
		// after its points counts with its last point, whose value still stands there.
		bool chases(const std::vector<PlayedLane>& lanes, const PlayedLane& lane, int64_t position) noexcept
		{
			if (!lane.shared)
				return true;
			const int64_t own = latestPoint(lane.points, position);
			bool later = false; // the lane compared comes after lane
			for (const PlayedLane& other : lanes)
			{
				if (&other == &lane)
				{
					later = true;
					continue;
				}
				if (!other.shared || !(other.target == lane.target) || !chasedValue(other, position))
					continue;
				const int64_t theirs = latestPoint(other.points, position);
				if (theirs > own || (theirs == own && later))
					return false;
			}
			return true;
		}

		// Whether a lane that doesn't glide sends a step of the ramp from one point to the next at position: every
		// g_automationInterval frames from the ramp's start, a MIDI lane only where its MIDI 1.0 value changes, so that
		// ramps don't flood the events (compared with the step before, which had the same MIDI 1.0 value as the last
		// one sent).
		bool stepsAt(const PlayedLane& lane, const RenderAutomationPoint& from, const RenderAutomationPoint& to,
			int64_t position)
		{
			if (from.shape == AutomationShape::Step || position <= from.position)
				return false;
			const int64_t interval = pluginLane(lane) && from.shape == AutomationShape::Curve
				? plugin::g_minParameterSubBlock
				: g_automationInterval;
			if ((position - from.position) % interval != 0)
				return false;
			return lane.kind != Kind::Midi ||
				midi1Value(lane, between(from, to, position)) !=
				midi1Value(lane, between(from, to, position - interval));
		}

		// Whether a lane's ramp has a step at position (stepsAt).
		bool rampStepAt(const PlayedLane& lane, int64_t position)
		{
			const size_t next = after(lane.points, position);
			return next > 0 && next < lane.points.size() &&
				stepsAt(lane, lane.points[next - 1], lane.points[next], position);
		}

		// Plays an interpolating plugin lane's curves over one transport segment as breakpoints: the segment's start
		// and end samples, with curved segments broken every plugin::g_minParameterSubBlock frames while half of the
		// buffer stays free for notes. The plugin interpolates between the points (VST3's parameter queues), so a
		// linear segment is exact and a step is a hold point at the sample before the jump. True for a lane whose
		// plugin interpolates between changes.
		bool playsBreakpoints(const PlayedLane& lane) noexcept
		{
			return pluginLane(lane) && lane.interpolates;
		}

		void playBreakpointLane(const PlayedLane& lane, const graph::TransportSegment& segment, bool jump, bool chased,
			const Outputs& out) noexcept
		{
			const Points& points = lane.points;
			const int64_t begin = segment.position;
			const int64_t end = begin + segment.frames;
			const auto offset = [&](int64_t at) { return segment.offset + static_cast<uint32_t>(at - begin); };
			const auto point = [&](int64_t at, double value) { emit(lane, offset(at), value, 0, out); };
			if (points.empty())
			{
				// A reported static value is the plugin's own: it must not be sent back (#70).
				if (jump && chased && !lane.reported)
					point(begin, lane.staticValue);
				return;
			}
			if (jump && chased)
				if (const std::optional<double> value = chasedValue(lane, begin))
					point(begin, *value);
			int64_t at = begin;
			for (;;)
			{
				const size_t next = after(points, at);
				if (at < end && (at > begin || !jump))
					if (const std::optional<double> value = arriving(points, at, false, lane.shared))
					{
						// Hold the value before a jump or step, so the plugin's linear segments don't ramp into it.
						if (at > begin)
						{
							const double before = pluginValue(points, at - 1);
							if (before != *value)
								point(at - 1, before);
						}
						point(at, *value);
					}
				if (at >= end || next == points.size())
					break;
				if (next == 0)
				{
					at = std::min(end, points[0].position);
					continue;
				}
				const RenderAutomationPoint& from = points[next - 1];
				const RenderAutomationPoint& to = points[next];
				const int64_t until = std::min(end, to.position);
				if (from.shape != AutomationShape::Step && at < until)
				{
					point(at, betweenPlugin(from, to, at));
					if (from.shape == AutomationShape::Curve)
					{
						const int64_t interval = plugin::g_minParameterSubBlock;
						const int64_t first = from.position + ((((at - from.position) / interval) + 1) * interval);
						for (int64_t grid = first; grid < until && roomForRamp(out.of(lane)); grid += interval)
							point(grid, betweenPlugin(from, to, grid));
					}
					point(until - 1, betweenPlugin(from, to, until - 1));
				}
				at = until;
			}
		}

		// Plays a lane's curve over one transport segment. With jump, playback didn't arrive here from the frame
		// before, so the value at the segment's start is set first, if chased; a lane without points glides there
		// over smoothing frames. That value is set again (AutomationPlayer::play's sentAgain) unless it is new there:
		// renewed, a static value set in this block or points that changed the value there, or a point's that the
		// lane arrives at there or a ramp's step there.
		void playLane(const PlayedLane& lane, const graph::TransportSegment& segment, bool jump, bool chased,
			const Outputs& out, uint32_t smoothing, bool renewed) noexcept
		{
			const Points& points = lane.points;
			const int64_t begin = segment.position;
			const int64_t end = begin + segment.frames;
			const auto offset = [&](int64_t at) { return segment.offset + static_cast<uint32_t>(at - begin); };
			if (points.empty())
			{
				// A reported static value is the plugin's own: it must not be sent back (#70).
				if (jump && chased && !lane.reported)
					emit(lane, segment.offset, lane.staticValue, smoothing, out, !renewed);
				return;
			}
			// The fader and the pre gain glide along ramps; the others get the value at each g_automationInterval
			// frame.
			const bool glides = lane.glides();
			if (jump && chased)
				if (const std::optional<double> value = chasedValue(lane, begin))
					emit(lane, segment.offset, *value, 0, out,
						!renewed && !arriving(points, begin, glides, lane.shared) &&
							(glides || !rampStepAt(lane, begin)));

			int64_t at = begin;
			for (;;)
			{
				const size_t next = after(points, at);
				if (at < end && (at > begin || !jump))
					if (const std::optional<double> value = arriving(points, at, glides, lane.shared))
						emit(lane, offset(at), *value, 0, out);
				if (at >= end || next == points.size())
					break; // after the last point the value stays
				if (next == 0)
				{
					at = std::min(end, points[0].position); // before the first point the value stays too
					continue;
				}

				const RenderAutomationPoint& from = points[next - 1];
				const RenderAutomationPoint& to = points[next];
				const int64_t until = std::min(end, to.position);
				if (from.shape != AutomationShape::Step)
				{
					// Only what glides follows a straight ramp exactly; everything else goes in pieces.
					const bool pieces = !glides || from.shape == AutomationShape::Curve;
					const int64_t grid = pluginLane(lane) && from.shape == AutomationShape::Curve
						? plugin::g_minParameterSubBlock
						: g_automationInterval;
					for (int64_t piece = at; piece < until;)
					{
						int64_t pieceEnd = until;
						if (pieces)
						{
							const int64_t nextGrid = from.position + ((((piece - from.position) / grid) + 1) * grid);
							pieceEnd = std::min(pieceEnd, nextGrid);
						}
						if (glides)
						{
							emit(lane, offset(piece), between(from, to, pieceEnd),
								static_cast<uint32_t>(pieceEnd - piece), out);
						}
						else if ((piece > begin || !jump) && roomForRamp(out.of(lane)) &&
							stepsAt(lane, from, to, piece))
						{
							const double value =
								pluginLane(lane) ? betweenPlugin(from, to, piece) : between(from, to, piece);
							emit(lane, offset(piece), value, 0, out);
						}
						piece = pieceEnd;
					}
				}
				at = until;
			}
		}
	}

	namespace
	{
		// The channel's modulators, and those of the lanes that they move.
		ModulationPlan modulationPlan(const RenderChannel& channel, const std::vector<PlayedLane>& lanes)
		{
			ModulationPlan plan;
			for (size_t place = 0; place < channel.modulators.size(); ++place)
			{
				const RenderModulator& render = channel.modulators[place];
				const Modulator& modulator = render.modulator;
				PlayedModulator played;
				played.id = modulator.id;
				played.type = modulatorType(modulator.type).value_or(ModulatorType::Lfo);
				played.nodes = modulator.nodes;
				played.triggers = render.triggers;
				// Its side-chain input's port on the channel's node, past the hosted instrument's side-chain inputs,
				// which can be any below g_maxSideChainInputs.
				played.sideChainPort =
					render.sideChain.empty() ? -1 : static_cast<int>(g_maxSideChainInputs) + static_cast<int>(place);
				// The types without a Sync Mode have a Note, but for Random, which has a speed.
				played.values.at(ModulatorParameter::SyncMode) = played.type == ModulatorType::Random ? 0.0 : 1.0;
				for (const processors::ParameterInfo& parameter :
					modulatorTypes().at(static_cast<size_t>(played.type)).parameters)
				{
					const auto set = modulator.parameters.find(parameter.id);
					played.values.at(parameter.id) =
						set == modulator.parameters.end() ? parameter.defaultValue : set->second;
				}
				plan.modulators.push_back(std::move(played));
			}
			for (size_t i = 0; i < channel.modulators.size(); ++i)
				for (const ModulatorConnection& connection : channel.modulators[i].modulator.connections)
				{
					ModulationLink link;
					link.modulator = i;
					link.amount = connection.depth;
					link.bipolar = connection.bipolar;
					link.parameter = connection.target.parameter;
					if (connection.modulator != 0)
					{
						const auto other = std::find_if(plan.modulators.begin(), plan.modulators.end(),
							[&connection](const PlayedModulator& each) { return each.id == connection.modulator; });
						if (other == plan.modulators.end())
							continue; // bypassed
						const processors::ParameterInfo* parameter = processors::findParameter(
							modulatorTypes().at(static_cast<size_t>(other->type)), link.parameter);
						if (parameter == nullptr)
							continue;
						link.modulated = static_cast<size_t>(other - plan.modulators.begin());
						link.minimum = parameter->minimum;
						link.maximum = parameter->maximum;
						plan.links.push_back(link);
						continue;
					}
					// A lane that isn't there, as an instrument's while its track is frozen, waits.
					const auto lane = std::find_if(lanes.begin(), lanes.end(),
						[&connection](const PlayedLane& each) { return each.target == connection.target; });
					if (lane == lanes.end())
						continue;
					ModulationTarget target;
					if (lane->kind == Kind::Plugin)
						target.route = ModulationRoute::Plugin;
					else if (lane->kind == Kind::Instrument)
						target.route = ModulationRoute::Source;
					target.parameter = lane->parameter;
					target.slot = lane->target.slot;
					target.value = lane->staticValue;
					target.minimum = lane->minimum;
					target.maximum = lane->maximum;
					target.glides = lane->glides();
					target.reported = lane->reported;
					target.automated = !lane->points.empty();
					target.interpolates = playsBreakpoints(*lane);
					const auto same = std::find_if(plan.targets.begin(), plan.targets.end(),
						[&target](const ModulationTarget& each)
						{
							return each.route == target.route && each.parameter == target.parameter &&
								each.slot == target.slot;
						});
					link.target = static_cast<int>(same - plan.targets.begin());
					if (same == plan.targets.end())
						plan.targets.push_back(target);
					plan.links.push_back(link);
				}
			return plan;
		}
	}

	std::set<uint32_t> automatedInstrumentParameters(const RenderChannel& channel)
	{
		std::set<uint32_t> ids;
		for (const RenderAutomationLane& lane : channel.automation)
			if (lane.target.type == AutomationTargetType::Instrument)
				ids.insert(lane.target.parameter);
		for (const RenderModulator& render : channel.modulators)
			for (const ModulatorConnection& connection : render.modulator.connections)
				if (connection.modulator == 0 && connection.target.type == AutomationTargetType::Instrument)
					ids.insert(connection.target.parameter);
		return ids;
	}

	std::unique_ptr<ChannelAutomation> channelAutomation(const RenderChannel& channel, double maxVolume)
	{
		auto automation = std::make_unique<ChannelAutomation>();
		automation->instrument = channel.instrument;
		std::vector<PlayedLane>& lanes = automation->lanes;
		// The mute button, while no mute automation plays (RenderChannel::muted): the gaps of a mute lane have it too.
		const PlayedLane mute{{AutomationTargetType::Mute, 0, 0, 0, 0}, Kind::Fader, ChannelFader::Mute,
			channel.muted ? 1.0 : 0.0, 0.0, 1.0, {}};
		if (channel.format != ChannelFormat::None)
		{
			lanes.push_back({{AutomationTargetType::Volume, 0, 0, 0, 0}, Kind::Fader, ChannelFader::Volume,
				channel.volume, 0.0, volumeGain(maxVolume), {}});
			lanes.push_back(
				{{AutomationTargetType::Pan, 0, 0, 0, 0}, Kind::Fader, ChannelFader::Pan, channel.pan, -1.0, 1.0, {}});
			lanes.push_back({{AutomationTargetType::PanLeft, 0, 0, 0, 0}, Kind::Fader, ChannelFader::PanLeft,
				channel.panLeft, -1.0, 1.0, {}});
			lanes.push_back({{AutomationTargetType::PanRight, 0, 0, 0, 0}, Kind::Fader, ChannelFader::PanRight,
				channel.panRight, -1.0, 1.0, {}});
			lanes.push_back(mute);
		}
		else if (channel.type == TrackType::Midi)
		{
			lanes.push_back(mute);
		}
		// A silent MIDI track sends its instrument nothing: the snapshot leaves a soloed-out or disabled one's notes
		// and controllers out, a muted one's play into its strip's mute, and the player leaves its MIDI volume and pan,
		// program and MIDI automation out, so it doesn't change what other tracks play there. Its mute lane plays, so
		// its mute still ends the notes that sound.
		automation->silent = channel.type == TrackType::Midi && channel.silent;
		automation->quiet = (channel.type == TrackType::Midi || channel.type == TrackType::Instrument) && channel.quiet;
		automation->buttonMuted = channel.type == TrackType::Midi && channel.muted;
		for (const auto& [number, value] :
			{std::pair{uint8_t{7}, channel.midiVolume}, std::pair{uint8_t{10}, channel.midiPan}})
			if (value)
				lanes.push_back({{AutomationTargetType::Controller, 0, number, channel.midiChannel, 0}, Kind::Midi, 0,
					static_cast<double>(midi::controllerFromMidi1(static_cast<uint8_t>(*value))) / 4294967295.0, 0.0,
					1.0, {}});
		// A drum machine's pads have more parameters than a block's events can hold: those without automation reach it
		// with its samples (#182). The sampler's envelope nodes too: they reach it with the channel's values
		// (Sampler::setModulationValues), and aren't automatable.
		const bool drums = channel.instrument == "drumMachine";
		const bool sampler = channel.instrument == "sampler";
		const std::set<uint32_t> automated = drums ? automatedInstrumentParameters(channel) : std::set<uint32_t>();
		if (const processors::BuiltinInfo* info = processors::findBuiltin(channel.instrument))
			for (const processors::ParameterInfo& parameter : info->parameters)
			{
				if (drums && parameter.id < processors::DrumMachine::MasterLevel && automated.count(parameter.id) == 0)
					continue;
				if (sampler && parameter.id >= processors::g_samplerNodeBase)
					continue;
				const auto set = channel.instrumentParameters.find(parameter.id);
				const double value = set != channel.instrumentParameters.end() ? set->second : parameter.defaultValue;
				lanes.push_back({{AutomationTargetType::Instrument, parameter.id, 0, 0, 0}, Kind::Instrument,
					parameter.id, value, parameter.minimum, parameter.maximum, {}});
			}
		// The hosted plugin instrument's reported parameters (#73), for its slot.
		if (channel.instrumentSlot)
			for (const RenderPluginParameter& parameter : channel.instrumentSlot->parameterInfos)
			{
				const auto set = channel.instrumentSlot->parameters.find(parameter.id);
				const bool reported = parameter.fromPlugin || set == channel.instrumentSlot->parameters.end();
				PlayedLane lane{{AutomationTargetType::Instrument, parameter.id, 0, 0, 0}, Kind::Instrument,
					parameter.id, reported ? parameter.value : set->second, parameter.minimum, parameter.maximum, {}};
				lane.reported = reported;
				lane.interpolates = parameter.interpolates;
				lane.hostedInstrument = true;
				lanes.push_back(std::move(lane));
			}
		// The parameters of the MIDI effects in its MIDI insert and send slots, for its sequencer, and of the inserts
		// of the source that feeds it as a layer.
		if (channel.type == TrackType::Midi || channel.type == TrackType::Instrument)
			for (uint8_t number = 0; number < midi::g_feedSlots + midi::g_effectSlots; ++number)
			{
				if (number >= midi::g_feedSlots && !channel.layerFeed)
					break;
				const midi::EffectRack& sendsOrFeed =
					number >= midi::g_feedSlots ? channel.layerFeed->midiInserts : channel.midiSends;
				const midi::EffectSlot& slot = (number < midi::g_effectSlots ? channel.midiInserts : sendsOrFeed)
												   .slots[number % midi::g_effectSlots];
				if (const processors::BuiltinInfo* info = processors::findMidiEffect(slot.effect))
					for (const processors::ParameterInfo& parameter : info->parameters)
						lanes.push_back({{AutomationTargetType::MidiEffect, parameter.id, number, 0, 0},
							Kind::MidiEffect, midi::g_effectEvents + (uint32_t{number} * 256) + parameter.id,
							parameter.id < slot.parameters.size() ? slot.parameters[parameter.id]
																  : parameter.defaultValue,
							parameter.minimum, parameter.maximum, {}});
			}
		if (channel.format != ChannelFormat::None)
			for (const processors::ParameterInfo& parameter : stripParameters())
			{
				if (!pannerHasParameter(channel.panner, parameter.id))
					continue;
				// The pre gain glides as a linear gain, like the fader's volume.
				const auto unit = [&parameter](double value)
				{ return parameter.id == StripParameter::PreGain ? dsp::dbToGain(value) : value; };
				lanes.push_back({{AutomationTargetType::Strip, parameter.id, 0, 0, 0}, Kind::Strip,
					g_stripEvents + parameter.id, unit(stripValue(channel.sections, parameter.id)),
					unit(parameter.minimum), unit(parameter.maximum), {}});
			}
		if (channel.format != ChannelFormat::None && channel.panner == Panner::Surround)
		{
			const SurroundPan& surround = channel.sections.surround;
			lanes.push_back({{AutomationTargetType::Strip, StripParameter::ObjectZones, 0, 0, 0}, Kind::Strip,
				g_stripEvents + StripParameter::ObjectZones, static_cast<double>(surround.objectZones), 0.0, 255.0,
				{}});
			lanes.push_back({{AutomationTargetType::Strip, StripParameter::SpeakerSnap, 0, 0, 0}, Kind::Strip,
				g_stripEvents + StripParameter::SpeakerSnap, surround.speakerSnap ? 1.0 : 0.0, 0.0, 1.0, {}});
			lanes.push_back({{AutomationTargetType::Strip, StripParameter::ObjectSize, 0, 0, 0}, Kind::Strip,
				g_stripEvents + StripParameter::ObjectSize, surround.objectSize, 0.0, 100.0, {}});
		}
		for (const RenderSlot& slot : channel.slots)
		{
			std::set<uint32_t> listed;
			if (const processors::BuiltinInfo* info = processors::findBuiltinPlugin(slot.plugin))
			{
				// The values set apply on top of the plugin's state (Slot::parameters).
				for (const processors::ParameterInfo& parameter : info->parameters)
				{
					listed.insert(parameter.id);
					lanes.push_back({AutomationTarget{AutomationTargetType::Plugin, parameter.id, 0, 0, slot.id},
						Kind::Plugin, parameter.id,
						processors::BuiltinPlugin::staticValue(parameter, slot.parameters, slot.state.get()),
						parameter.minimum, parameter.maximum, {}});
				}
			}
			// What the plugin reported when the engine made it (#70), for a plugin that isn't built in or has
			// parameters of its own; the value it had then is the static one, unless a value was set on top of its
			// state. A value the plugin reported itself isn't sent back.
			for (const RenderPluginParameter& parameter : slot.parameterInfos)
			{
				if (listed.count(parameter.id) != 0)
					continue;
				const auto set = slot.parameters.find(parameter.id);
				const bool reported = parameter.fromPlugin || set == slot.parameters.end();
				PlayedLane lane{{AutomationTargetType::Plugin, parameter.id, 0, 0, slot.id}, Kind::Plugin, parameter.id,
					reported ? parameter.value : set->second, parameter.minimum, parameter.maximum, {}};
				lane.reported = reported;
				lane.interpolates = parameter.interpolates;
				lanes.push_back(std::move(lane));
			}
		}
		const bool midi = channel.type == TrackType::Midi || channel.type == TrackType::Instrument;
		// Static controls seed both taps too: automation may reach the old graph before the new one.
		for (const RenderSend& send : channel.sends)
		{
			const auto number = static_cast<uint8_t>(send.number + 1);
			for (const auto type :
				{AutomationTargetType::SendLevel, AutomationTargetType::SendOn, AutomationTargetType::SendPreFader})
			{
				size_t index = 0;
				if (type == AutomationTargetType::SendOn)
					index = g_maxSends;
				if (type == AutomationTargetType::SendPreFader)
					index = 2 * g_maxSends;
				double value = send.level;
				if (type == AutomationTargetType::SendOn)
					value = send.on ? 1.0 : 0.0;
				if (type == AutomationTargetType::SendPreFader)
					value = send.preFader ? 1.0 : 0.0;
				lanes.push_back(
					{{type, 0, number, 0, 0}, Kind::Fader, g_sendEvents + static_cast<uint32_t>(index + send.number),
						value, 0.0, type == AutomationTargetType::SendLevel ? volumeGain(maxVolume) : 1.0, {}});
				if (std::any_of(channel.automation.begin(), channel.automation.end(),
						[type, number](const RenderAutomationLane& lane)
						{ return lane.target.type == type && lane.target.number == number; }))
					automation->readingSends[index + send.number] = true;
			}
		}
		// The switches' static values, with and without switch lanes: the gates that a first lane adds start at what
		// the channel plays. A slot without a destination is off.
		if (channel.format != ChannelFormat::None)
			for (int slot = 0; slot < static_cast<int>(g_maxDirectRoutes); ++slot)
			{
				const bool on = std::any_of(channel.directRoutes.begin(), channel.directRoutes.end(),
					[slot](const RenderDirectRoute& route) { return route.slot == slot && route.on; });
				lanes.push_back(
					{{AutomationTargetType::DirectRoute, 0, static_cast<uint8_t>(slot + 1), 0, 0}, Kind::Fader,
						g_sendEvents + static_cast<uint32_t>(g_directRouteControls) + static_cast<uint32_t>(slot),
						on ? 1.0 : 0.0, 0.0, 1.0, {}});
			}
		// Lanes of one target play side by side, each its own points: lanes of one controller on several MIDI
		// channels, which a MIDI track set to a channel plays on its own (rendersnapshot.cpp), as it plays the parts'
		// events of several channels. The first takes the static value; a lane added below has none.
		const size_t statics = lanes.size();
		std::vector<bool> taken(statics, false);
		for (const RenderAutomationLane& lane : channel.automation)
		{
			const auto end = lanes.begin() + static_cast<std::ptrdiff_t>(statics);
			const auto match = std::find_if(
				lanes.begin(), end, [&lane](const PlayedLane& played) { return played.target == lane.target; });
			const bool hasStatic = match != end && !taken[static_cast<size_t>(match - lanes.begin())];
			PlayedLane* played = nullptr;
			if (hasStatic)
			{
				taken[static_cast<size_t>(match - lanes.begin())] = true;
				played = &*match;
			}
			else if (midi &&
				(lane.target.type == AutomationTargetType::Controller ||
					lane.target.type == AutomationTargetType::PitchBend ||
					lane.target.type == AutomationTargetType::ChannelPressure ||
					lane.target.type == AutomationTargetType::PolyPressure))
			{
				played = &lanes.emplace_back(PlayedLane{lane.target, Kind::Midi, 0, 0.0, 0.0, 1.0, {}});
			}
			// Anything else, e.g. a parameter of an instrument the channel no longer plays, waits.
			if (played == nullptr)
				continue;
			played->points = lane.points;
			// Gaps play the static value, as ordinary steps; a mute lane's have the mute button's (see
			// RenderAutomationPoint::gap). MIDI lanes without a static value of the channel keep their gap points and
			// send nothing in their gaps, like a lane that doesn't read.
			if (hasStatic)
				for (RenderAutomationPoint& point : played->points)
					if (point.gap)
					{
						if (lane.target.type != AutomationTargetType::Mute)
							point.value = played->staticValue;
						point.gap = false;
					}
		}
		// Lanes side by side: each sends nothing before its first point, the first its static value there, so that a
		// lane that didn't send where playback started sends its first point's value when it arrives there.
		for (size_t i = 0; i < lanes.size(); ++i)
		{
			PlayedLane& lane = lanes[i];
			lane.shared = lane.kind == Kind::Midi && !lane.points.empty() &&
				std::count_if(lanes.begin(), lanes.end(),
					[&lane](const PlayedLane& other) { return other.target == lane.target; }) > 1;
			if (lane.shared && !lane.points.front().gap)
			{
				const bool hasStatic = i < statics;
				lane.points.insert(lane.points.begin(),
					RenderAutomationPoint{lane.points.front().position, hasStatic ? lane.staticValue : 0.0,
						AutomationShape::Step, 0.0, !hasStatic});
			}
		}
		automation->modulation = modulationPlan(channel, lanes);
		for (const ModulationTarget& target : automation->modulation.targets)
			if (target.route == ModulationRoute::Fader && target.parameter >= g_sendEvents &&
				target.parameter < g_sendEvents + g_maxSends)
				automation->readingSends[target.parameter - g_sendEvents] = true;
		// The program first, so the instrument has the patch before the controllers. No automation lane targets it.
		if (channel.program)
			lanes.insert(lanes.begin(),
				PlayedLane{{AutomationTargetType::Controller, 0, 0, channel.midiChannel, 0}, Kind::Program,
					static_cast<uint32_t>(*channel.program), channel.bank ? static_cast<double>(*channel.bank) : -1.0,
					-1.0, static_cast<double>(g_maxBank), {}});
		return automation;
	}

	std::unique_ptr<ChannelAutomation> busAutomation(const RenderBus& bus, double maxVolume)
	{
		// The channel's volume, strip lanes, direct routing switches and plugin lanes are the bus's: it has no panner,
		// mute or sends to automate.
		RenderChannel channel;
		channel.format = bus.format;
		channel.volume = volumeGain(bus.volume);
		channel.sections = bus.sections;
		channel.automation = bus.automation;
		channel.slots = bus.slots;
		for (int slot = 0; slot < static_cast<int>(g_maxDirectRoutes); ++slot)
			channel.directRoutes.push_back({slot, {}, ((bus.directRouting.actives >> slot) & 1) != 0});
		std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, maxVolume);
		automation->lanes.erase(std::remove_if(automation->lanes.begin(), automation->lanes.end(),
									[](const PlayedLane& lane)
									{
										return lane.kind != PlayedLane::Kind::Strip &&
											lane.kind != PlayedLane::Kind::Plugin &&
											lane.target.type != AutomationTargetType::DirectRoute &&
											lane.target.type != AutomationTargetType::Volume;
									}),
			automation->lanes.end());
		return automation;
	}

	bool PlayedLane::operator==(const PlayedLane& other) const
	{
		if (std::tie(target, kind, parameter, minimum, maximum, points) !=
			std::tie(other.target, other.kind, other.parameter, other.minimum, other.maximum, other.points))
			return false;
		if (reported != other.reported || interpolates != other.interpolates ||
			hostedInstrument != other.hostedInstrument)
			return false;
		// A reported static value is the plugin's own: its changes must not make the channel send its lanes again
		// (#70). A value set by the host does, so that it reaches the plugin.
		return reported || staticValue == other.staticValue;
	}

	bool PlayedLane::glides() const
	{
		return kind == Kind::Fader ||
			(kind == Kind::Strip &&
				(parameter == g_stripEvents + StripParameter::PreGain ||
					(isSurroundPan(parameter - g_stripEvents) && !isObjectModeParameter(parameter - g_stripEvents))));
	}

	double automationValue(const std::vector<RenderAutomationPoint>& points, int64_t position)
	{
		if (points.empty())
			return 0.0;
		const size_t next = after(points, position);
		if (next == 0)
			return points.front().value;
		if (next == points.size())
			return points.back().value;
		return between(points[next - 1], points[next], position);
	}

	uint32_t AutomationDelays::of(const PlayedLane& lane, size_t slot) const noexcept
	{
		switch (lane.kind)
		{
		case Kind::Fader:
			return fader;
		case Kind::Strip:
			if (isSurroundPan(lane.parameter - g_stripEvents))
				return fader;
			return isPreSection(lane.parameter - g_stripEvents) ? pre : strip;
		case Kind::Plugin:
			return slot < slots.size() ? slots[slot] : 0;
		case Kind::Instrument:
		case Kind::Midi:
		case Kind::Program:
		case Kind::MidiEffect:
			return instrument;
		}
		return 0;
	}

	bool AutomationDelays::operator==(const AutomationDelays& other) const noexcept
	{
		return pre == other.pre && strip == other.strip && fader == other.fader && slots == other.slots &&
			instrument == other.instrument;
	}

	AutomationPlayer::AutomationPlayer() : m_automation(std::make_unique<const ChannelAutomation>())
	{
	}

	graph::TransportBlock AutomationPlayer::instrumentTransport(const graph::TransportBlock& transport, uint32_t delay,
		uint32_t frames, double sampleRate,
		std::array<graph::TransportSegment, TransportHistory::g_capacity>& segments) const noexcept
	{
		graph::TransportBlock source = transport;
		source.segments = segments.data();
		source.segmentCount = 0;
		source.recording = false;
		source.countInFrames = 0;
		m_history.before(delay, frames,
			[&](const TransportHistory::Part& part)
			{
				if (part.offset == 0)
					source.position = part.position;
				if (!part.playing)
					return;
				graph::TransportSegment& segment = segments[source.segmentCount++];
				segment = part.stamp;
				segment.offset = part.offset;
				segment.frames = part.frames;
				segment.position = part.position;
				segment.lap = segment.lap && part.moved;
				source.recording = source.recording || segment.recording;
			});
		source.playing = source.segmentCount != 0;
		if (source.tempoMap != nullptr)
			source.tempo = source.tempoMap->bpmAt(source.tempoMap->toTicks(source.position, sampleRate));
		return source;
	}

	void AutomationPlayer::setAutomation(std::unique_ptr<ChannelAutomation> automation, rt::BlockGenerations blocks)
	{
		automation->revision = ++m_revision;
		const ChannelAutomation& old = m_automation.latest();
		// What the audio thread heard last (m_heardPlayed), or may hear last before it plays this automation: the
		// automation it plays now, read first, so that one it moved on from since is m_heardPlayed by then, and those
		// of the graphs a block may still run; no other.
		const std::array<const ChannelAutomation*, 2> still = m_automation.kept(blocks);
		const ChannelAutomation* used = m_automation.used();
		const uint64_t heard = m_heardPlayed.load();
		const auto heardSet = std::find_if(m_heardLanes.begin(), m_heardLanes.end(),
			[heard](const HeardLanes& set) { return heard != 0 && set.revision == heard; });
		const std::vector<PlayedLane>* heardLast = heardSet != m_heardLanes.end() ? &heardSet->lanes : nullptr;
		std::array<const ChannelAutomation*, 3> mayHear{still[0], still[1], used};
		for (const ChannelAutomation*& other : mayHear)
			if (other != nullptr && (other->silent || other->revision <= heard))
				other = nullptr;
		automation->content = automation->instrument == old.instrument && automation->lanes == old.lanes &&
				automation->silent == old.silent && automation->readingSends == old.readingSends &&
				automation->modulation.sameButReported(old.modulation)
			? old.content
			: automation->revision;
		automation->modulator = old.modulator;
		if (automation->modulator == nullptr && !automation->modulation.modulators.empty())
			automation->modulator = std::make_shared<ModulationPlayer>();
		const auto revisioned = [](const PlayedLane& lane)
		{ return lane.kind == Kind::Program || lane.kind == Kind::Midi; };
		for (size_t i = 0; i < automation->lanes.size(); ++i)
		{
			PlayedLane& lane = automation->lanes[i];
			if (!revisioned(lane))
				continue;
			// The same as before, or as when the track was last heard: a value changed and changed back while it
			// was silent doesn't go out again.
			const auto same = [&lane](const std::vector<PlayedLane>& lanes) -> const PlayedLane*
			{
				const auto found = std::find(lanes.begin(), lanes.end(), lane);
				return found != lanes.end() ? &*found : nullptr;
			};
			const PlayedLane* previous = same(old.lanes);
			const PlayedLane* kept = previous;
			if (kept == nullptr && heardLast != nullptr &&
				std::all_of(mayHear.begin(), mayHear.end(), [&same](const ChannelAutomation* other)
					{ return other == nullptr || same(other->lanes) != nullptr; }))
				kept = same(*heardLast);
			lane.revision = kept != nullptr ? kept->revision : automation->revision;
			if (lane.points.empty())
				continue;
			if (previous != nullptr)
			{
				lane.replaced = previous->replaced;
				continue;
			}
			// The lane it replaced: the one of its target that comes as often before it, as lanes of one target side
			// by side keep their order.
			const auto ofTarget = [&lane](const PlayedLane& other) { return other.target == lane.target; };
			const auto before = std::count_if(
				automation->lanes.begin(), automation->lanes.begin() + static_cast<std::ptrdiff_t>(i), ofTarget);
			auto match = std::find_if(old.lanes.begin(), old.lanes.end(), ofTarget);
			for (auto n = before; n > 0 && match != old.lanes.end(); --n)
				match = std::find_if(std::next(match), old.lanes.end(), ofTarget);
			if (match != old.lanes.end() && match->kind == Kind::Midi)
				lane.replaced = match->points;
		}
		// The ones the audio thread may have heard last once it plays this one.
		m_heardLanes.erase(std::remove_if(m_heardLanes.begin(), m_heardLanes.end(),
							   [&](const HeardLanes& set)
							   {
								   return set.revision != heard && set.revision != old.revision &&
									   (used == nullptr || set.revision != used->revision) &&
									   set.revision != still[0]->revision && set.revision != still[1]->revision;
							   }),
			m_heardLanes.end());
		if (!automation->silent)
		{
			HeardLanes& set = m_heardLanes.emplace_back();
			set.revision = automation->revision;
			std::copy_if(automation->lanes.begin(), automation->lanes.end(), std::back_inserter(set.lanes), revisioned);
		}
		m_automation.publish(std::move(automation), blocks);
	}

	void AutomationPlayer::modulate(const graph::TransportBlock& transport, const graph::AudioBus* sideChain,
		int sideChainCount, uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots,
		const std::vector<const graph::Processor*>& processors, graph::EventBuffer& source, graph::EventBuffer& fader,
		graph::EventBuffer& plugins) noexcept
	{
		const ChannelAutomation& automation = m_automation.acquire(transport.generation);
		if (automation.modulator)
			automation.modulator->process(automation, m_fresh, transport, sideChain, sideChainCount, frames, sampleRate,
				slots, processors, m_delays, source, fader, plugins);
	}

	void AutomationPlayer::modulateLate(const graph::TransportBlock& transport, const float* const* audio,
		int audioChannels, const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames, double sampleRate,
		const std::vector<ObjectId>& slots, const std::vector<const graph::Processor*>& processors,
		const graph::EventBuffer& sourceEvents, graph::EventBuffer& source, graph::EventBuffer& fader,
		graph::EventBuffer& plugins) noexcept
	{
		const ChannelAutomation& automation = m_automation.acquire(transport.generation);
		if (automation.modulator)
			automation.modulator->processLate(automation, transport, audio, audioChannels, sideChain, sideChainCount,
				frames, sampleRate, slots, processors, m_delays, sourceEvents, source, fader, plugins);
	}

	void AutomationPlayer::play(const graph::TransportBlock& transport, const std::vector<const void*>& processors,
		const std::vector<ObjectId>& slots, graph::EventBuffer& source, graph::EventBuffer& fader,
		graph::EventBuffer& plugins, uint32_t smoothing, graph::EventBuffer* sentAgain, ObjectId midiOutput,
		bool chaseSendLevels, const AutomationDelays& delays, bool keepsControls) noexcept
	{
		const ChannelAutomation& automation = m_automation.acquire(transport.generation);
		const bool midiReset = m_midiReset.exchange(false, std::memory_order_acquire);
		m_quiet = automation.quiet;
		m_readingSends.store(automation.readingSends.to_ullong(), std::memory_order_relaxed);
		if (sentAgain != nullptr)
			sentAgain->clear();
		// The first values of a new channel don't glide, not even mute's.
		m_fresh = m_played == 0;
		const uint32_t declick = m_fresh ? 0 : smoothing;
		// Where a lane's events go: a plugin lane's are keyed by its slot's index in the program that plays, and go
		// nowhere when that program doesn't have its slot (yet, or any more).
		const auto outputs = [&](const PlayedLane& lane) noexcept -> std::optional<Outputs>
		{
			Outputs out{source, fader, plugins, declick, 0, sentAgain};
			if (lane.kind != Kind::Plugin)
				return out;
			const auto slot = std::find(slots.begin(), slots.end(), lane.target.slot);
			if (slot == slots.end())
				return std::nullopt;
			out.key = static_cast<uint8_t>(slot - slots.begin());
			return out;
		};
		// New automation, or a new source processor (e.g. another instrument) or plugin that hasn't had the values
		// yet, or another MIDI destination, also where the automation is unchanged.
		const size_t count = std::min(processors.size(), m_processors.size());
		const bool newProcessors = midiOutput != m_midiOutput || count != m_processorCount ||
			!std::equal(
				processors.begin(), processors.begin() + static_cast<std::ptrdiff_t>(count), m_processors.begin());
		// New automation plays its values again, unless only quiet changed (ChannelAutomation::content).
		const bool changed = automation.content != m_playedContent || newProcessors;
		// The program and the MIDI controllers without points go out again only when they changed since the track was
		// last heard, for a new processor, a start, a locate or a jump, and the controllers after a new program: other
		// new automation, e.g. a new MIDI volume, or the track being heard again would override a program change or
		// controller a part has played. A silent MIDI track plays none of them.
		const uint64_t heard = m_heard;
		const bool silent = automation.silent;
		const auto midi = [](const PlayedLane& lane) { return lane.kind == Kind::Midi || lane.kind == Kind::Program; };
		const bool programChanged = newProcessors ||
			std::any_of(automation.lanes.begin(), automation.lanes.end(),
				[heard](const PlayedLane& lane) { return lane.kind == Kind::Program && lane.revision > heard; });
		const auto again = [&](const PlayedLane& lane)
		{
			if (lane.kind == Kind::Program)
				return programChanged;
			if (lane.kind == Kind::Midi && lane.points.empty())
				return programChanged || lane.revision > heard;
			return changed ||
				(chaseSendLevels &&
					(isSendAutomation(lane.target.type) || lane.target.type == AutomationTargetType::DirectRoute));
		};
		// Not heard: a silent MIDI track, or an instrument track that is soloed out or disabled, whose sequencer may
		// miss its parts' events too.
		const bool absent = silent || automation.quiet;
		const auto hear = [&](bool moved, bool playing)
		{
			if (!silent)
				m_heard = automation.revision;
			else if (moved || newProcessors)
				m_heard = 0;
			m_heardPlayed.store(m_heard);
			if (!absent)
			{
				m_missed = HeardAgain::No;
			}
			else if (moved)
			{
				if (automation.quiet)
					m_missed = HeardAgain::Quiet;
				else
					// A jump while only its button mutes it goes back from the full chase to the kinds its channel
					// sends; a stop keeps it, where the strip gets no chase.
					m_missed = playing ? HeardAgain::Muted : std::max(m_missed, HeardAgain::Muted);
			}
		};
		// Heard again after playback moved while it was absent: its parts are chased after what it sends here.
		m_heardAgain->store(absent ? HeardAgain::No : m_missed, std::memory_order_relaxed);
		m_buttonMuted->store(automation.buttonMuted, std::memory_order_relaxed);
		// New static values glide, unless they are the first ones.
		const bool revised = automation.revision != m_played && m_played != 0;
		const auto glide = [revised, smoothing](const PlayedLane& lane)
		{ return revised && lane.smooth ? smoothing : 0; };
		// A program or MIDI controller without points whose value is new in this block (PlayedLane::revision) isn't
		// set again: a MIDI track's mute sends what it kept before it, as before a lane's new value. Nor is a MIDI
		// lane's value where new points changed it (PlayedLane::replaced), nor are the MIDI controllers that a new
		// program brings along, which go out after it.
		const uint64_t played = m_played;
		const bool newProgram = std::any_of(automation.lanes.begin(), automation.lanes.end(),
			[played](const PlayedLane& lane) { return lane.kind == Kind::Program && lane.revision > played; });
		const auto renewed = [played, newProgram, &midi](const PlayedLane& lane, int64_t position)
		{
			if (newProgram && midi(lane))
				return true;
			if (lane.revision <= played)
				return false;
			return lane.points.empty() || lane.replaced.empty() ||
				chasedValue(lane.points, lane.shared, position) != chasedValue(lane.replaced, lane.shared, position);
		};
		m_played = automation.revision;
		m_playedContent = automation.content;
		std::copy_n(processors.begin(), count, m_processors.begin());
		m_processorCount = count;
		m_midiOutput = midiOutput;

		// Another delay than in the last block, e.g. as a plugin before the fader went: playback jumps for the lane.
		const AutomationDelays last = m_delays;
		const bool anyShifted = !(delays == last);
		if (delays.frames != 0)
			m_delays = delays;
		const auto shifted = [&](const PlayedLane& lane, size_t slot)
		{ return anyShifted && delays.of(lane, slot) != last.of(lane, slot); };
		// A lane while the transport stands at a position, and one over frames that play.
		const auto stand =
			[&](const PlayedLane& lane, const Outputs& out, uint32_t offset, int64_t position, bool moved, bool isAgain)
		{
			if ((silent && midi(lane)) || !(moved || isAgain) || !chases(automation.lanes, lane, position))
				return;
			const std::optional<double> value = lane.points.empty() ? lane.staticValue : chasedValue(lane, position);
			// A reported static value is the plugin's own: it must not be sent back (#70).
			if (value && !(lane.points.empty() && lane.reported))
				emit(lane, offset, *value, glide(lane), out, !renewed(lane, position));
		};
		const auto run = [&](const PlayedLane& lane, const Outputs& out, const graph::TransportSegment& segment,
							 bool jump, bool first)
		{
			if (silent && midi(lane))
				return;
			const bool chased = chases(automation.lanes, lane, segment.position);
			if (playsBreakpoints(lane))
				playBreakpointLane(lane, segment, jump, chased, out);
			else
				playLane(lane, segment, jump, chased, out, first && changed ? glide(lane) : 0,
					first && renewed(lane, segment.position));
		};
		// The lanes whose audio is late, where the transport was when it played.
		m_history.add(transport, delays.frames);
		if (const AutomationDelays none; !(delays == none))
			for (const PlayedLane& lane : automation.lanes)
			{
				const std::optional<Outputs> found = outputs(lane);
				if (!found)
					continue;
				const Outputs& out = *found;
				const uint32_t delay = delays.of(lane, out.key);
				if (delay == 0)
					continue;
				bool first = true;
				m_history.before(delay, delays.frames,
					[&](const TransportHistory::Part& part)
					{
						const bool isAgain = first && (again(lane) || shifted(lane, out.key) || m_chaseDelayed);
						if (part.playing)
							run(lane, out, {part.offset, part.frames, part.position}, part.moved || isAgain, first);
						else
							stand(lane, out, part.offset, part.position, part.moved, isAgain);
						first = false;
					});
			}
		m_chaseDelayed = delays.frames == 0 && (m_chaseDelayed || changed);

		// The others follow the transport as it is.
		if (!transport.playing)
		{
			// A stop where playback ended isn't a move, as for the sequencer and a MIDI track's mute: the values
			// stay as playback left them, also those a part played.
			// The first block of all is one: the values go out at the cursor.
			const bool stops = m_jumps.playing();
			const bool moved = m_jumps.stopped(transport.position, true);
			// A stop puts modulation, pitch bend and the pedals back to rest where nothing sets them (ControlReset):
			// the lanes that have them do. After a MIDI reset in this block they stay at rest, as the sequencer
			// doesn't chase then either.
			const auto goesOut = [&](const PlayedLane& lane)
			{
				if (lane.kind != Kind::Midi || !playsControl(lane))
					return moved;
				return !midiReset && (moved || (stops && !keepsControls));
			};
			if (changed || moved || stops || chaseSendLevels || anyShifted)
				for (const PlayedLane& lane : automation.lanes)
					if (const std::optional<Outputs> out = outputs(lane); out && delays.of(lane, out->key) == 0)
						stand(lane, *out, 0, transport.position, goesOut(lane), again(lane) || shifted(lane, out->key));
			hear(moved, false);
			return;
		}
		bool first = true;
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = transport.segments[s];
			const bool moved = m_jumps.plays(segment);
			for (const PlayedLane& lane : automation.lanes)
				if (const std::optional<Outputs> out = outputs(lane); out && delays.of(lane, out->key) == 0)
					run(lane, *out, segment, moved || (first && (again(lane) || shifted(lane, out->key))), first);
			first = false;
			// Playback that runs while it is soloed out or disabled passes events of its parts that aren't in the
			// snapshot: they are chased once it is heard again, as after a move.
			hear(moved || automation.quiet, true);
		}
	}

	namespace
	{
		// The decoder's fields in m_surround: its switch and gain settings, then the ones the focus matrix is built
		// from. They follow the panner's in g_surroundFields, which the Field Size closes although its id lies after
		// the decoder's.
		constexpr size_t g_decoderFields = g_pannerFieldCount;
		constexpr size_t g_focusFields = g_decoderFields +
			static_cast<size_t>(StripParameter::DecoderOffFocus - StripParameter::DecoderFlipLeftRight);

		size_t surroundField(StripParameter::Id id)
		{
			return surroundFieldIndex(static_cast<uint32_t>(id));
		}
	}

	ChannelFader::ChannelFader()
	{
		m_volume.set(1.0, 0);
		m_panLeft.set(-1.0, 0);
		m_panRight.set(1.0, 0);
		m_audible.set(1.0, 0);
		const SurroundPan defaults;
		for (size_t i = 0; i < m_surround.size(); ++i)
			m_surround[i].set(defaults.*g_surroundFields[i].member, 0);
		const double offGain = std::pow(10.0, std::clamp(defaults.decoderOffFocus, -60.0, 0.0) / 20.0);
		m_focusFrom = ambisonicsFocus(RoomPosition{0.0, 1.0, 0.0}, defaults.decoderSize, offGain);
		m_focusTo = m_focusFrom;
		for (size_t i = 0; i < m_rotationFrom.size(); ++i)
		{
			m_rotationFrom[i][i] = 1.0f;
			m_rotationTo[i][i] = 1.0f;
		}
		prepare(48000.0);
	}

	void ChannelFader::prepare(double sampleRate) noexcept
	{
		if (sampleRate == m_sampleRate)
			return;
		m_sampleRate = sampleRate;
		m_smoothing = static_cast<uint32_t>(std::llround(sampleRate * g_faderSmoothing));
		constexpr double pi = 3.14159265358979323846;
		constexpr double cutoff = 80.0;
		constexpr double q = 0.7071067811865476;
		const double w = 2.0 * pi * cutoff / std::max(sampleRate, 1.0);
		const double alpha = std::sin(w) / (2.0 * q);
		const double a0 = 1.0 + alpha;
		m_lfeB0 = static_cast<float>((1.0 - std::cos(w)) / 2.0 / a0);
		m_lfeB1 = static_cast<float>(m_lfeB0 * 2.0);
		m_lfeB2 = m_lfeB0;
		m_lfeA1 = static_cast<float>(-2.0 * std::cos(w) / a0);
		m_lfeA2 = static_cast<float>((1.0 - alpha) / a0);
		m_lfeZ1 = 0.0f;
		m_lfeZ2 = 0.0f;
	}

	void ChannelFader::process(const graph::ProcessContext& context, const Panning& panning, const MutedTap& muted,
		PreFaderTap* unpanned, PreFaderTap* panned, PreFaderTap* positions) noexcept
	{
		uint32_t position = 0;
		for (const graph::ProcessEvent& event : context.eventsIn)
		{
			const uint32_t offset = std::min(event.offset, context.frames);
			if (offset > position)
			{
				render(context, panning, muted, unpanned, panned, positions, position, offset);
				position = offset;
			}
			if (event.type != graph::ProcessEvent::Type::Parameter)
				continue;
			if (event.parameter == Mute)
			{
				m_audible.set(1.0 - std::clamp(event.parameterValue, 0.0, 1.0), event.ramp);
				continue;
			}
			if (event.parameter >= g_stripEvents)
			{
				const uint32_t id = event.parameter - g_stripEvents;
				if (id == StripParameter::ObjectZones)
				{
					m_objectZones = static_cast<uint8_t>(std::clamp<long>(std::lround(event.parameterValue), 0, 255));
					continue;
				}
				if (id == StripParameter::SpeakerSnap)
				{
					m_speakerSnap = event.parameterValue >= 0.5;
					continue;
				}
				if (id == StripParameter::ObjectSize)
				{
					m_objectSize = std::clamp(event.parameterValue, 0.0, 100.0);
					continue;
				}
				if (const size_t field = surroundFieldIndex(id); field < m_surround.size())
				{
					m_surround[field].set(event.parameterValue, event.ramp);
					if (field >= g_focusFields)
					{
						m_focusRamp = m_focusDirty ? std::max(m_focusRamp, event.ramp) : event.ramp;
						m_focusDirty = true;
					}
					if (id == StripParameter::DecoderHeadTracking || id == StripParameter::DecoderYaw ||
						id == StripParameter::DecoderPitch || id == StripParameter::DecoderRoll)
					{
						m_rotationRamp = m_rotationDirty ? std::max(m_rotationRamp, event.ramp) : event.ramp;
						m_rotationDirty = true;
					}
					continue;
				}
			}
			Ramp* const ramps[] = {&m_volume, &m_pan, &m_panLeft, &m_panRight};
			if (event.parameter < std::size(ramps))
				ramps[event.parameter]->set(
					event.parameter == Volume ? event.parameterValue : std::clamp(event.parameterValue, -1.0, 1.0),
					event.ramp);
		}
		if (position < context.frames)
			render(context, panning, muted, unpanned, panned, positions, position, context.frames);
	}

	void ChannelFader::render(const graph::ProcessContext& context, const Panning& panning, const MutedTap& muted,
		PreFaderTap* unpanned, PreFaderTap* panned, PreFaderTap* positions, uint32_t begin, uint32_t end) noexcept
	{
		const float step = context.frames == 0 ? 0.0f : (muted.to - muted.from) / static_cast<float>(context.frames);
		std::array<float*, g_maxMeterChannels> pannedAudio{};
		const int pannedChannels = panned != nullptr ? std::min(panned->channels(), g_maxMeterChannels) : 0;
		for (int c = 0; c < pannedChannels; ++c)
			pannedAudio[static_cast<size_t>(c)] = panned->channel(c);
		// While nothing glides, one set of gains serves every frame; otherwise each frame gets its own.
		const auto surroundGlides = [this]() noexcept
		{
			return m_pan.length != 0 ||
				std::any_of(m_surround.begin(), m_surround.end(), [](const Ramp& ramp) { return ramp.length != 0; });
		};
		const bool surround = panning.panner == Panner::Surround;
		const bool converter = panning.panner == Panner::Converter && panning.converter != nullptr &&
			panning.converterState != nullptr && panning.converterGains != nullptr;
		// Object Mode's gains glide over g_faderSmoothing while it is on (p. 854).
		const bool objectGlides = surround && panning.objectMode && !panning.bypass;
		if (!surround)
		{
			m_gainsPrimed = false;
			m_statesPrimed = false;
			m_gainRampLength = 0;
			m_gainRampDone = 0;
		}
		// The destination speakers' states change the gains too, and a change of them glides there as the pan does:
		// they come with the graph that a change builds, so the ones the gains were worked out for are kept
		// (reference manual p. 829).
		const SpeakerStates states = panning.bypass ? SpeakerStates{} : panning.speakers;
		const bool statesMoved = surround && !panning.bypass && m_statesPrimed && !(states == m_states);
		m_states = states;
		m_statesPrimed = true;
		const bool gainsGlide = objectGlides || statesMoved || m_gainRampLength != 0;
		const size_t decodeTo =
			std::min(static_cast<size_t>(std::max(channelCount(panning.output), 0)), g_maxFormatSpeakers);
		const size_t decodeFrom = std::min(static_cast<size_t>(std::max(context.channels, 0)), g_maxFormatSpeakers);
		const bool decoder = panning.panner == Panner::Decoder && panning.decodeGains != nullptr && decodeTo > 0 &&
			decodeFrom > 0 && panning.decodeGains->size() >= decodeTo * decodeFrom;
		const BinauralFilters* const binauralFilters = panning.binaural.get();
		BinauralState* const binauralState = panning.binauralState.get();
		// The head-locked signal (pp. 861, 865): the decoder adds it to its output after the decode and the turn, so
		// that the listener hears it where it is however the head turns. It is in the channel's output format.
		const graph::AudioBus* headLocked = nullptr;
		if (decoder && panning.decoderSideChain >= 0 && panning.decoderSideChain < context.sideChainCount)
			headLocked = context.sideChain + panning.decoderSideChain;
		const auto decoderGlides = [this]() noexcept
		{
			return std::any_of(m_surround.begin() + static_cast<std::ptrdiff_t>(g_decoderFields), m_surround.end(),
				[](const Ramp& ramp) { return ramp.length != 0; });
		};
		const auto matrixGlides = [this, decoder]() noexcept
		{
			return decoder &&
				(m_focusDone < m_focusLength || m_rotationLength != 0 || (m_focusDirty && m_focusRamp != 0) ||
					(m_rotationDirty && m_rotationRamp != 0));
		};
		const HeadOrientation tracking =
			decoder && panning.headTracking != nullptr ? panning.headTracking->orientation() : HeadOrientation{};
		if (decoder &&
			(tracking.yaw != m_trackingYaw || tracking.pitch != m_trackingPitch || tracking.roll != m_trackingRoll))
		{
			m_trackingYaw = tracking.yaw;
			m_trackingPitch = tracking.pitch;
			m_trackingRoll = tracking.roll;
			if (m_surround[surroundField(StripParameter::DecoderHeadTracking)].target > 0.0)
			{
				const auto smoothing = static_cast<uint32_t>(std::llround(m_sampleRate * g_faderSmoothing));
				if (!m_rotationDirty)
				{
					m_rotationRamp = smoothing;
					m_rotationDirty = true;
				}
				if (!m_focusDirty)
				{
					m_focusRamp = smoothing;
					m_focusDirty = true;
				}
			}
		}
		const bool gliding = m_volume.length != 0 || m_panLeft.length != 0 || m_panRight.length != 0 ||
			m_audible.length != 0 || surroundGlides() || gainsGlide || matrixGlides();
		const auto effectiveHead = [this, &tracking]() noexcept
		{
			const double amount =
				std::clamp(m_surround[surroundField(StripParameter::DecoderHeadTracking)].target, 0.0, 1.0);
			return HeadOrientation{m_surround[surroundField(StripParameter::DecoderYaw)].target +
					((tracking.yaw - m_surround[surroundField(StripParameter::DecoderYaw)].target) * amount),
				m_surround[surroundField(StripParameter::DecoderPitch)].target +
					((tracking.pitch - m_surround[surroundField(StripParameter::DecoderPitch)].target) * amount),
				m_surround[surroundField(StripParameter::DecoderRoll)].target +
					((tracking.roll - m_surround[surroundField(StripParameter::DecoderRoll)].target) * amount)};
		};
		SurroundGains gains{};
		bool moved = true; // the source, since gains was worked out, which takes much longer than the other gains
		// The decoder's LFE speaker and how many speakers it has besides LFE.
		const std::vector<Speaker>& layout = speakers(panning.output);
		size_t lfeSpeaker = g_maxFormatSpeakers;
		size_t nonLfeSpeakers = 0;
		if (decoder)
		{
			for (size_t s = 0; s < layout.size(); ++s)
			{
				if (layout[s] == Speaker::Lfe)
					lfeSpeaker = s;
				else
					++nonLfeSpeakers;
			}
		}
		// Each real spherical harmonic of ACN 0 to 24 has an axis-reflection parity: 1 odd in x, 2 in y, 4 in z.
		static constexpr std::array<uint8_t, g_maxFormatSpeakers> parity = {
			0, 2, 4, 1, 3, 6, 0, 5, 0, 2, 7, 2, 4, 1, 4, 1, 3, 6, 3, 6, 0, 5, 0, 5, 0};
		// The decoder's gains and matrices, worked out again only while one of its settings moves.
		bool decoderMoved = true;
		std::array<float, g_maxFormatSpeakers> signs{};
		RotationGains focusMatrix{};
		RotationGains rotationMatrix{};
		bool focusActive = false;
		bool rotationActive = false;
		float outputGain = 1.0f;
		float lfeGain = 0.0f;
		std::array<float, g_maxFormatSpeakers> focusInput{};
		std::array<float, g_maxFormatSpeakers> rotated{};
		for (uint32_t i = begin; i < end;)
		{
			const uint32_t until = gliding ? i + 1 : end;
			// The ramps' next() gives this frame's value and moves on to the next frame's.
			const bool moves = surround && gliding && !panning.bypass && surroundGlides();
			const bool decoderMoves = decoder && gliding && (decoderGlides() || matrixGlides());
			const double volume = gliding ? m_volume.next() : m_volume.value;
			const double audible = gliding ? m_audible.next() : m_audible.value;
			const double pan = gliding ? m_pan.next() : m_pan.value;
			const double panLeft = gliding ? m_panLeft.next() : m_panLeft.value;
			const double panRight = gliding ? m_panRight.next() : m_panRight.value;
			SurroundPan settings;
			for (size_t field = 0; field < m_surround.size(); ++field)
				settings.*g_surroundFields[field].member = gliding ? m_surround[field].next() : m_surround[field].value;
			settings.objectZones = m_objectZones;
			settings.speakerSnap = m_speakerSnap;
			settings.objectSize = m_objectSize;
			if (surround && moved)
			{
				surroundGains(panning.output, context.channels, panning.bypass ? 0.0 : pan,
					panning.bypass ? SurroundPan{} : settings, gains, states);
				if (gainsGlide)
				{
					if (!m_gainsPrimed)
					{
						m_gains = gains;
						m_gainTarget = gains;
						m_gainRampLength = 0;
						m_gainRampDone = 0;
						m_gainsPrimed = true;
					}
					else if (gains != m_gainTarget)
					{
						if (m_smoothing == 0)
						{
							m_gains = gains;
							m_gainTarget = gains;
							m_gainRampLength = 0;
							m_gainRampDone = 0;
						}
						else
						{
							m_gainStart = m_gains;
							m_gainTarget = gains;
							m_gainRampLength = m_smoothing;
							m_gainRampDone = 0;
						}
					}
				}
				else
				{
					m_gains = gains;
					m_gainTarget = gains;
					m_gainRampLength = 0;
					m_gainRampDone = 0;
					m_gainsPrimed = true;
				}
			}
			moved = moves;
			if (decoder && decoderMoved)
			{
				const size_t from = decodeFrom;
				if (m_focusDirty)
				{
					m_focusDirty = false;
					const double followHead = m_surround[surroundField(StripParameter::DecoderFollowHead)].target;
					const double azimuth = m_surround[surroundField(StripParameter::DecoderAzimuth)].target;
					const double elevation = m_surround[surroundField(StripParameter::DecoderElevation)].target;
					const double size = m_surround[surroundField(StripParameter::DecoderSize)].target;
					const double offFocus = m_surround[surroundField(StripParameter::DecoderOffFocus)].target;
					const HeadOrientation head = effectiveHead();
					const bool followsHead = followHead >= 0.5;
					if (followHead != m_focusFollowHead || azimuth != m_focusAzimuth || elevation != m_focusElevation ||
						size != m_focusSize || offFocus != m_focusOffFocus ||
						(followsHead &&
							(head.yaw != m_focusHeadYaw || head.pitch != m_focusHeadPitch ||
								head.roll != m_focusHeadRoll)))
					{
						m_focusFollowHead = followHead;
						m_focusAzimuth = azimuth;
						m_focusElevation = elevation;
						m_focusSize = size;
						m_focusOffFocus = offFocus;
						m_focusHeadYaw = head.yaw;
						m_focusHeadPitch = head.pitch;
						m_focusHeadRoll = head.roll;
						RoomPosition axis{0.0, 1.0, 0.0};
						if (followsHead)
						{
							axis = ambisonicsHeadDirection(head.yaw, head.pitch, head.roll);
						}
						else
						{
							constexpr double pi = 3.14159265358979323846;
							const double az = azimuth * pi / 180.0;
							const double el = elevation * pi / 180.0;
							axis = {std::sin(az) * std::cos(el), std::cos(az) * std::cos(el), std::sin(el)};
						}
						const double offGain = std::pow(10.0, std::clamp(offFocus, -60.0, 0.0) / 20.0);
						const RotationGains target = ambisonicsFocus(axis, size, offGain);
						if (m_focusLength > 0 && m_focusDone < m_focusLength)
						{
							const float done = static_cast<float>(m_focusDone) / static_cast<float>(m_focusLength);
							for (size_t to = 0; to < m_focusFrom.size(); ++to)
								for (size_t field = 0; field < m_focusFrom[to].size(); ++field)
									m_focusFrom[to][field] += (m_focusTo[to][field] - m_focusFrom[to][field]) * done;
						}
						else
						{
							m_focusFrom = m_focusTo;
						}
						m_focusTo = target;
						m_focusLength = m_focusRamp;
						m_focusDone = 0;
						if (m_focusLength == 0)
							m_focusFrom = m_focusTo;
					}
					m_focusRamp = 0;
				}
				if (m_focusLength > 0)
					m_focusDone = std::min(m_focusDone + 1, m_focusLength);
				if (m_rotationDirty)
				{
					m_rotationDirty = false;
					const HeadOrientation head = effectiveHead();
					const RotationGains target = ambisonicsRotation(head.yaw, head.pitch, head.roll);
					if (m_rotationLength > 0 && m_rotationDone < m_rotationLength)
					{
						const float done = static_cast<float>(m_rotationDone) / static_cast<float>(m_rotationLength);
						for (size_t to = 0; to < m_rotationFrom.size(); ++to)
							for (size_t field = 0; field < m_rotationFrom[to].size(); ++field)
								m_rotationFrom[to][field] +=
									(m_rotationTo[to][field] - m_rotationFrom[to][field]) * done;
					}
					else
					{
						m_rotationFrom = m_rotationTo;
					}
					m_rotationTo = target;
					m_rotationLength = m_rotationRamp;
					m_rotationDone = 0;
					m_rotationUsed =
						std::abs(head.yaw) > 1e-9 || std::abs(head.pitch) > 1e-9 || std::abs(head.roll) > 1e-9;
					if (m_rotationLength == 0)
						m_rotationFrom = m_rotationTo;
					m_rotationRamp = 0;
				}
				const float leftRight =
					static_cast<float>(1.0 - (2.0 * std::clamp(settings.decoderFlipLeftRight, 0.0, 1.0)));
				const float frontBack =
					static_cast<float>(1.0 - (2.0 * std::clamp(settings.decoderFlipFrontBack, 0.0, 1.0)));
				const float topBottom =
					static_cast<float>(1.0 - (2.0 * std::clamp(settings.decoderFlipTopBottom, 0.0, 1.0)));
				for (size_t s = 0; s < from; ++s)
				{
					float sign = 1.0f;
					if ((parity[s] & 2U) != 0)
						sign *= leftRight;
					if ((parity[s] & 1U) != 0)
						sign *= frontBack;
					if ((parity[s] & 4U) != 0)
						sign *= topBottom;
					signs[s] = sign;
				}
				const float focusAmount = static_cast<float>(std::clamp(settings.decoderFrontFocus, 0.0, 1.0));
				focusActive = focusAmount > 0.0f;
				if (focusActive)
				{
					const float done =
						m_focusLength > 0 ? static_cast<float>(m_focusDone) / static_cast<float>(m_focusLength) : 1.0f;
					for (size_t to = 0; to < focusMatrix.size(); ++to)
						for (size_t field = 0; field < focusMatrix[to].size(); ++field)
						{
							const float weighted =
								m_focusFrom[to][field] + ((m_focusTo[to][field] - m_focusFrom[to][field]) * done);
							focusMatrix[to][field] =
								(to == field ? 1.0f - focusAmount : 0.0f) + (weighted * focusAmount);
						}
				}
				outputGain = static_cast<float>(std::pow(10.0, std::clamp(settings.decoderOutput, -24.0, 24.0) / 20.0));
				lfeGain = nonLfeSpeakers > 0 ? static_cast<float>(std::clamp(settings.decoderLfe, 0.0, 100.0) / 100.0 /
												   static_cast<double>(nonLfeSpeakers))
											 : 0.0f;
			}
			decoderMoved = decoderMoves;
			if (decoder && m_rotationLength > 0)
			{
				m_rotationDone = std::min(m_rotationDone + 1, m_rotationLength);
				if (m_rotationDone == m_rotationLength)
					m_rotationLength = 0;
			}
			rotationActive = decoder && (m_rotationUsed || m_rotationLength > 0);
			if (rotationActive && m_rotationLength > 0)
			{
				const float done = static_cast<float>(m_rotationDone) / static_cast<float>(m_rotationLength);
				for (size_t to = 0; to < rotationMatrix.size(); ++to)
					for (size_t field = 0; field < rotationMatrix[to].size(); ++field)
						rotationMatrix[to][field] =
							m_rotationFrom[to][field] + ((m_rotationTo[to][field] - m_rotationFrom[to][field]) * done);
			}
			const auto apply = [&](const graph::ProcessContext& to, double gain) noexcept
			{
				if (surround)
					applySurround(to, panning.output, i, until, gain, m_gains);
				else
					applyGains(to, panning, i, until, gain, pan, panLeft, panRight);
			};
			if (positions != nullptr)
			{
				const std::array<double, 3> values{pan, panLeft, panRight};
				for (size_t c = 0; c < values.size(); ++c)
					std::fill_n(positions->channel(static_cast<int>(c)) + i, until - i, static_cast<float>(values[c]));
				// A channel without the surround panner has no lanes for its settings: its linked sends get the
				// defaults.
				const SurroundPan shown = surround ? settings : SurroundPan{};
				for (size_t field = 0; field < g_pannerFieldCount; ++field)
					std::fill_n(positions->channel(static_cast<int>(3 + field)) + i, until - i,
						static_cast<float>(shown.*g_surroundFields[field].member));
			}
			if (converter)
			{
				applyConverter(context, panning, i, until, volume * audible, pannedAudio.data(), pannedChannels);
			}
			else if (decoder)
			{
				const size_t from = decodeFrom;
				const size_t to = decodeTo;
				const std::vector<float>& base = *panning.decodeGains;
				const auto faderGain = static_cast<float>(volume * audible);
				std::array<float, g_maxFormatSpeakers> input{};
				std::array<float, g_maxFormatSpeakers> speakersDecoded{};
				std::array<float, g_maxFormatSpeakers> binauralDecoded{};
				// Another set of head-related transfer functions in this graph than the one the graph before it
				// played crossfades in over g_faderSmoothing, so that a new file or mode doesn't click (#190). The
				// delay lines serve both while their components and taps are the same.
				if (panning.binauralPrevious != nullptr)
				{
					const BinauralFilters* const previous = panning.binauralPrevious.get();
					if (previous != m_binauralPrevious && previous != binauralFilters &&
						previous->components == binauralFilters->components && previous->taps == binauralFilters->taps)
					{
						m_binauralPrevious = previous;
						m_binauralFadeLength = m_smoothing > 0 ? m_smoothing : 256;
						m_binauralFade = m_binauralFadeLength;
					}
				}
				const bool canBinaural = binauralFilters != nullptr && binauralState != nullptr && to == 2 &&
					from == binauralFilters->components && binauralState->components == binauralFilters->components &&
					binauralState->taps == binauralFilters->taps &&
					binauralState->delay.size() == binauralFilters->components * binauralFilters->taps * 2;
				for (uint32_t frame = i; frame < until; ++frame)
				{
					for (size_t s = 0; s < from; ++s)
						input[s] = context.audio[s][frame] * signs[s];
					const float* field = input.data();
					if (focusActive)
					{
						for (size_t k = 0; k < from; ++k)
						{
							float sum = 0.0f;
							for (size_t s = 0; s < from; ++s)
								sum += focusMatrix[k][s] * input[s];
							focusInput[k] = sum;
						}
						field = focusInput.data();
					}
					if (rotationActive)
					{
						const RotationGains& matrix = m_rotationLength > 0 ? rotationMatrix : m_rotationTo;
						for (size_t k = 0; k < from; ++k)
						{
							float sum = 0.0f;
							for (size_t s = 0; s < from; ++s)
								sum += matrix[k][s] * field[s];
							rotated[k] = sum;
						}
						field = rotated.data();
					}
					const float headphoneMix =
						canBinaural ? static_cast<float>(std::clamp(settings.decoderHeadphones, 0.0, 1.0)) : 0.0f;
					if (m_binauralFade > 0)
						--m_binauralFade;
					if (canBinaural)
					{
						// The lines take every frame, also in Speakers mode, so that they hold the sound that played
						// before the switch when the Headphones glide fades the speakers' decode into this one.
						binauralPush(*binauralFilters, *binauralState, field);
						if (headphoneMix > 0.0f)
						{
							binauralConvolve(*binauralFilters, *binauralState, binauralDecoded[0], binauralDecoded[1]);
							if (m_binauralFade > 0 && m_binauralPrevious != nullptr &&
								m_binauralPrevious != binauralFilters)
							{
								float oldLeft = 0.0f;
								float oldRight = 0.0f;
								binauralConvolve(*m_binauralPrevious, *binauralState, oldLeft, oldRight);
								const auto past = static_cast<float>(m_binauralFade) /
									static_cast<float>(std::max(m_binauralFadeLength, 1u));
								binauralDecoded[0] = (binauralDecoded[0] * (1.0f - past)) + (oldLeft * past);
								binauralDecoded[1] = (binauralDecoded[1] * (1.0f - past)) + (oldRight * past);
							}
						}
					}
					if (headphoneMix < 1.0f)
					{
						for (size_t t = 0; t < to; ++t)
						{
							if (t == lfeSpeaker)
								continue;
							float sum = 0.0f;
							const float* row = base.data() + (t * from);
							for (size_t s = 0; s < from; ++s)
								sum += row[s] * field[s];
							speakersDecoded[t] = sum;
						}
						if (lfeSpeaker < to)
						{
							float sum = 0.0f;
							for (size_t t = 0; t < to; ++t)
								if (t != lfeSpeaker)
									sum += speakersDecoded[t];
							const float filtered = (m_lfeB0 * sum) + m_lfeZ1;
							m_lfeZ1 = (m_lfeB1 * sum) + m_lfeZ2 - (m_lfeA1 * filtered);
							m_lfeZ2 = (m_lfeB2 * sum) - (m_lfeA2 * filtered);
							speakersDecoded[lfeSpeaker] = filtered * lfeGain;
						}
					}
					for (size_t t = 0; t < to; ++t)
					{
						float value = 0.0f;
						if (headphoneMix >= 1.0f)
							value = binauralDecoded[t];
						else if (headphoneMix <= 0.0f)
							value = speakersDecoded[t];
						else
							value = speakersDecoded[t] + ((binauralDecoded[t] - speakersDecoded[t]) * headphoneMix);
						// The head-locked signal joins here, unturned and at the Head-Lock gain, on the channels that
						// the decoder's output has.
						float scaled = value * outputGain;
						if (headLocked != nullptr && t < static_cast<size_t>(headLocked->channels))
							scaled += static_cast<float>(std::clamp(settings.decoderHeadLock, 0.0, 100.0) / 100.0) *
								headLocked->audio[t][frame];
						if (pannedChannels > 0 && t < static_cast<size_t>(pannedChannels))
							pannedAudio[t][frame] = scaled;
						context.audio[t][frame] = scaled * faderGain;
					}
				}
				for (int c = static_cast<int>(to); c < context.channels; ++c)
					std::fill(context.audio[c] + i, context.audio[c] + until, 0.0f);
			}
			else
			{
				if (pannedChannels > 0)
				{
					for (int c = 0; c < std::min(context.channels, pannedChannels); ++c)
						std::memcpy(
							pannedAudio[static_cast<size_t>(c)] + i, context.audio[c] + i, (until - i) * sizeof(float));
					apply({pannedAudio.data(), std::min(context.channels, pannedChannels), context.frames,
							  context.eventsIn, context.eventsOut, context.transport},
						1.0);
				}
				apply(context, volume * audible);
			}
			if (muted.tap != nullptr && audible != 1.0)
				for (uint32_t frame = i; frame < until; ++frame)
				{
					const float follows = muted.from + (step * static_cast<float>(frame + 1));
					const float gain = follows == 1.0f ? static_cast<float>(audible)
													   : 1.0f - (follows * static_cast<float>(1.0 - audible));
					for (int c = 0; c < std::min(context.channels, muted.tap->channels()); ++c)
						muted.tap->channel(c)[frame] *= gain;
				}
			if (unpanned != nullptr && volume * audible != 1.0)
				for (int c = 0; c < std::min(context.channels, unpanned->channels()); ++c)
					for (uint32_t frame = i; frame < until; ++frame)
						unpanned->channel(c)[frame] *= static_cast<float>(volume * audible);
			if (gainsGlide && m_gainRampLength > 0)
			{
				++m_gainRampDone;
				if (m_gainRampDone >= m_gainRampLength)
				{
					m_gains = m_gainTarget;
					m_gainRampLength = 0;
					m_gainRampDone = 0;
				}
				else
				{
					const float t = static_cast<float>(m_gainRampDone) / static_cast<float>(m_gainRampLength);
					for (size_t source = 0; source < m_gains.size(); ++source)
						for (size_t c = 0; c < m_gains[source].size(); ++c)
							m_gains[source][c] =
								m_gainStart[source][c] + ((m_gainTarget[source][c] - m_gainStart[source][c]) * t);
				}
			}
			i = until;
		}
		// The converter's filters' states are kept from sliding into denormals once a block, not once a frame.
		if (converter)
			panning.converterState->flush();
	}

	AutoMonitoring autoMonitoringFromName(const std::string& name)
	{
		if (name == "manual")
			return AutoMonitoring::Manual;
		if (name == "whileRecordEnabled")
			return AutoMonitoring::WhileRecordEnabled;
		if (name == "whileRecording")
			return AutoMonitoring::WhileRecording;
		return AutoMonitoring::TapeMachine;
	}

	bool Monitoring::active(bool playing, bool recording) const noexcept
	{
		if (monitor)
			return true;
		if (!recordEnable)
			return false;
		switch (mode)
		{
		case AutoMonitoring::Manual:
			return false;
		case AutoMonitoring::WhileRecordEnabled:
			return true;
		case AutoMonitoring::WhileRecording:
			return recording;
		case AutoMonitoring::TapeMachine:
			return !playing || recording;
		}
		return false;
	}

	void prepareConverterGains(std::shared_ptr<ConverterGains>& gains, const std::vector<float>& matrix)
	{
		const size_t cells = std::min(matrix.size(), g_maxFormatSpeakers * g_maxFormatSpeakers);
		// What it played stays, so that the change of the settings glides; its number of gains is fixed when it is
		// made, so this reads nothing else of one that the graph playing may write.
		if (gains && gains->played.size() == cells && gains->to.size() == cells)
			return;
		// Another number of gains: a new one, which starts at this graph's, so that the one the graph that still
		// plays writes into keeps its own.
		gains = std::make_shared<ConverterGains>();
		gains->played.assign(matrix.begin(), matrix.begin() + static_cast<std::ptrdiff_t>(cells));
		gains->to.assign(gains->played.begin(), gains->played.end());
		gains->length = 0;
		gains->done = 0;
	}

	void ChannelStrip::glide(const graph::ProcessContext& context, int channels, float& gain, float target) noexcept
	{
		const float from = gain < 0.0f ? target : gain;
		gain = target;
		const float step = (target - from) / static_cast<float>(context.frames);
		if (from != 1.0f || target != 1.0f)
			for (int c = 0; c < channels; ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
					context.audio[c][i] *= from + (step * static_cast<float>(i + 1));
	}

	ChannelStrip::ChannelStrip(std::shared_ptr<ChannelState> state, std::shared_ptr<graph::Processor> source,
		Panning panning, std::optional<Monitoring> monitoring, bool silent, StripPart part, bool lookAhead,
		std::vector<const graph::Processor*> slots, std::vector<ObjectId> slotIds)
		: m_state(std::move(state)), m_source(std::move(source)), m_panning(std::move(panning)),
		  m_monitoring(monitoring), m_silent(silent), m_part(part), m_lookAhead(lookAhead), m_plugins(std::move(slots)),
		  m_slots(std::move(slotIds)), m_sourceEvents(graph::g_maxEventsPerBlock),
		  m_faderEvents(graph::g_maxEventsPerBlock), m_faderOut(graph::g_maxEventsPerBlock)
	{
		m_plugins.insert(m_plugins.begin(), m_source.get());
		m_processors.assign(m_plugins.begin(), m_plugins.end());
	}

	namespace
	{
		// Writes the block's send controls and direct routing switches, as the events change them, into tap. Without
		// one the switches' values are still kept, so that the gates of a first switch lane start at what plays.
		void playControls(
			ChannelState& state, const graph::EventBuffer& events, PreFaderTap* tap, uint32_t frames) noexcept
		{
			uint32_t frame = 0;
			const auto fill = [&](uint32_t until) noexcept
			{
				until = std::min(until, frames);
				if (tap == nullptr || until <= frame)
					return;
				for (size_t number = 0; number < static_cast<size_t>(tap->channels()); ++number)
				{
					ParameterRamp& ramp = state.sendLevels[number];
					float* values = tap->channel(static_cast<int>(number));
					uint32_t at = frame;
					while (at < until && ramp.length != 0)
						values[at++] = static_cast<float>(ramp.next());
					std::fill(values + at, values + until, static_cast<float>(ramp.value));
				}
				frame = until;
			};
			for (const graph::ProcessEvent& event : events)
				if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter >= g_sendEvents &&
					event.parameter < g_sendEvents + g_sendControls && event.offset < frames)
				{
					fill(event.offset);
					const size_t control = event.parameter - g_sendEvents;
					if (tap != nullptr)
						state.sendLevels[control].set(event.parameterValue, event.ramp);
					else if (control >= g_directRouteControls)
						state.sendLevels[control].set(event.parameterValue, 0);
				}
			fill(frames);
		}
	}

	BusStrip::BusStrip(std::shared_ptr<ChannelState> state, bool lookAhead, MeterPosition meterPosition, StripPart part,
		std::vector<const void*> plugins, std::vector<ObjectId> slots)
		: m_state(std::move(state)), m_lookAhead(lookAhead), m_meterPosition(meterPosition), m_part(part),
		  m_sourceEvents(graph::g_maxEventsPerBlock), m_processors(std::move(plugins)), m_slots(std::move(slots))
	{
		m_processors.insert(m_processors.begin(), nullptr);
	}

	void BusStrip::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_state->sections.prepare(sampleRate, maxFrames);
		m_sampleRate = sampleRate;
		m_smoothing = static_cast<uint32_t>(std::llround(sampleRate * g_faderSmoothing));
		if (m_switches)
			m_switches->prepare(maxFrames);
	}

	void BusStrip::process(const graph::ProcessContext& context) noexcept
	{
		graph::EventBuffer& events = m_state->faderEvents; // the sections', from the source part to the fader part
		if (m_part != StripPart::Fader)
		{
			// The sections' and the slots' settings, as they change and as their lanes play, with no source.
			events.clear();
			m_sourceEvents.clear();
			m_state->pluginEvents.clear();
			m_delays.frames = context.frames;
			m_state->automation.play(context.transport, m_processors, m_slots, m_sourceEvents, events,
				m_state->pluginEvents, m_smoothing, nullptr, 0, m_switches && m_chaseSwitches, m_delays);
			if (context.frames != 0)
				m_chaseSwitches = false;
			playControls(*m_state, events, m_switches.get(), context.frames);
			m_state->sections.processPre(events, context.audio, context.channels, context.frames);
			if (m_meterPosition == MeterPosition::Input)
				m_state->meter.process(context.audio, context.channels, context.frames, m_sampleRate, context.meters);
		}
		if (m_part == StripPart::Source)
			return;
		ParameterRamp& fader = m_state->busVolume;
		m_state->sections.processPost(
			events, m_lookAhead, context.audio, context.channels, context.frames, context.meters);
		uint32_t position = 0;
		const auto apply = [&](uint32_t until) noexcept
		{
			until = std::min(until, context.frames);
			for (uint32_t frame = position; frame < until; ++frame)
			{
				const auto gain = static_cast<float>(fader.next());
				for (int c = 0; c < context.channels; ++c)
					context.audio[c][frame] *= gain;
			}
			position = until;
		};
		for (const graph::ProcessEvent& event : events)
			if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter == ChannelFader::Volume)
			{
				const uint32_t offset = std::min(event.offset, context.frames);
				if (offset > position)
					apply(offset);
				// A bus's fader change while stopped jumps to its value: only playback glides it, unlike a channel's
				// fader, which glides there too.
				fader.set(event.parameterValue, context.transport.playing ? event.ramp : 0);
			}
		apply(context.frames);
		if (m_metered && m_meterPosition != MeterPosition::Input)
			m_state->meter.process(context.audio, context.channels, context.frames, m_sampleRate, context.meters);
	}

	void ChannelStrip::prepare(double sampleRate, uint32_t maxFrames)
	{
		if (m_source)
			m_source->prepareFor(sampleRate, maxFrames);
		m_state->sections.prepare(sampleRate, maxFrames);
		if (m_state->fader)
			m_state->fader->prepare(sampleRate);
		m_smoothing = static_cast<uint32_t>(std::llround(sampleRate * g_faderSmoothing));
		m_sampleRate = sampleRate;
		if (m_tap)
			m_tap->prepare(maxFrames);
		if (m_unpanned)
			m_unpanned->prepare(maxFrames);
		if (m_positions)
			m_positions->prepare(maxFrames);
		if (m_sentAgain.capacity() > 0) // a MIDI track's (playsMidiTrack)
			m_midiLevel.assign(maxFrames, 0.0f);
		if (m_render)
			m_render->prepare(maxFrames);
		if (m_sendLevels)
			m_sendLevels->prepare(maxFrames);
	}

	void PreFaderTap::prepare(uint32_t maxFrames)
	{
		m_maxFrames = maxFrames;
		m_samples.assign(static_cast<size_t>(m_channels) * maxFrames, 0.0f);
	}

	SendStrip::SendStrip(std::shared_ptr<ChannelState> state, int number, int slot, float gain,
		std::shared_ptr<PreFaderTap> tap, bool fromSilence, std::shared_ptr<PreFaderTap> levels, bool on)
		: m_state(std::move(state)), m_number(static_cast<size_t>(number)), m_slot(static_cast<size_t>(slot)),
		  m_gain(gain), m_tap(std::move(tap)), m_fromSilence(fromSilence), m_levels(std::move(levels)), m_on(on)
	{
	}

	void SendStrip::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_smoothing = static_cast<uint32_t>(std::llround(sampleRate * g_faderSmoothing));
	}

	void SendStrip::process(const graph::ProcessContext& context) noexcept
	{
		const bool automatedOn = m_controls && m_state->automation.readsSend(g_maxSends + m_number);
		const bool automated = m_controls && !m_fading &&
			(automatedOn || m_state->automation.readsSend(m_number) ||
				m_state->automation.readsSend((2 * g_maxSends) + m_number));
		const bool automatedPre = m_controls && m_state->automation.readsSend((2 * g_maxSends) + m_number);
		auto& sendState = m_state->sends[m_number][m_slot];
		const float quietTo = m_audible ? 1.0f : 0.0f;
		float quietFrom = sendState.quiet ? 0.0f : 1.0f;
		if (sendState.gain.load(std::memory_order_relaxed) < 0.0f)
			quietFrom = quietTo;
		const auto quietGain = [&](uint32_t frame) noexcept
		{
			return quietFrom +
				((quietTo - quietFrom) * static_cast<float>(frame + 1) / static_cast<float>(context.frames));
		};
		if (m_tap)
			for (int c = 0; c < std::min(context.channels, m_tap->channels()); ++c)
			{
				if ((!automatedPre && !(automated && m_tap == m_pre)) || m_fading)
				{
					const PreFaderTap* tap = m_tap.get();
					if (m_controls && m_fading)
						tap = sendState.preTap ? m_pre.get() : m_post.get();
					std::memcpy(context.audio[c], tap->channel(c), context.frames * sizeof(float));
					continue;
				}
				for (uint32_t frame = 0; frame < context.frames; ++frame)
				{
					const float blend =
						automatedPre ? m_controls->channel(static_cast<int>((2 * g_maxSends) + m_number))[frame] : 1.0f;
					// The post tap already carries the channel's solo/disable fade; only the pre tap needs it here.
					context.audio[c][frame] = (m_pre->channel(c)[frame] * blend * quietGain(frame)) +
						(m_post->channel(c)[frame] * (1.0f - blend));
				}
			}
		if (context.frames == 0)
			return;
		sendState.quiet = !m_audible;
		if (m_controls && !m_fading)
			sendState.preTap = automatedPre
				? m_controls->channel(static_cast<int>((2 * g_maxSends) + m_number))[context.frames - 1] >= 0.5f
				: m_settings.preFader;
		std::atomic<float>& stored = m_state->sends[m_number][m_slot].gain;
		auto& ramps = m_state->sendPanners[m_number][m_slot].ramps;
		const bool fresh = stored.load(std::memory_order_relaxed) < 0.0f;
		if (!m_positions)
			setPannerRamps(ramps, m_settings.pan, m_settings.panLeft, m_settings.panRight, m_settings.surround,
				m_smoothing, fresh);
		const graph::ProcessContext raw{context.audio, m_tap ? m_tap->channels() : context.channels, context.frames,
			context.eventsIn, context.eventsOut, context.transport};
		const int outputChannels =
			m_panning.panner == Panner::Surround ? channelCount(m_panning.output) : context.channels;
		const auto positionsMatch = [&](uint32_t at) noexcept
		{
			for (size_t c = 0; c < ramps.pan.size(); ++c)
				if (m_positions->channel(static_cast<int>(c))[at] != static_cast<float>(ramps.pan[c].value))
					return false;
			if (m_panning.panner == Panner::Surround)
				for (size_t field = 0; field < g_pannerFieldCount; ++field)
					if (m_positions->channel(static_cast<int>(3 + field))[at] !=
						static_cast<float>(ramps.surround[field].value))
						return false;
			return true;
		};
		for (uint32_t frame = 0; frame < context.frames;)
		{
			uint32_t until = frame + 1;
			if (m_positions)
			{
				for (size_t c = 0; c < ramps.pan.size(); ++c)
					ramps.pan[c].set(m_positions->channel(static_cast<int>(c))[frame], 0);
				for (size_t field = 0; field < g_pannerFieldCount; ++field)
					ramps.surround[field].set(m_positions->channel(static_cast<int>(3 + field))[frame], 0);
				// Constant linked positions need the panning gains only once per run, not once per sample.
				while (until < context.frames && ramps.gainRampLength == 0 && positionsMatch(until))
					++until;
			}
			else if (!pannerRampsGliding(ramps))
			{
				until = context.frames;
			}
			applySendPanner(raw, m_panning, ramps, frame, until, m_smoothing);
			frame = until;
		}
		const bool fadeIn = m_fromSilence ||
			(!automatedOn && !m_state->sends[m_number][m_slot].on && stored.load(std::memory_order_relaxed) >= 0.0f);
		m_state->sends[m_number][m_slot].on = m_on;
		if ((automated || m_levels) && (!m_controls || automatedOn || m_on))
		{
			const PreFaderTap& values = automated ? *m_controls : *m_levels;
			const float* enabled = automatedOn ? m_controls->channel(static_cast<int>(g_maxSends + m_number)) : nullptr;
			const float* levels = values.channel(static_cast<int>(m_number));
			for (int c = 0; c < outputChannels; ++c)
				for (uint32_t frame = 0; frame < context.frames; ++frame)
					context.audio[c][frame] *= levels[frame] * (enabled != nullptr ? enabled[frame] : 1.0f) *
						(fadeIn ? static_cast<float>(frame + 1) / static_cast<float>(context.frames) : 1.0f);
			stored.store(
				levels[context.frames - 1] * quietTo * (enabled != nullptr ? enabled[context.frames - 1] : 1.0f),
				std::memory_order_relaxed);
			m_fromSilence = false;
			return;
		}
		float gain = m_fromSilence ? 0.0f : stored.load(std::memory_order_relaxed);
		m_fromSilence = false;
		ChannelStrip::glide(context, outputChannels, gain, m_gain);
		stored.store(gain, std::memory_order_relaxed);
	}

	CueSendStrip::CueSendStrip(std::shared_ptr<ChannelState> state, size_t slot, float gain,
		std::shared_ptr<PreFaderTap> tap, Panner panner, PanLaw law, double pan, SurroundPan surround,
		ChannelFormat output, SpeakerStates speakers, std::shared_ptr<const ConverterMatrix> converter)
		: m_state(std::move(state)), m_slot(slot), m_gain(gain), m_tap(std::move(tap)),
		  m_panning{panner, StereoPanner::Balance, false, law, output, {}, {}, {}, {}, {}, speakers, false, -1,
			  nullptr, nullptr, nullptr},
		  m_pan(pan), m_surround(surround), m_converter(std::move(converter)),
		  m_converterState(m_converter != nullptr ? m_state->cueSends[m_slot].converter : nullptr)
	{
		m_panning.converter = m_converter;
		m_panning.converterState = m_converterState;
		m_panning.converterGains = m_state->cueSends[m_slot].converterGains;
	}

	void CueSendStrip::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_smoothing = static_cast<uint32_t>(std::llround(sampleRate * g_faderSmoothing));
	}

	void CueSendStrip::process(const graph::ProcessContext& context) noexcept
	{
		if (m_tap)
			for (int c = 0; c < std::min(context.channels, m_tap->channels()); ++c)
				std::memcpy(context.audio[c], m_tap->channel(c), context.frames * sizeof(float));
		if (context.frames == 0)
			return;
		std::atomic<float>& stored = m_state->cueSends[m_slot].gain;
		float gain = stored.load(std::memory_order_relaxed);
		auto& ramps = m_state->cueSends[m_slot].panners;
		const bool fresh = gain < 0.0f;
		setPannerRamps(ramps, m_pan, -1.0, 1.0, m_surround, m_smoothing, fresh);
		const int outputChannels =
			m_panning.panner == Panner::Surround ? channelCount(m_panning.output) : context.channels;
		ChannelStrip::glide(context, outputChannels, gain, m_gain);
		stored.store(gain, std::memory_order_relaxed);
		if (m_converter != nullptr && m_converterState != nullptr && m_panning.converterGains != nullptr)
		{
			// The format converter takes the panner's place (#188, p. 831): the gain went on above, so the downmix
			// comes out of the node's first channels as the cue mix's format.
			applyConverter(context, m_panning, 0, context.frames, 1.0, nullptr, 0);
			m_converterState->flush();
			return;
		}
		if (m_panning.panner == Panner::None)
			return;
		for (uint32_t frame = 0; frame < context.frames;)
		{
			const uint32_t until = pannerRampsGliding(ramps) ? frame + 1 : context.frames;
			applySendPanner(context, m_panning, ramps, frame, until, m_smoothing);
			frame = until;
		}
	}

	SideChainStrip::SideChainStrip(std::shared_ptr<ChannelState> state, size_t source, float gain,
		std::shared_ptr<PreFaderTap> tap, bool fromSilence)
		: m_state(std::move(state)), m_source(source), m_gain(gain), m_tap(std::move(tap)), m_fromSilence(fromSilence)
	{
	}

	void SideChainStrip::process(const graph::ProcessContext& context) noexcept
	{
		if (m_tap)
			for (int c = 0; c < std::min(context.channels, m_tap->channels()); ++c)
				std::memcpy(context.audio[c], m_tap->channel(c), context.frames * sizeof(float));
		if (context.frames == 0)
			return;
		std::atomic<float>& stored = m_state->sideChainSends[m_source].gain;
		float gain = m_fromSilence ? 0.0f : stored.load(std::memory_order_relaxed);
		m_fromSilence = false;
		ChannelStrip::glide(context, context.channels, gain, m_gain);
		stored.store(gain, std::memory_order_relaxed);
	}

	void ListenStrip::process(const graph::ProcessContext& context) noexcept
	{
		if (m_tap) // PFL: the channel's pre-fader tap, before its fader and pan, instead of its output
			for (int c = 0; c < std::min(context.channels, m_tap->channels()); ++c)
				std::memcpy(context.audio[c], m_tap->channel(c), context.frames * sizeof(float));
		if (context.frames == 0)
			return;
		float gain = m_state->listenGain.load(std::memory_order_relaxed);
		ChannelStrip::glide(context, context.channels, gain, m_listens ? 1.0f : 0.0f);
		m_state->listenGain.store(gain, std::memory_order_relaxed);
	}

	uint32_t ChannelStrip::latency() const
	{
		const uint32_t source = m_source ? m_source->latency() : 0;
		return source + sectionsLatency();
	}

	uint32_t ChannelStrip::sectionsLatency() const
	{
		return m_part == StripPart::Source ? 0 : m_state->sections.latency(m_lookAhead);
	}

	void ChannelStrip::process(const graph::ProcessContext& context) noexcept
	{
		m_state->played.store(true, std::memory_order_relaxed);
		if (m_part == StripPart::Fader)
		{
			// The source node played the automation in this block already, or ahead of it in the same chain.
			fade(context, m_state->faderEvents);
			return;
		}
		m_sourceEvents.clear();
		m_faderEvents.clear();
		for (const graph::ProcessEvent& event : context.eventsIn)
			m_sourceEvents.add(event);
		m_sourceEvents.nextSource();
		m_state->pluginEvents.clear();
		m_delays.frames = context.frames;
		m_state->automation.play(context.transport, m_processors, m_slots, m_sourceEvents, m_faderEvents,
			m_state->pluginEvents, m_smoothing, m_sentAgain.capacity() > 0 ? &m_sentAgain : nullptr, m_midiOutput,
			m_sendLevels && m_chaseSendLevels, m_delays, m_chaser && m_chaser->keepsControls());
		// The events a follower hearing its own track made for the source in the last block come with this one, their
		// offsets kept inside it, as a render's last block can be shorter than the one they are offsets of. Their key
		// marks them as moved values, so that the late pass below moves the automation around, not them.
		if (context.frames != 0)
		{
			m_sourceEvents.nextSource();
			for (const graph::ProcessEvent& event : m_state->modulatedSource)
			{
				graph::ProcessEvent inside = event;
				inside.offset = std::min(inside.offset, context.frames - 1);
				inside.key = 0xFF;
				m_sourceEvents.add(inside);
			}
			m_state->modulatedSource.clear();
		}
		if (context.frames != 0)
			m_chaseSendLevels = false;
		// The modulators run before the source, as they always did: an LFO, a macro or a side-chained follower doesn't
		// need the source's output, and the automation of an instrument's parameter meets the modulation of it in this
		// block. Their events for the source go to it, which takes them in this block.
		m_state->automation.modulate(context.transport, context.sideChain, context.sideChainCount, context.frames,
			m_sampleRate, m_slots, m_plugins, m_sourceEvents, m_faderEvents, m_state->pluginEvents);

		if (m_monitoring && context.frames > 0)
		{
			const graph::TransportBlock& transport = context.transport;
			glide(context, context.channels, m_state->monitorGain,
				m_monitoring->active(transport.playing, transport.recording) ? 1.0f : 0.0f);
		}

		if (m_source)
		{
			const graph::TransportBlock source = m_instrumentSegments && context.frames > 0
				? m_state->automation.instrumentTransport(
					  context.transport, m_delays.instrument, context.frames, m_sampleRate, *m_instrumentSegments)
				: context.transport;
			m_source->process({context.audio, context.channels, context.frames, m_sourceEvents, context.eventsOut,
				source, context.sideChain, context.sideChainCount, context.routedMidiNotes, context.meters});
		}
		else
		{
			if (m_mixesClips && context.sideChainCount > 0)
				for (int c = 0; c < context.channels; ++c)
					for (uint32_t i = 0; i < context.frames; ++i)
						context.audio[c][i] += context.sideChain[0].audio[c][i];
			for (const graph::ProcessEvent& event : m_sourceEvents)
				context.eventsOut.add(event);
		}
		// A follower without a side-chain source hears what its track plays (#187, pp. 1051-1052): the audio after
		// the source and the monitoring gain, before the pre section, so an input the track doesn't monitor isn't
		// heard. It runs here, together with what it moves: its targets behind the source get their events in this
		// block — the audio it hears is already late by the source's latency, so they need delays.pre less — and
		// those on the source go with the next block (m_state->modulatedSource, above), a fixed delay of one block,
		// which the device's block size fixes for the graph.
		m_state->automation.modulateLate(context.transport, context.audio, context.channels, context.sideChain,
			context.sideChainCount, context.frames, m_sampleRate, m_slots, m_plugins, m_sourceEvents,
			m_state->modulatedSource, m_faderEvents, m_state->pluginEvents);
		// The send controls play after the modulators, which move the send levels with the fader's events. The source
		// runs before every send node and direct routing switch, including when inserts separate it from the fader;
		// a new tap chases the send controls (tapSendLevels).
		playControls(*m_state, m_faderEvents, m_sendLevels.get(), context.frames);
		if (m_instrument)
			noteMidiActivity(m_instrument->played(), context.frames, context.meters);
		else
			m_state->midiActivity.store(false, std::memory_order_relaxed);
		if (context.channels == 0)
		{
			muteMidi(context.eventsOut, context.transport);
			if (m_send != 0)
				context.eventsOut.comesFrom(m_send, m_state->automation.heardNow() != HeardAgain::No);
			if (m_chaser)
				m_chaser->liveControls()->setSilent(m_state->midiMuted || m_state->midiSilenced);
			meterMidi(context);
			if (m_soundPorts)
			{
				SoundPortEvents& sounds = *m_soundPorts;
				// MIDI note expression is already converted to controllers, but keeps its sound's output.
				const auto toPort = [](const graph::ProcessEvent& event) noexcept { return event.output != 0; };
				sounds.events.clear();
				for (const graph::ProcessEvent& event : context.eventsOut)
					if (toPort(event))
						sounds.events.add(event); // as large as eventsOut
				context.eventsOut.removeIf(toPort);
			}
		}
		render(RenderPoint::Source, context);
		m_state->sections.processPre(m_faderEvents, context.audio, context.channels, context.frames);
		if (m_meterPosition == MeterPosition::Input && context.channels > 0)
			m_state->meter.process(context.audio, context.channels, context.frames, m_sampleRate, context.meters);

		if (m_part == StripPart::Source)
		{
			m_state->faderEvents.clear();
			for (const graph::ProcessEvent& event : m_faderEvents)
				m_state->faderEvents.add(event);
			return;
		}
		fade(context, m_faderEvents);
	}

	void ChannelStrip::playsInstrument(std::shared_ptr<const InstrumentChannel> instrument)
	{
		if (static_cast<const graph::Processor*>(instrument.get()) == m_source.get())
			m_instrument = std::move(instrument);
	}

	void ChannelStrip::resetMidi() noexcept
	{
		m_state->automation.midiReset();
		if (m_source)
			m_source->resetMidi();
	}

	void ChannelStrip::delayAutomation(const AutomationDelays& delays)
	{
		m_delays = delays;
		if (delays.instrument != 0)
			m_instrumentSegments =
				std::make_unique<std::array<graph::TransportSegment, TransportHistory::g_capacity>>();
	}

	void ChannelStrip::noteMidiActivity(
		const graph::EventBuffer& played, uint32_t frames, MeterPublication* meters) noexcept
	{
		ChannelState& state = *m_state;
		state.midiQuiet += frames;
		for (const graph::ProcessEvent& event : played)
			if (event.type == graph::ProcessEvent::Type::NoteOn || event.type == graph::ProcessEvent::Type::Controller)
				state.midiQuiet = std::min<uint64_t>(state.midiQuiet, frames - std::min(event.offset, frames));
		const bool active = static_cast<double>(state.midiQuiet) < m_sampleRate / 10.0;
		if (meters != nullptr)
		{
			meters->midiActivityMeasured = true;
			meters->midiActivity = active;
		}
		else
		{
			state.midiActivity.store(active, std::memory_order_relaxed);
		}
	}

	void ChannelStrip::meterMidi(const graph::ProcessContext& context) noexcept
	{
		if (m_midiLevel.size() < context.frames)
			return;
		ChannelState& state = *m_state;
		const auto loudest = [&state]() noexcept
		{
			for (size_t velocity = state.midiVelocities.size() - 1; velocity > 0; --velocity)
				if (state.midiVelocities[velocity] > 0)
					return static_cast<float>(velocity) / 127.0f;
			return 0.0f;
		};
		uint32_t at = 0;
		float level = loudest();
		for (const graph::ProcessEvent& event : context.eventsOut)
		{
			using Type = graph::ProcessEvent::Type;
			if (event.type != Type::NoteOn && event.type != Type::NoteOff)
				continue;
			const uint32_t offset = std::clamp(event.offset, at, context.frames);
			std::fill(m_midiLevel.begin() + at, m_midiLevel.begin() + offset, level);
			at = offset;
			uint8_t& velocity = state.midiVelocity[(size_t{event.channel & 15U} * 128) + (event.key & 127U)];
			if (velocity > 0)
				--state.midiVelocities[velocity - 1U];
			velocity = event.type == Type::NoteOn ? static_cast<uint8_t>(midi::velocityToMidi1(event.velocity) + 1) : 0;
			if (velocity > 0)
				++state.midiVelocities[velocity - 1U];
			level = loudest();
		}
		std::fill(m_midiLevel.begin() + at, m_midiLevel.begin() + context.frames, level);
		const float* levels = m_midiLevel.data();
		state.meter.process(&levels, 1, context.frames, m_sampleRate, context.meters);
	}

	int DroppedMidi::kindOf(const graph::ProcessEvent& event) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		const auto channel = static_cast<int>((event.channel & 15U) * g_perChannel);
		switch (event.type)
		{
		case Type::Controller:
			return channel + (event.key & 127);
		case Type::Program:
			return channel + 128;
		case Type::PitchBend:
			return channel + 129;
		case Type::ChannelPressure:
			return channel + 130;
		case Type::NoteOn:
		case Type::NoteOff:
		case Type::PolyPressure: // its note was ended
		case Type::SysEx:
		case Type::Parameter:
		case Type::NoteExpression:
			return -1;
		}
		return -1;
	}

	void DroppedMidi::drop(const graph::ProcessEvent& event) noexcept
	{
		const int kind = kindOf(event);
		if (kind < 0)
			return;
		const auto index = static_cast<uint16_t>(kind);
		if (m_waiting[index])
			unlink(index);
		m_previous[index] = m_last;
		m_next[index] = g_none;
		(m_last != g_none ? m_next[m_last] : m_first) = index;
		m_last = index;
		m_waiting[index] = true;
		m_values[index] = event.value;
		m_keys[index] = event.key;
	}

	void DroppedMidi::forget(const graph::ProcessEvent& event) noexcept
	{
		const int kind = kindOf(event);
		if (kind < 0 || !m_waiting[static_cast<size_t>(kind)])
			return;
		const auto index = static_cast<uint16_t>(kind);
		unlink(index);
		m_waiting[index] = false;
	}

	void DroppedMidi::unlink(uint16_t kind) noexcept
	{
		const uint16_t previous = m_previous[kind];
		const uint16_t next = m_next[kind];
		(previous != g_none ? m_next[previous] : m_first) = next;
		(next != g_none ? m_previous[next] : m_last) = previous;
	}

	void DroppedMidi::clear() noexcept
	{
		for (uint16_t kind = m_first; kind != g_none; kind = m_next[kind])
			m_waiting[kind] = false;
		m_first = g_none;
		m_last = g_none;
	}

	void ChannelStrip::muteMidi(graph::EventBuffer& out, const graph::TransportBlock& transport) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		ChannelState& state = *m_state;
		// Soloed out or disabled: the track sends nothing, as while a mute mutes it. That is when its automation says
		// so, in the block in which its automation raises the heard-again flag for the chase, also where a strip of
		// the graph from before still runs and its sequencer still plays the parts.
		const bool quiet = state.automation.quietNow();
		// Another project's track on this channel: what the old one's mute kept isn't this one's, and the pedals that
		// hold the old one's notes go up at the block's start, before this one's events, as a mute releases them: the
		// next project may play the same instrument (project.revert), which would keep them down.
		bool release = false;
		if (state.midiProject != m_project)
		{
			state.midiProject = m_project;
			state.midiDropped.clear();
			state.midiQuietPedals = {};
			for (const std::array<uint32_t, 3>& values : state.midiPedals)
				release = release ||
					std::any_of(values.begin(), values.end(),
						[](uint32_t value) { return midi::controllerToMidi1(value) != 0; });
			if (!release)
				state.midiPedals = {};
		}
		const auto isMute = [](const graph::ProcessEvent& event) noexcept
		{ return event.type == Type::Parameter && event.parameter == ChannelFader::Mute; };
		const auto note = [](const graph::ProcessEvent& event) noexcept
		{ return (size_t{event.channel & 15U} * 128) + (event.key & 127U); };
		// A pedal's index in ChannelState::midiPedals.
		const auto pedal = [](uint8_t controller) noexcept -> size_t
		{
			if (controller == 64)
				return 0;
			return controller == 66 ? 1 : 2;
		};
		// Keeps track of the notes that sound and the pedals' values, for an event that passes.
		const auto track = [&state, &note, &pedal](const graph::ProcessEvent& event) noexcept
		{
			if (event.output != 0 && (event.type == Type::NoteOn || event.type == Type::NoteOff))
			{
				state.midiRoutedHeld.removeIf([&](const graph::ProcessEvent& held)
					{ return held.output == event.output && note(held) == note(event); });
				if (event.type == Type::NoteOn)
				{
					graph::ProcessEvent held = event;
					held.offset = 0;
					state.midiRoutedHeld.add(held);
				}
			}
			else if (event.type == Type::NoteOn || event.type == Type::NoteOff)
			{
				state.midiHeld[note(event)] = event.type == Type::NoteOn;
			}
			else if (event.type == Type::Controller && graph::holdsNotes(event.key))
			{
				state.midiPedals[event.channel & 15U][pedal(event.key)] = event.value;
			}
		};
		// Whether an event passes: a note-off of a note that sounds always does. A muted one's value waits for
		// unmuting; one that passes replaces such a value of its kind, unless it goes out before it (replaces false).
		const auto pass = [&state, &note, &track](const graph::ProcessEvent& event, bool replaces = true) noexcept
		{
			if (event.type == Type::NoteOff && event.output != 0 &&
				std::any_of(state.midiRoutedHeld.begin(), state.midiRoutedHeld.end(),
					[&](const graph::ProcessEvent& held)
					{ return held.output == event.output && note(held) == note(event); }))
			{
				track(event);
				return true;
			}
			if (event.type == Type::NoteOff && event.output == 0 && state.midiHeld[note(event)])
			{
				state.midiHeld[note(event)] = false;
				return true;
			}
			if (state.midiMuted || state.midiSilenced)
			{
				state.midiDropped.drop(event);
				return false;
			}
			track(event);
			if (replaces && state.midiDropped.waiting())
				state.midiDropped.forget(event);
			return true;
		};
		// The track's own chase, for its strip alone (chaseFrom): a mute that keeps it keeps the values for unmuting;
		// otherwise the instrument chased them, which makes values dropped before stale.
		const graph::EventBuffer* chased = m_chased && !m_chased->empty() ? m_chased.get() : nullptr;
		// Heard again after playback moved while it was silent: the sequencer that chases the track chases the kinds
		// its channel sends again, the track's latest included, and the track's own chase is in chased. Of those kinds
		// what the mute kept is forgotten before anything that waits goes out, so that only the chased value reaches
		// the instrument; also a value that the track's MIDI input sent into the mute, as at a jump.
		if (state.midiDropped.waiting() && state.automation.heardNow() != HeardAgain::No)
		{
			// The pedals that silencing the track released: its parts may have moved them where it wasn't heard, so
			// only the chase knows where they are, but those that MIDI input holds.
			if (state.automation.heardNow() == HeardAgain::Quiet)
			{
				const ControlBits live = m_chaser ? m_chaser->liveControls()->held() : ControlBits{};
				for (size_t control = 0; control < state.midiQuietPedals.size(); ++control)
					for (uint8_t channel = 0; channel < 16; ++channel)
						if ((state.midiQuietPedals.at(control) & ~live.at(control) & (1U << channel)) != 0)
							state.midiDropped.forget(controlAtRest(control, channel, 0));
			}
			if (m_chaser)
				for (const graph::ProcessEvent& kind : m_channelKinds)
					if (m_chaser->chasesKindOf(kind))
						state.midiDropped.forget(kind);
			if (chased != nullptr)
				for (const graph::ProcessEvent& event : *chased)
					state.midiDropped.forget(event);
			// A track that isn't routed to an instrument (no chaseFrom) chases into its own events, at the block's
			// start, where its sequencer chases them after the channel's values: what it sets there, the chase or the
			// track's events, is later than what the mute kept. The values that the automation sent again there are
			// earlier.
			if (!m_chased)
			{
				std::bitset<DroppedMidi::g_kinds> again;
				for (const graph::ProcessEvent& event : m_sentAgain)
					if (const int kind = DroppedMidi::kindOf(event); event.offset == 0 && kind >= 0)
						again[static_cast<size_t>(kind)] = true;
				for (const graph::ProcessEvent& event : out)
					if (const int kind = DroppedMidi::kindOf(event);
						event.offset == 0 && kind >= 0 && !again[static_cast<size_t>(kind)])
						state.midiDropped.forget(event);
			}
		}
		const auto take = [&state, &track](const graph::ProcessEvent& event) noexcept
		{
			if (state.midiMuted || state.midiSilenced)
			{
				state.midiDropped.drop(event);
				return;
			}
			track(event);
			if (state.midiDropped.waiting())
				state.midiDropped.forget(event);
		};
		// The block's jumps up to offset (a start, a locate or a cycle jump, as the sequencer finds them): what the
		// mute dropped before one is stale after it, where the chase sets what is in effect.
		size_t segment = 0;
		int64_t jumped = -1; // the offset of the block's last jump so far
		// A jump and a stop put the pedals back to rest where the events arrive (ControlReset), so a mute has none to
		// press again, but those that the track's MIDI input holds.
		const auto resetControls = [this, &state]() noexcept
		{
			if (!m_chaser || m_chaser->keepsControls())
				return;
			const ControlBits live = m_chaser->liveControls()->held();
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (size_t control = 0; control < live.size(); ++control)
					if ((live.at(control) & (1U << channel)) == 0)
					{
						if (control < state.midiPedals[channel].size())
							state.midiPedals[channel].at(control) = 0;
						if (state.midiDropped.waiting())
							state.midiDropped.forget(controlAtRest(control, channel, 0));
					}
		};
		const auto jumpsUntil = [&state, &transport, &segment, &jumped, &resetControls](uint32_t offset) noexcept
		{
			if (!transport.playing)
			{
				if (segment > 0)
					return;
				segment = 1;
				if (state.midiJumps.playing()) // a stop
					resetControls();
				if (state.midiJumps.stopped(transport.position)) // a locate while stopped
				{
					state.midiDropped.clear();
					resetControls();
					jumped = 0;
				}
				return;
			}
			for (; segment < transport.segmentCount && transport.segments[segment].offset <= offset; ++segment)
			{
				const graph::TransportSegment& at = transport.segments[segment];
				if (state.midiJumps.plays(at))
				{
					state.midiDropped.clear();
					resetControls();
					jumped = at.offset;
				}
			}
		};
		if (!release && !quiet && !state.midiMuted && !state.midiSilenced && !state.midiDropped.waiting() &&
			chased == nullptr && std::none_of(m_faderEvents.begin(), m_faderEvents.end(), isMute))
		{
			for (const graph::ProcessEvent& event : out)
			{
				jumpsUntil(event.offset);
				pass(event);
			}
			jumpsUntil(UINT32_MAX);
			return;
		}
		// The block's events while they are muted, in the buffer of the fader's output, which a channel without audio
		// doesn't use. m_sourceEvents still has what the source received, the channel's values among them.
		graph::EventBuffer& events = m_faderOut;
		events.clear();
		for (const graph::ProcessEvent& event : out)
			events.add(event);
		out.clear();
		// After a project change's pedal releases, the block's last values that no longer fit wait as if a mute had
		// dropped them, each at its place among the block's events: a later event of its kind that passes, e.g. the
		// pedal's release after a press that waits, replaces it.
		std::bitset<graph::g_maxEventsPerBlock> deferred;
		if (release)
		{
			for (size_t channel = 0; channel < state.midiPedals.size(); ++channel)
				for (const uint8_t controller : {uint8_t{64}, uint8_t{66}, uint8_t{69}})
					if (midi::controllerToMidi1(state.midiPedals[channel][pedal(controller)]) != 0)
					{
						graph::ProcessEvent up;
						up.type = Type::Controller;
						up.channel = static_cast<uint8_t>(channel);
						up.key = controller;
						out.add(up);
					}
			state.midiPedals = {};
			size_t over = out.size() + events.size() > out.capacity() ? out.size() + events.size() - out.capacity() : 0;
			for (size_t i = events.size(); i > 0 && over > 0; --i)
				if (!graph::endsNotes(events[i - 1]))
				{
					deferred[i - 1] = true;
					--over;
				}
		}
		// Before a mute's count note-offs and pedal releases: in a full buffer they take the places of the last
		// values that passed (EventBuffer::addEnd), which then wait for unmuting as if the mute had dropped them,
		// kept oldest first so that the latest of a kind wins and the kinds keep their order.
		const auto makeRoom = [&state, &out](size_t count) noexcept
		{
			const size_t room = out.capacity() - out.size();
			if (count <= room)
				return;
			size_t displaced = count - room;
			size_t first = out.size();
			for (; first > 0 && displaced > 0; --first)
				if (!graph::endsNotes(out[first - 1]))
					--displaced;
			for (size_t i = first; i < out.size(); ++i)
				if (!graph::endsNotes(out[i]))
					state.midiDropped.drop(out[i]);
		};
		// The events that end notes go first in a full buffer, so that no note hangs.
		const auto put = [&out](const graph::ProcessEvent& event) noexcept
		{ return graph::endsNotes(event) ? out.addEnd(event) : out.add(event); };
		size_t next = 0;  // the events from here on haven't passed yet
		size_t ahead = 0; // but this many of them, which went out early
		// Sends what the mute dropped at offset, as far as it fits with room left for the block's events still to
		// come; the rest follows in the next block.
		const auto resend = [this, &state, &out, &next, &ahead, &track, &events](uint32_t offset) noexcept
		{
			state.midiDropped.send(offset,
				[this, &out, &next, &ahead, &track, &events](graph::ProcessEvent event) noexcept
				{
					// The mute released the send's pedal already.
					event.endsSendOnly = m_send != 0 && graph::endsNotes(event);
					if (out.size() + (events.size() - next - ahead) >= out.capacity() || !out.add(event))
						return false;
					track(event);
					return true;
				});
		};
		// What waits goes out at resendAt, after the values that the automation sent again at that sample (a start, a
		// locate, a jump, new automation, being heard again): the channel's program, MIDI volume, pan and MIDI
		// automation, over which the values the track's events left win, as where a mute lane unmutes. Before the
		// track's own events at that sample and a MIDI lane's new value there, which are later.
		int64_t resendAt = -1;
		const auto flush = [&resendAt, &resend](uint32_t offset) noexcept
		{
			if (resendAt >= 0 && offset > resendAt)
			{
				resend(static_cast<uint32_t>(resendAt));
				resendAt = -1;
			}
		};
		// Whether event is one that the automation sent again (m_sentAgain), which the source passes on at its sample:
		// found among those at that sample that weren't found yet, also where the source left one out (a full buffer,
		// a filter) or put its own between them.
		std::bitset<graph::g_maxEventsPerBlock> found;
		size_t unfound = 0; // m_sentAgain's first one at or after the sample that wasn't found yet
		const auto sentAgain = [this, &found, &unfound](const graph::ProcessEvent& event) noexcept
		{
			while (unfound < m_sentAgain.size() && (m_sentAgain[unfound].offset < event.offset || found[unfound]))
				++unfound;
			for (size_t i = unfound; i < m_sentAgain.size() && m_sentAgain[i].offset == event.offset; ++i)
			{
				const graph::ProcessEvent& again = m_sentAgain[i];
				if (!found[i] && again.type == event.type && again.channel == event.channel && again.key == event.key &&
					again.value == event.value && again.parameter == event.parameter)
				{
					found[i] = true;
					return true;
				}
			}
			return false;
		};
		// Ends the notes that sound at offset and then releases the pedals that hold notes.
		const auto silence = [this, &state, &out, &makeRoom, &jumped, &pedal](uint32_t offset) noexcept
		{
			size_t ends = static_cast<size_t>(std::count(state.midiHeld.begin(), state.midiHeld.end(), true)) +
				state.midiRoutedHeld.size();
			for (const std::array<uint32_t, 3>& values : state.midiPedals)
				ends += static_cast<size_t>(std::count_if(
					values.begin(), values.end(), [](uint32_t value) { return midi::controllerToMidi1(value) != 0; }));
			makeRoom(ends);
			for (size_t n = 0; n < g_midiNotes; ++n)
				if (state.midiHeld[n])
				{
					graph::ProcessEvent off;
					off.offset = offset;
					off.type = Type::NoteOff;
					off.channel = static_cast<uint8_t>(n / 128);
					off.key = static_cast<uint8_t>(n % 128);
					off.endsSendOnly = m_send != 0;
					out.addEnd(off);
					state.midiHeld[n] = false;
				}
			for (graph::ProcessEvent off : state.midiRoutedHeld)
			{
				off.type = Type::NoteOff;
				off.offset = offset;
				off.velocity = 0;
				out.addEnd(off);
			}
			state.midiRoutedHeld.clear();
			// A pedal it releases goes back to its value when it unmutes, unless the track changes it
			// meanwhile; not one released at a jump, which was down before the jump: the jump's chase sets
			// the pedals that are down where playback lands.
			const bool atJump = jumped == static_cast<int64_t>(offset);
			for (size_t channel = 0; channel < state.midiPedals.size(); ++channel)
				for (const uint8_t controller : {uint8_t{64}, uint8_t{66}, uint8_t{69}})
					if (const uint32_t value = state.midiPedals[channel][pedal(controller)];
						midi::controllerToMidi1(value) != 0)
					{
						graph::ProcessEvent up;
						up.offset = offset;
						up.type = Type::Controller;
						up.channel = static_cast<uint8_t>(channel);
						up.key = controller;
						up.value = 0;
						up.endsSendOnly = m_send != 0;
						out.addEnd(up);
						up.value = value;
						if (!atJump)
							state.midiDropped.drop(up);
					}
			state.midiPedals = {};
		};
		jumpsUntil(0);
		if (quiet && !state.midiSilenced)
		{
			state.midiQuietPedals = {};
			if (!state.midiMuted)
			{
				for (size_t channel = 0; channel < state.midiPedals.size(); ++channel)
					for (size_t control = 0; control < state.midiQuietPedals.size(); ++control)
						if (midi::controllerToMidi1(state.midiPedals[channel].at(control)) != 0)
							state.midiQuietPedals.at(control) =
								static_cast<uint16_t>(state.midiQuietPedals.at(control) | (1U << channel));
				silence(0);
			}
		}
		state.midiSilenced = quiet;
		// What was dropped meanwhile waits until the track is heard again.
		if (!state.midiMuted && !quiet)
			resendAt = 0;
		const graph::ProcessEvent* mute = m_faderEvents.begin();
		// Mutes or unmutes at the mute events up to offset. A mute silences the track at its sample; unmuting sends the
		// latest values of what the mute dropped.
		const auto muteUntil = [&](uint32_t offset) noexcept
		{
			for (; mute != m_faderEvents.end() && mute->offset <= offset; ++mute)
			{
				if (!isMute(*mute))
					continue;
				flush(mute->offset);
				jumpsUntil(mute->offset);
				const bool muted = mute->parameterValue >= 0.5;
				if (muted && !state.midiMuted)
				{
					resendAt = -1; // unmuted at this sample: what waits stays
					if (!quiet)
						silence(mute->offset);
				}
				const bool unmutes = !muted && state.midiMuted;
				state.midiMuted = muted;
				if (unmutes && !quiet)
					resendAt = mute->offset;
			}
			flush(offset);
			jumpsUntil(offset);
		};
		// The chase comes at a jump, after the mute events at its sample and before the events there.
		size_t chasedNext = 0;
		const auto chaseUntil = [&](uint32_t offset) noexcept
		{
			for (; chased != nullptr && chasedNext < chased->size() && (*chased)[chasedNext].offset <= offset;
				++chasedNext)
			{
				muteUntil((*chased)[chasedNext].offset);
				take((*chased)[chasedNext]);
			}
		};
		std::bitset<graph::g_maxEventsPerBlock> early; // the events that went out before the ones ahead of them
		for (; next < events.size(); ++next)
		{
			if (early[next])
			{
				--ahead;
				continue;
			}
			const graph::ProcessEvent& event = events[next];
			// A jump before it forgets what waits; a deferred value waits after it.
			chaseUntil(event.offset);
			muteUntil(event.offset);
			if (deferred[next])
			{
				state.midiDropped.drop(event);
				continue;
			}
			// The note-offs and the values sent again at the sample go before what waits, which is later, also those
			// that the source put after events it received there, from the track's MIDI input.
			const bool before = sentAgain(event);
			if (!before && event.type != Type::NoteOff)
			{
				if (resendAt == static_cast<int64_t>(event.offset))
					for (size_t later = next + 1; later < events.size() && events[later].offset == event.offset;
						++later)
						if (!deferred[later] && sentAgain(events[later]))
						{
							early[later] = true;
							++ahead;
							if (pass(events[later], false))
								put(events[later]);
						}
				flush(UINT32_MAX);
			}
			if (pass(event, !before || resendAt < 0))
				put(event);
		}
		chaseUntil(UINT32_MAX);
		muteUntil(UINT32_MAX);
		flush(UINT32_MAX);
	}

	void ChannelStrip::render(RenderPoint point, const graph::ProcessContext& context) noexcept
	{
		if (m_render && m_renderPoint == point)
			for (int c = 0; c < std::min(context.channels, m_render->channels()); ++c)
				std::memcpy(m_render->channel(c), context.audio[c], context.frames * sizeof(float));
	}

	void ChannelStrip::fade(const graph::ProcessContext& context, const graph::EventBuffer& events) noexcept
	{
		if (context.channels == 0)
			return;
		render(RenderPoint::Inserts, context);
		// A strip with side-chain sources has a node of its own; one that plays the source too gets that one's inputs.
		m_state->sections.processPost(events, m_lookAhead, context.audio, context.channels, context.frames,
			context.meters, context.sideChain, m_part == StripPart::Fader ? context.sideChainCount : 0);
		render(RenderPoint::Strip, context);
		if (m_tap)
			for (int c = 0; c < std::min(context.channels, m_tap->channels()); ++c)
				std::memcpy(m_tap->channel(c), context.audio[c], context.frames * sizeof(float));
		std::array<float*, g_maxMeterChannels> unpanned{};
		const int measured = m_unpanned ? std::min(m_unpanned->channels(), g_maxMeterChannels) : 0;
		for (int c = 0; c < measured; ++c)
		{
			unpanned[static_cast<size_t>(c)] = m_unpanned->channel(c);
			std::memcpy(unpanned[static_cast<size_t>(c)], context.audio[c], context.frames * sizeof(float));
		}
		m_faderOut.clear();
		// Mute Pre-Send when Mute switched since the last graph glides over this graph's first block. A channel
		// without pre-fader sends has no tap to glide from: its first tap starts at the setting.
		const float follows = m_tapFollowsMute ? 1.0f : 0.0f;
		const float from = m_state->preSendsMuted < 0.0f ? follows : m_state->preSendsMuted;
		const MutedTap muted{from == 0.0f && follows == 0.0f ? nullptr : m_tap.get(), from, follows};
		if (context.frames > 0)
			m_state->preSendsMuted = m_tap ? follows : -1.0f;
		// The fader decodes an Ambisonics channel into its destination and adds the head-locked signal of the decoder's
		// side-chain input (#190, pp. 861, 865), so it gets the block's side-chain buses too.
		m_state->fader->process({context.audio, context.channels, context.frames, events, m_faderOut, context.transport,
									context.sideChain, context.sideChainCount},
			m_panning, muted, m_unpanned.get(), m_renderPoint == RenderPoint::Panner ? m_render.get() : nullptr,
			m_positions.get());
		// A panner can make the output wider, as graph::describe gives its node.
		const int outputs = m_panning.output == ChannelFormat::None ? context.channels : channelCount(m_panning.output);
		const float target = m_silent ? 0.0f : 1.0f;
		float unpannedGain = m_state->outputGain; // the same glide for the PostFader meter
		if (context.frames > 0)
		{
			glide(context, outputs, m_state->outputGain, target);
			if (measured > 0)
				glide({unpanned.data(), measured, context.frames, events, m_faderOut, context.transport}, measured,
					unpannedGain, target);
		}
		if (m_render && m_renderPoint == RenderPoint::Fader)
			for (int c = 0; c < std::min(measured, m_render->channels()); ++c)
				std::memcpy(m_render->channel(c), m_unpanned->channel(c), context.frames * sizeof(float));
		if (m_meterPosition == MeterPosition::PostPanner)
			m_state->meter.process(context.audio, outputs, context.frames, m_sampleRate, context.meters);
		else if (m_meterPosition == MeterPosition::PostFader && measured > 0)
			m_state->meter.process(unpanned.data(), measured, context.frames, m_sampleRate, context.meters);
	}

	SlotStrip::SlotStrip(std::shared_ptr<ChannelState> state, std::shared_ptr<graph::Processor> plugin, uint8_t slot)
		: m_state(std::move(state)), m_plugin(std::move(plugin)), m_slot(slot), m_events(graph::g_maxEventsPerBlock)
	{
	}

	void SlotStrip::process(const graph::ProcessContext& context) noexcept
	{
		m_events.clear();
		for (const graph::ProcessEvent& event : context.eventsIn)
			m_events.add(event);
		m_events.nextSource();
		for (const graph::ProcessEvent& event : m_state->pluginEvents)
			if (event.key == m_slot)
				m_events.add(event);
		m_plugin->process({context.audio, context.channels, context.frames, m_events, context.eventsOut,
			context.transport, context.sideChain, context.sideChainCount});
	}
}
