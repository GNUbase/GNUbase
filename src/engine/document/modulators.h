// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// Modulators (#187, docs/features/modulators.md, reference manual pp. 1049-1077): signals of a track that move the
// parameters they are connected to, such as LFOs.
namespace gnubase::engine
{
	class ProjectModel;

	inline constexpr size_t g_maxModulators = 8;            // of a track (p. 1070)
	inline constexpr size_t g_maxModulatorConnections = 32; // of a track
	inline constexpr size_t g_maxModulatorNodes = 32;
	inline constexpr size_t g_modulatorParameters = 48; // the ids are below it

	// In the order of modulatorTypes().
	enum class ModulatorType : uint8_t
	{
		Lfo,
		Step,
		Random,
		Shaper,
		AttackDecay,
		MorphLfo,
		WavefoldLfo,
		Macro,
		Crossfader,
		SampleHold,
		EnvelopeFollower,
	};

	// The parameters' ids: those that several types have, then each type's own.
	struct ModulatorParameter
	{
		enum Id : uint8_t
		{
			Hold = 0,
			Retriggering = 1, // RetriggerMode
			Retrigger = 2,
			SyncMode = 3, // 0 frequency, 1 note
			Frequency = 4,
			Note = 5, // modulatorNoteLength
			Phase = 6,
			RandomPhase = 7,
			LfoWave = 8, // LfoWaveform
			LfoShape = 9,
			StepCount = 8,
			StepSlopes = 9, // StepSlope
			StepSlopeAmount = 10,
			StepLevels = 16,  // 32 of them
			RandomModels = 8, // RandomModel
			ShaperLoop = 8,
			AttackDecayCurve = 8,
			AttackDecaySkew = 9,
			MorphAmount = 8,
			MorphCurve1 = 9, // MorphCurve
			MorphCurve2 = 10,
			MorphPhase2 = 11,
			MorphNote2 = 12,
			MorphSyncNote = 13,
			FoldAmount = 8,
			FoldShape = 9,
			MacroValue = 8,
			CrossfaderFade = 8,
			CrossfaderInput1 = 9,
			CrossfaderInput2 = 10,
			SampleHoldInput = 8,
			EnvelopeAttack = 8,     // ms
			EnvelopeRelease = 9,    // ms
			EnvelopeThreshold = 10, // dB
			EnvelopeGain = 11,
		};
	};

	enum class RetriggerMode : uint8_t
	{
		Free,
		Sync, // to the project start
		Midi,
	};
	enum class LfoWaveform : uint8_t
	{
		Sine,
		Triangle,
		Saw,
		Pulse,
		Ramp,
		Log,
		SampleHold1,
		SampleHold2,
	};
	enum class StepSlope : uint8_t
	{
		None,
		Rising,
		Falling,
		All,
	};
	enum class RandomModel : uint8_t
	{
		Steps,
		Smooth,
		Drift,
	};
	enum class MorphCurve : uint8_t
	{
		Sine,
		Triangle,
		Saw,
		Ramp,
		Square,
		Pulse,
	};

	// The types of modulators with their parameters, in the order of ModulatorType.
	const std::vector<processors::BuiltinInfo>& modulatorTypes();
	// The type with this id, or none.
	std::optional<ModulatorType> modulatorType(const std::string& id);

	// Whether modulators can move a parameter: the continuous ones of a channel's audio.
	bool modulates(const AutomationTarget& target);
	// Whether the notes of its trigger track restart it.
	bool retriggeredByNotes(const Modulator& modulator);

	// modulator.types, modulator.list, modulator.add, modulator.set, modulator.remove, modulator.connect,
	// modulator.setConnection and modulator.disconnect.
	void registerModulatorCommands(ProjectModel& model, Engine& engine);

	// The project's modulators as JSON, an array in the order of the project's list.
	Json modulatorsJson(const Project& project);
	// Reads modulatorsJson's array into project.modulators, after the tracks: what doesn't fit them is left out.
	void modulatorsFromJson(Project& project, const Json& json);

	// A track, or a folder's channel, left the project: its modulators go, and those that its notes trigger are
	// triggered by none. Whether anything changed.
	bool modulatorTrackRemoved(Project& project, ObjectId track);
	// A plugin slot left the project: the connections to its parameters go. Whether there were any.
	bool modulatorSlotRemoved(Project& project, ObjectId slot);
	// After tracks of from were copied into to (which may be the same project): their copies get copies of their
	// modulators. trackCopy and slotCopy return a track's and a plugin slot's copy, or 0. A trigger track without a
	// copy stays the copies' within one project. Whether there were any.
	bool copyModulators(const Project& from, Project& to, const std::function<ObjectId(ObjectId)>& trackCopy,
		const std::function<ObjectId(ObjectId)>& slotCopy);
}
