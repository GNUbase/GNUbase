// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

// The VST3 plugin that tests the VST3 adapter (README.md), and what the tests know about it. It is written against the
// VST3 interfaces alone, so it exercises what a VST3 host has to do: a component and a separate controller that talk
// through messages, buses, normalized parameters with units, a program list, MIDI mapping, events, note expressions,
// output parameters and events, latency, tail and both states.
namespace gnubase::tests::vst3adapter
{
	// The component's class id, as the adapter writes it in plugin ids: "vst3:<class id>".
	inline constexpr const char* g_classId = "6E7A2B114C3D4E5F8A9B0C1D2E3F4051";
	// The same plugin with a controller that has IMidiMapping2, with other assignments than its IMidiMapping.
	inline constexpr const char* g_midi2ClassId = "6E7A2B114C3D4E5F8A9B0C1D2E3F4052";
	// The same plugin with a component that has no state: its getState and setState return kNotImplemented.
	inline constexpr const char* g_statelessClassId = "6E7A2B114C3D4E5F8A9B0C1D2E3F4053";

	enum Param : uint8_t
	{
		Gain = 0,         // linear gain 2 * normalized, applied from the sample of each change; unit "Amp"
		Bypass = 1,       // the plugin's bypass: the input, delayed by the latency
		Mode = 2,         // list: Clean, Invert, Mute (VST3's rule for steps); unit "Amp"
		Latency = 3,      // latency 1000 * normalized samples, applied at activation; a change restarts the component
		Program = 4,      // program change of the root unit's program list: Init (gain 0.5), Loud (1.0), Quiet (0.25).
						  // Its default, 0.7, lies between two steps: Quiet by VST3's rule. A program also sets Mode
						  // to Clean. The component reports both; the controller knows the gain by itself.
		NoteCount = 5,    // read only: note ons received / 128, reported at the note on's sample
		LastTuning = 6,   // read only: the last tuning note expression received (normalized)
		Tempo = 7,        // read only: the tempo / 1000 at the start of every process call
		EditTrigger = 8,  // hidden: setting it to 1 makes the controller edit Gain to 0.25 as an editor would, with a
						  // gesture, and mark its state dirty. Its text says whether the controller got the component's
						  // message.
		Layout = 9,       // hidden: 1 asks for mono main buses. The controller restarts the component (kIoChanged), and
						  // the component switches its main input and output when it is deactivated.
		AudioEdit = 10,   // hidden: 1 makes the component edit Gain to 0.75 with a gesture and ask for a values rescan
						  // through the controller's component handler, on the audio thread, as many plugins do
		ProcessMode = 11, // read only, at the start of every process call: (mode of setupProcessing + 1) / 4 if the
						  // process call has the same mode, otherwise 0
		Odd = 12,         // read only: its title fills all 128 characters, without a terminator, and starts with an
						  // unpaired UTF-16 surrogate
		Bend = 13,        // controlled by pitch bend, through the MIDI mapping
		Pressure = 14,    // controlled by channel pressure, through the MIDI mapping
		BankMsb = 15,     // controlled by controller 0, bank select, through the MIDI mapping
		BankLsb = 16,     // controlled by controller 32, bank select's LSB, through the MIDI mapping
		HostSupported = 17,     // read only: 1 if the host context's IPlugInterfaceSupport says IMidiMapping,
								// IMidiMapping2, INoteExpressionController, IPlugView and
								// IPlugViewContentScaleSupport are supported, otherwise 0
		HostUnsupported = 18,   // read only: 1 if it says IMidiLearn is not supported, otherwise 0
		Menu = 19,              // hidden: setting it to 1 makes the controller ask its component handler for
								// IComponentHandler3, take the host's menu for Gain with createContextMenu, run the
								// first entry's target and pop it up, then again with an entry of its own; MenuResult
								// reports what it saw, and the tag of its own entry once that is chosen
		MenuResult = 20,        // read only: the items and results of the last Menu trigger, as text; before one,
								// "none", or that a controller terminated while the host still held a menu target
		ContextState = 21,      // read only: the process context's state flags / 2^19 at the start of each process call
		ContextMusic = 22,      // read only: projectTimeMusic
		ContextBar = 23,        // read only: barPositionMusic
		ContextContinuous = 24, // read only: continousTimeSamples / 2^20
		ContextTimeSig = 25,    // read only: time signature numerator / 16
		HostContextRequirements = 26, // read only: 1 if IPlugInterfaceSupport says IProcessContextRequirements is
									  // supported, otherwise 0
		LastAttributeType = 27,       // read only: the last MIDI 2.0 note-on attribute type received / 32
		LastAttributeData = 28,       // read only: its 16-bit data / 65535. An integer note expression of a MIDI 2.0
									  // per-note controller reports its value / (2^32 - 1) here instead
		ViewLog = 29,                 // read only: what the host did with the editor's view, as text
		ViewResize = 30,              // hidden: setting it from 0.5 on makes the view ask its frame for that much of
									  // 500 x 350
		Registered = 31,              // IMidiMapping2: the registered controller 0/5 of the first channel
		Assignable = 32,              // IMidiMapping2: the assignable controller 3/9 of the first channel
		ViewAsks = 33,                // hidden list: how the view asks for a size, a ViewAsk
		ViewDelay = 34,               // hidden: how long, in seconds, the next view takes to create and to attach
		LowLatency = 35,              // hidden: the low-latency mode, named by IParameterFunctionName: no latency from
									  // the next activation on
		ViewWayland = 36,             // hidden list: how the view behaves on Wayland from the next time it is attached
									  // on, a ViewOnWayland
		ViewFixed = 37,               // hidden: 1 for a view that can't be resized
		ParamCount = 38,
	};

