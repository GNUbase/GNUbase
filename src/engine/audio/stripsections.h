// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/meters.h"
#include "engine/document/document.h"
#include "engine/dsp/chains.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/dynamics.h"
#include "engine/dsp/equalizer.h"
#include "engine/dsp/stripmodules.h"
#include "engine/graph/events.h"
#include "engine/graph/processor.h"

#include <cstdint>
#include <vector>

namespace gnubase::engine
{
	// Parameter events for the strip's sections have this plus their StripParameter id as their parameter. They
	// travel with the fader's events, which ignores them.
	inline constexpr uint32_t g_stripEvents = 256;

	// A value that glides in a straight line over the frames a parameter event's ramp gives, frame by frame.
	struct ParameterRamp
	{
		double value = 0.0; // the value of the next frame
		double start = 0.0;
		double target = 0.0;
		uint32_t length = 0; // frames of the ramp, 0 while it doesn't move
		uint32_t done = 0;

		void set(double newValue, uint32_t ramp) noexcept; // ramp 0 jumps
		double next() noexcept;                            // the value for this frame; moves on by one frame
	};

	// The channel strip's sections before the fader (#107, docs/features/channel-strip.md), which a channel keeps
	// across graph rebuilds: the pre section (gain and phase, then the low and the high cut) before the plugin slots,
	// and after them the gate, the compressor, the equalizer, the tools (the de-esser or the envelope shaper), the
	// saturation and the limiter or maximizer (#3370), most of them on the DSP cores of the built-in effects (#114).
	// Those pass the signal on in an order that can change, and can come before the slots too.
	// Their settings arrive as parameter events (g_stripEvents), the channel's static values and its automation (#658),
	// which apply at their samples: the pre gain glides along their ramps, the other values change where the events are
	// and the cores glide to them. Sections that are off cost nothing and add no latency.
	class StripSections
	{
	public:
		StripSections();

		// Off the audio thread: the first time and when the sample rate or the block size changes, which only
		// happens while no graph processes.
		void prepare(double sampleRate, uint32_t maxFrames);

		// Off the audio thread, before the graph compiles: whether the cuts and the equalizer glide to a change
		// (soft) or take it at once (quick), the user setting audio.eqTransition (reference manual pp. 461-462).
		void setTransition(dsp::Equalizer::Transition transition) noexcept
		{
			m_cuts.core.setTransition(transition);
			m_eq.core.setTransition(transition);
		}

		// Audio thread: the sections before the plugin slots, and those after them, with the block's events, sorted
		// by offset; each takes the events of its own parameters. The pre gain's value is a linear gain. lookAhead:
		// the limiter's look-ahead counts in the channel's latency (see latency), so the limiter runs only while it
		// is set, bypassed while it is off: it never delays a channel by more than the latency the graph reports.
		void processPre(const graph::EventBuffer& events, float* const* audio, int channels, uint32_t frames) noexcept;
		// With meters, a prefetch thread's block that runs ahead: its gain reduction goes there for the live side to
		// publish when the block plays (#3209). sideChain: the modules' side-chain inputs (StripSideChain), which those
		// whose side-chain is on detect instead of the channel's audio; one without channels has no source. Modules
		// after the limiter get theirs late by its look-ahead, as their audio is. order: the modules', which changes
		// while the sound fades out and in again over 10 ms.
		void processPost(const graph::EventBuffer& events, bool lookAhead, const StripOrder& order, float* const* audio,
			int channels, uint32_t frames, MeterPublication* meters = nullptr,
			const graph::AudioBus* sideChain = nullptr, int sideChainCount = 0) noexcept;

		// How much the modules reduce the level now: processPost measures it.
		ReductionMeter& reductions() { return m_reductions; }

		// The delay processPost adds while the limiter's look-ahead counts (processPost's lookAhead). After prepare.
		uint32_t latency(bool limiter) const { return limiter ? m_limiter.latency() : 0; }

	private:
		// An equalizer that runs while a band is on and for a while after the last one went off, so it glides out.
		struct Filters
		{
			dsp::Equalizer core;
			uint32_t tail = 0; // frames it still runs for with every band off
			bool on = false;

			void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t tailFrames) noexcept;
		};

