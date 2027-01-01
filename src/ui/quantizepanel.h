// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class StringTable;

	// The quantize panel (#132, reference manual pp. 372-378, docs/features/quantize.md), or the project window
	// toolbar's quantize section (p. 368), in an element. Both show the project's quantize settings (quantize.get,
	// quantize.changed) and the quantize presets (quantize.presets, quantize.presetsChanged), whichever client changes
	// them, and change them with quantize.set.
	//
	// The panel: the Quantize Presets menu (#quantize-presets), which shows the preset the settings are (quantize.get),
	// or No Preset, with a name field to save the settings as a preset and to rename or remove the user preset shown;
	// Soft Quantize and the strength (Position for a groove), Move MIDI Controllers; for a grid its type, Quantize
	// Tuplet, Quantize Swing (straight grids without tuplets only) and Catch Range, for a groove Velocity, Length,
	// Pre-Q, Max. Move and Orig. Position; Safe Range and Rough Quantize; the grid display, a bar of the grid or
	// groove's positions with the catch range around them; Auto Apply Quantize, Reset Quantize and Apply Quantize. The
	// toolbar's section: Apply Quantize, the Quantize Presets menu, Soft Quantize and Open Quantize Panel.
	//
	// Apply and Reset run the UI commands edit.quantize and edit.resetQuantize through run, as the Edit menu does, so
	// they quantize what it quantizes. With Auto Apply on, every change of the settings quantizes again (p. 375),
	// whichever client made it (quantize.changed): through autoApply with the gesture of the panel's value field that
	// made it, or 0, so that a drag can be one undo step, or without autoApply by running edit.quantize. Open Quantize
	// Panel runs window.quantizePanel. Use it on the UI thread; the binding and the strings must outlive it.
	//
	// prefix gives the ids of the toolbar's section a prefix of their own, for a second toolbar section in a document
	// that already has one, such as the list editor's (empty for the usual ones: "quantize" for the panel,
	// "toolbar-quantize" for a toolbar's section).
	//
	// Audio (#145, docs/features/audio-quantize.md): Warp Quantize On/Off (settings.warpQuantize) in both, and in the
	// panel the section for several audio tracks: Range and Offset with Slice (quantize.slice) and its Reset
	// (quantize.resetSlices), or with warp quantizing on Create (quantize.createWarpMarkers) and its Reset
	// (quantize.resetWarpMarkers), Nudge Crossfade Left and Right (quantize.nudgeCrossfade, 1 ms), and
	// Crossfade Length with Crossfade (quantize.crossfade). Those send the engine command with the panel's values
	// through audio, which adds the audio events to quantize. Open Crossfade Editor runs the UI command
	// audio.crossfadeEditor through run. Above them the Hitpoint Tracks (pp. 378, 380): each track
	// showHitpointTracks lists with its priority, 0 to 5 (default 1), which Slice and Create send.
	class QuantizePanel final : private Rml::EventListener
	{
	public:
		enum class Layout : uint8_t
		{
			Panel,
			Toolbar,
		};

		QuantizePanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Layout layout,
			std::function<void(const std::string&)> run,
			std::function<void(const std::string&, engine::Json)> audio = {},
			std::function<void(int gesture)> autoApply = {}, const std::string& prefix = {});
		~QuantizePanel() override;

		// The panel's Hitpoint Tracks: [{track, name}], such as the tracks of the audio events it would slice that have
		// hitpoints. A track keeps the priority it was given while the panel lives.
		void showHitpointTracks(const engine::Json& tracks);
		QuantizePanel(const QuantizePanel&) = delete;
		QuantizePanel& operator=(const QuantizePanel&) = delete;
		QuantizePanel(QuantizePanel&&) = delete;
		QuantizePanel& operator=(QuantizePanel&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void show();
		void showGrid();
		std::string presetsMenu() const;
		// From quantize.get's result or a quantize.changed event's data.
		void showSettings(const engine::Json& data);
		// The preset the project's settings are, as quantize.get reports it, or "" for none.
		std::string currentPreset() const;
		bool isUserPreset(const std::string& name) const;
		void set(engine::Json parameters, int gesture = 0);
		// Auto Apply: quantizes again if the settings changed from before.
		void applyAuto(const engine::Json& before, engine::RequestId request);
		void savePreset(bool rename);
		std::string presetName() const;
		// The value of one of the panel's own value fields.
		double fieldValue(const std::string& id) const;
		// The Hitpoint Tracks' priorities as quantize.slice and quantize.createWarpMarkers take them.
		engine::Json priorities() const;
		// Asks audio for quantize.slicePositions with the Slice Rules' values, the project window's cutting positions
		// (#1579, p. 378), or with null parameters for none, as with warp quantizing on.
		void showCuts();
		Rml::Element* find(const std::string& id) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus; // in the document's body
		Layout m_layout;
		std::string m_prefix;          // of the ids: quantize, toolbar-quantize or the given one
		std::string m_presetAttribute; // of the presets menu's items: preset or toolbar-preset
		std::function<void(const std::string&)> m_run;
		std::function<void(const std::string&, engine::Json)> m_audio;
		std::function<void(int)> m_autoApply;
		std::map<engine::RequestId, int> m_gestures; // of the panel's quantize.set requests that a value field sent
		engine::Json m_settings = engine::Json::object();
		engine::Json m_presets = engine::Json::array();
		engine::Json m_hitpointTracks = engine::Json::array(); // showHitpointTracks
		std::map<uint64_t, int> m_priorities;                  // by track, those changed from 1
		std::string m_preset; // the preset the settings are (quantize.get), the same in every client
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::vector<Subscription> m_subscriptions;
	};
}