	// A note on for this key makes the component send expressions out of their ranges and without numbers.
	constexpr int16_t g_brokenExpressionsKey = 127;

	// ViewAsks' steps; its normalized value is step / 3.
	enum ViewAsk : uint8_t
	{
		AskPlain = 0,
		AskAfterResizing = 1, // the view reports the new size before it asks, as many plugins' do
		AskInOnSize = 2,      // while it takes a size it asks once more, for 600 x 400
		AskOnThread = 3,      // on a thread of its own
	};

	// ViewWayland's steps; its normalized value is step / 4.
	enum ViewOnWayland : uint8_t
	{
		WaylandPlain = 0,
		WaylandNoWindow = 1, // as the SDK's toolkit: it asks its frame for the connection and the window, and shows
							 // nothing in one it is given, but answers that all went well. It also counts the views it
							 // shows, and one that isn't the first in the count stays empty.
		WaylandNothing = 2,  // it never shows anything and answers that all went well
		WaylandEarly = 3,    // it is connected since the parameter was set, and asks for nothing when it is attached
		WaylandAnimated = 4, // it draws again whenever the compositor says that the last picture showed
	};

	// ProcessContext state flag bits, and the scale ContextState reports them with, as bit values for the tests.
	enum ContextStateFlag : uint32_t
	{
		ContextPlaying = 1u << 1,
		ContextCycleActive = 1u << 2,
		ContextRecording = 1u << 3,
		ContextSystemTimeValid = 1u << 8,
		ContextProjectTimeMusicValid = 1u << 9,
		ContextTempoValid = 1u << 10,
		ContextBarPositionValid = 1u << 11,
		ContextCycleValid = 1u << 12,
		ContextTimeSigValid = 1u << 13,
		ContextSmpteValid = 1u << 14,
		ContextClockValid = 1u << 15,
		ContextContinuousTimeValid = 1u << 17,
		ContextChordValid = 1u << 18,
	};
	inline constexpr double g_contextStateScale = 524288.0; // 2^19, above the highest flag bit

	// Channel context facts the controller received through IInfoListener, reported as read-only parameter texts. The
	// ids start above the parameters above so the two groups can grow separately.
	enum ContextParam : uint8_t
	{
		ContextName = 128,       // the channel name, or "unset"
		ContextNameLength = 129, // kChannelNameLengthKey in characters, or "unset"
		ContextColor = 130,      // kChannelColorKey as 8 hex digits of ARGB, or "unset"
		ContextIndex = 131,      // kChannelIndexKey, or "unset"
		ContextCalls = 132,      // how many times setChannelContextInfos was called
		ContextParamEnd = 133,
	};

	inline constexpr uint32_t g_contextParamCount =
		static_cast<uint32_t>(ContextParamEnd) - static_cast<uint32_t>(ContextName);
	inline constexpr uint32_t g_paramCount = static_cast<uint32_t>(ParamCount) + g_contextParamCount;

	inline constexpr uint32_t g_maxLatency = 1000;
	inline constexpr uint32_t g_tail = 4800;
	inline constexpr uint8_t g_gainController = 7;       // MIDI CC 7 controls Gain
	inline constexpr uint8_t g_midi2GainController = 11; // MIDI CC 11 controls Gain through IMidiMapping2
	inline constexpr uint8_t g_bankSelect = 0;           // MIDI CC 0 controls BankMsb
	inline constexpr uint8_t g_bankSelectLsb = 32;       // MIDI CC 32 controls BankLsb
}