		// Plays the events of the pre section's parameters or of the others, rendering the frames between them.
		template <typename Render>
		void play(const graph::EventBuffer& events, bool pre, uint32_t frames, const Render& render) noexcept;
		void applyPre() noexcept;
		void applyPost() noexcept;
		// applyPost's parts for the gate and the compressors, and for StripModules' others and the limiter.
		void applyDynamics(bool all, uint32_t fade) noexcept;
		void applyModules(bool all, uint32_t fade) noexcept;
		// One module, on the frames from begin to end of a block that is measured from measureFrom on.
		struct Block
		{
			float* const* audio;
			int channels;
			uint32_t measureFrom;
			bool lookAhead;
			const graph::AudioBus* sideChain;
			int sideChainCount;
			std::array<float, StripReadingCount> readings; // the strongest from measureFrom on
		};
		void processModule(StripPlace place, Block& block, uint32_t begin, uint32_t end) noexcept;
		// A module's side-chain input, or null while that is off or has no source.
		const graph::AudioBus* sideChainOf(StripSideChain::Input input, StripPlace place, double on, const Block& block,
			uint32_t begin, uint32_t end) noexcept;
		// Whether the signal passes more than one module, so that it matters in which order.
		bool ordered(bool lookAhead) const noexcept;
		// Runs a dynamics core that is on, and while it switches on or off, crossfades between what comes in and what
		// it makes of it along wet.
		// sideChain: what the core detects instead of the audio, or null; detector: the filter on what it detects.
		template <typename Core> void crossfade(Core& core, ParameterRamp& wet, float* const* audio, int channels,
			uint32_t begin, uint32_t end, uint32_t measureFrom, const graph::AudioBus* sideChain = nullptr,
			dsp::StripDetector* detector = nullptr) noexcept;

		double m_sampleRate = 0.0;
		uint32_t m_maxFrames = 0;
		uint32_t m_tailFrames = 0;
		// What the events set, each the settings of its own half only: a prefetch thread may process the pre section
		// while the audio thread processes the others (#1866). The pre gain is in m_gain.
		ChannelSections m_preValues;
		ChannelSections m_postValues;
		ParameterRamp m_gain;          // the pre gain, linear
		dsp::Smoothed m_polarity{1.0}; // -1 with the phase inverted: it glides through zero
		Filters m_cuts;                // bands 0 and 5: the low and the high cut
		Filters m_eq;                  // bands 1 to 4
		dsp::Gate m_gate;
		dsp::StripDetector m_gateDetector;
		dsp::Compressor m_compressor;
		dsp::DrivenCompressor m_tube{12.0};
		dsp::StripDetector m_tubeDetector;
		dsp::DrivenCompressor m_vintage{6.0};
		dsp::StripDeEsser m_deEsser;
		dsp::TransientShaper m_shaper;
		dsp::StripSaturation m_saturation;
		dsp::TapeMachine m_tape;
		dsp::Limiter m_limiter;        // and the maximizer
		ParameterRamp m_gateWet;       // 1 while the gate is on
		ParameterRamp m_compressorWet; // 1 while the compressor is on and it is the type chosen
		ParameterRamp m_tubeWet;
		ParameterRamp m_vintageWet;
		ParameterRamp m_deEsserWet; // 1 while the tools are on and it is the one chosen
		ParameterRamp m_shaperWet;
		ParameterRamp m_saturationWet;
		ParameterRamp m_tapeWet;
		StripOrder m_order = g_stripOrder; // that plays
		ParameterRamp m_orderGain;         // goes to 0 and back to 1 while it changes
		// The side-chain inputs of modules after the limiter: each one's last frames, as many as its look-ahead, and
		// the input that the module which runs now gets from them.
		struct LateInput
		{
			std::vector<float> ring;
			uint32_t position = 0;
			bool used = false; // in this block or the last
		};
		std::array<LateInput, g_stripSideChains.size()> m_late;
		std::vector<float> m_lateSamples; // dsp::g_maxChannels channels of m_maxFrames
		std::array<float*, dsp::g_maxChannels> m_lateChannels{};
		graph::AudioBus m_lateBus;
		uint32_t m_switchFrames = 0; // that a switch of any of them crossfades over
		std::vector<float> m_dry;    // the input while they do, dsp::g_maxChannels channels of m_maxFrames
		bool m_limiterRuns = false;
		ReductionMeter m_reductions;
		ChannelSections m_appliedPre; // the values the cores have
		ChannelSections m_appliedPost;
		bool m_freshPre = true; // nothing applied yet: the values apply at once
		bool m_freshPost = true;
	};
}
