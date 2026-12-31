// SPDX-License-Identifier: GPL-3.0-or-later
// The key editor's time axis (ui/keyeditor.h): the lines of bars, beats and the grid, the ruler with the locators, the
// part borders, and the project cursor with Auto-Scroll. docs/features/key-editor.md describes them.
#include "ui/controllerlanes.h"
#include "ui/editorruler.h"
#include "ui/keyeditor.h"
#include "ui/localization.h"
#include "ui/partborders.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr float g_minLineDistance = 6.0F; // dp: closer lines are left out
		// dp: the ruler's 20, a row of notes' 12 and the lanes' footer's 22, below the info line and the parts' rows
		// (rowsBelowToolbar): what a lower editor needs there, so that the ruler gives way where those don't fit
		constexpr float g_minRulerRoom = 54.0F;
		// And the status line's own 20 in the ruler's place, below the same rows: what it needs there, which it keeps
		// from the ruler's room
		constexpr float g_minStatusLineRoom = 54.0F;
		// dp: the status line's height, its own before the info line (keyeditor.rcss)
		constexpr float g_statusLineHeight = 20.0F;

		Rml::Property percent(double share)
		{
			return {static_cast<float>(share * 100.0), Rml::Unit::PERCENT};
		}

		// px: how far the rows below the toolbar reach into the editor, from its top: the toolbar's bottom and the
		// info line's and the parts' heights. The parts take a row of 18 dp per track (KeyEditor::partsRml), and
		// neither they nor the info line give way, so the room they leave is what the ruler and the status line judge.
		float rowsBelowToolbar(Rml::Element& root, Rml::Element& toolbar)
		{
			float height = toolbar.GetAbsoluteOffset(Rml::BoxArea::Margin).y +
				toolbar.GetBox().GetSize(Rml::BoxArea::Margin).y - root.GetAbsoluteOffset(Rml::BoxArea::Content).y;
			const char* const rows[] = {".key-editor-info", ".editor-parts"};
			for (const char* row : rows)
				if (Rml::Element* element = root.QuerySelector(row))
					height += element->GetBox().GetSize(Rml::BoxArea::Border).y;
			return height;
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setChecked(Rml::Element* item, bool checked)
		{
			if (item == nullptr || checked == item->HasAttribute("checked"))
				return;
			if (checked)
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		}

		// Checks the menu's items by the value of the attribute that they have.
		void checkItems(
			const Rml::Element* menu, const char* attribute, const std::function<bool(const std::string&)>& checks)
		{
			for (int i = 0; menu != nullptr && i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				if (item->HasAttribute(attribute))
					setChecked(item, checks(item->GetAttribute<Rml::String>(attribute, "")));
			}
		}
	}

	float KeyEditor::gridWidth() const
	{
		Rml::Element* grid = m_root ? m_root->QuerySelector(".key-editor-grid") : nullptr;
		const Rml::Context* context = grid != nullptr ? grid->GetContext() : nullptr;
		return context != nullptr
			? grid->GetBox().GetSize(Rml::BoxArea::Border).x / context->GetDensityIndependentPixelRatio()
			: 0.0F;
	}

	void KeyEditor::placeGrid()
	{
		m_gridWidth = gridWidth();
		Rml::Element* layer = m_root ? m_root->QuerySelector(".key-editor-grid .editor-grid") : nullptr;
		if (layer == nullptr)
			return;
		const double minimum = m_gridWidth > 0.0F ? static_cast<double>(g_minLineDistance / m_gridWidth) : 1.0;
		EditorGrid grid = editorGrid(m_time.signatures, m_from, m_to, m_tempo, {this->grid()}, minimum);
		if (m_snapSettings.clickPatternEmphasis)
			emphasizeEditorGrid(grid, m_time.signatures, m_time.tempo, m_time.sampleRate, m_clickPatterns);
		m_lanes->setGrid(grid);
		// Use Snap from Drum Map (p. 1227): each sound's row has the lines of its own snap. The controller lanes, whose
		// events snap to the quantize grid, show that one.
		if (m_drum && m_view.value("gridType", "") == "drumMap" && activeMap() != nullptr)
		{
			std::vector<int64_t> steps;
			steps.reserve(m_order.size());
			for (const int pitch : m_order)
				steps.push_back(this->grid(pitch));
			grid = editorGrid(m_time.signatures, m_from, m_to, m_tempo, steps, minimum);
			if (m_snapSettings.clickPatternEmphasis)
				emphasizeEditorGrid(grid, m_time.signatures, m_time.tempo, m_time.sampleRate, m_clickPatterns);
			Rml::Element* row = m_root->QuerySelector(".key-editor-row");
			const Rml::Property* height = row != nullptr ? row->GetProperty(Rml::PropertyId::Height) : nullptr;
			if (height != nullptr && Rml::Any(height->unit & Rml::Unit::LENGTH) && row->GetContext() != nullptr)
				grid.rowHeight = row->ResolveLength(height->GetNumericValue()) /
					row->GetContext()->GetDensityIndependentPixelRatio();
		}
		placeEditorGrid(*layer, grid, m_from, m_to, m_tempo);
	}

	void KeyEditor::refreshGrid()
	{
		if (m_project.empty())
			return;
		placeGrid();
		if (m_lanes)
			m_lanes->setRange(m_from, m_to, m_tempo);
		showRulerMenu();
	}

	void KeyEditor::takeClickPatterns(const Json& metronome)
	{
		engine::metronome::MetronomeSettings settings;
		engine::metronome::apply(settings, metronome, false); // only its patterns count
		m_clickPatterns = engine::metronome::patternTable(settings.patterns);
	}

	int64_t KeyEditor::snapToProject(double ticks) const
	{
		return snap(ticks, !m_snapSettings.on);
	}

	void KeyEditor::addRuler(Rml::Element& root)
	{
		Rml::Element* row = root.QuerySelector(".key-editor-ruler");
		Rml::Element* lines = root.QuerySelector(".part-border-lines");
		if (row == nullptr || lines == nullptr)
			return;
		m_ruler = std::make_unique<EditorRuler>(m_binding, *row, "key-ruler-format-menu" + m_menuSuffix,
			EditorRuler::Handlers{[this](double ticks) { return snapToProject(ticks); },
				[this](double ticks, double fraction, double length) { showRange(ticks, fraction, length); },
				[this](int64_t from, int64_t length) { recordZoom({from, length}); }, [this] { placeLocators(); },
				[this](bool start, int64_t ticks) { setView({{start ? "trackLoopStart" : "trackLoopEnd", ticks}}); }});
		localize(*row, m_strings);
		Rml::ElementPtr flags = root.GetOwnerDocument()->CreateElement("div");
		flags->SetClassNames("part-border-flags");
		m_borders = std::make_unique<PartBorders>(m_binding, *row->AppendChild(std::move(flags)), *lines,
			[this](double ticks) { return snap(ticks, !snaps()); });
	}

	void KeyEditor::showRuler()
	{
		if (!m_ruler)
			return;
		m_ruler->show(editorTimeFormat(m_view, m_project), m_time);
		m_ruler->showTrackLoop(m_view.value("trackLoop", false), m_view.value("trackLoopStart", int64_t{0}),
			m_view.value("trackLoopEnd", int64_t{0}));
		showRulerMenu();
	}

	// The status line below the toolbar (pp. 1221, 1230): the independent track loop's start and end while the view's
	// loop is on, in the ruler's time format, as the list editor's status line shows them (p. 1250). It shows only
	// then: Mouse Time Position and Mouse Value follow.
	void KeyEditor::showStatusLine()
	{
		Rml::Element* line = m_statusLine.get();
		if (line == nullptr)
			return;
		const auto start = m_view.value("trackLoopStart", int64_t{0});
		const auto end = m_view.value("trackLoopEnd", int64_t{0});
		const bool shown = m_view.value("trackLoop", false) && end > start;
		setClass(line, "shown", shown);
		if (!shown)
			return;
		const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1199)
		const auto field = [line](const char* side)
		{ return line->QuerySelector(std::string(".status-field[status=") + side + "]"); };
		const auto set = [this, format](Rml::Element* element, int64_t ticks)
		{
			const std::string rml =
				Rml::StringUtilities::EncodeRml(formatTime(format, m_time.tempo.toSeconds(ticks), m_time));
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		};
		set(field("loopStart"), start);
		set(field("loopEnd"), end);
	}

	void KeyEditor::showRulerMenu()
	{
		Rml::ElementDocument* document = m_root ? m_root->GetOwnerDocument() : nullptr;
		if (document == nullptr || m_project.empty())
			return;
		const Rml::Element* menu = document->GetElementById("key-ruler-format-menu" + m_menuSuffix);
		const TimeFormat format = editorTimeFormat(m_view, m_project);
		checkItems(menu, "ruler-time-format", [&](const std::string& name) { return name == timeFormatName(format); });
		for (int i = 0; menu != nullptr && i < menu->GetNumChildren(); ++i)
			if (Rml::Element* item = menu->GetChild(i); item->HasAttribute("click-emphasis"))
				setChecked(item, m_snapSettings.clickPatternEmphasis);
	}

	bool KeyEditor::fitRuler()
	{
		Rml::Element* root = m_ruler ? m_root.get() : nullptr;
		Rml::Element* row = root != nullptr ? root->QuerySelector(".key-editor-ruler") : nullptr;
		Rml::Element* toolbar = root != nullptr ? root->QuerySelector(".key-editor-toolbar") : nullptr;
		const Rml::Element* line = root != nullptr ? m_statusLine.get() : nullptr;
		const Rml::Context* context = root != nullptr ? root->GetContext() : nullptr;
		if (row == nullptr || toolbar == nullptr || context == nullptr)
			return false;
		const float height = root->GetBox().GetSize(Rml::BoxArea::Content).y;
		if (height <= 0.0F)
			return false; // not laid out
		const float ratio = context->GetDensityIndependentPixelRatio();
		// From the rows below the toolbar, which stay where they are, the status line showing or not: its 20 dp,
		// where it shows, come off the room that the ruler judges, so that the two don't both take the note
		// display's row of notes when the zone grows and both would come back (fitStatusLine runs first, on the same
		// rows).
		float above = rowsBelowToolbar(*root, *toolbar);
		if (line != nullptr && line->IsClassSet("shown") && !line->IsClassSet("off"))
			above += g_statusLineHeight * ratio;
		const bool hidden = row->IsClassSet("off");
		const bool low = height - above < g_minRulerRoom * ratio;
		setClass(row, "off", low);
		return low != hidden;
	}

	bool KeyEditor::fitStatusLine()
	{
		Rml::Element* root = m_statusLine ? m_root.get() : nullptr;
		Rml::Element* line = root != nullptr ? m_statusLine.get() : nullptr;
		Rml::Element* toolbar = root != nullptr ? root->QuerySelector(".key-editor-toolbar") : nullptr;
		const Rml::Context* context = root != nullptr ? root->GetContext() : nullptr;
		if (line == nullptr || toolbar == nullptr || context == nullptr || !line->IsClassSet("shown"))
			return false; // no loop on, so no line to give way
		const float height = root->GetBox().GetSize(Rml::BoxArea::Content).y;
		if (height <= 0.0F)
			return false; // not laid out
		// Below the rows below the toolbar, which stay where they are whether the line shows or not: the line and the
		// note display share that room, so that it stays as much while the line comes and goes.
		const float above = rowsBelowToolbar(*root, *toolbar);
		const bool hidden = line->IsClassSet("off");
		const bool low = height - above < g_minStatusLineRoom * context->GetDensityIndependentPixelRatio();
		setClass(line, "off", low);
		return low != hidden;
	}

	void KeyEditor::placeRuler()
	{
		if (m_ruler)
			m_ruler->place(m_from, m_to);
		if (m_borders)
			m_borders->place(m_from, m_to);
	}

	void KeyEditor::placeLocators()
	{
		Rml::Element* band = m_root ? m_root->QuerySelector(".key-editor-locators") : nullptr;
		if (band == nullptr || !m_ruler)
			return;
		const auto [left, right] = m_ruler->locators();
		const double from = std::clamp(fraction(std::min(left, right)), 0.0, 1.0);
		const double to = std::clamp(fraction(std::max(left, right)), 0.0, 1.0);
		// The ruler hides the locators while the track loop is on (p. 1142): so does the band across the notes, which
		// could be taken for the loop's range.
		setClass(band, "off", bordersShown() || m_view.value("trackLoop", false) || !(to > from));
		setClass(band, "cycle", m_ruler->cycle());
		setClass(band, "reversed", right < left);
		band->SetProperty(Rml::PropertyId::Left, percent(from));
		band->SetProperty(Rml::PropertyId::Width, percent(to - from));
	}

	void KeyEditor::setTimeFormat(const std::string& format, bool primary)
	{
		setView({{"timeFormat", format}});
		if (primary) // with Ctrl (Cmd) for all windows, as in the list editor
			m_binding.send("project.setTimeFormat", {{"timeFormat", format}});
	}

	void KeyEditor::setUserFrames(int framesPerSecond)
	{
		framesPerSecond = std::max(1, framesPerSecond);
		if (framesPerSecond == m_userFramesPerSecond)
			return;
		m_userFramesPerSecond = framesPerSecond;
		m_time.userFramesPerSecond = framesPerSecond;
		if (m_project.empty())
			return;
		renderInfo();
		showRuler();
	}

	void KeyEditor::cursorMoved()
	{
		updatePasteItem();
		if (!m_lanes->playing() && std::exchange(m_autoScrollSuspended, false))
			showAutoScroll();
		followCursor();
		placeCursor();
	}

	void KeyEditor::placeCursor()
	{
		Rml::Element* cursor = m_root ? m_root->QuerySelector(".key-editor-grid .project-cursor") : nullptr;
		if (cursor == nullptr || !m_ruler)
			return;
		const double at = fraction(m_lanes->cursorTicks());
		setClass(cursor, "off", m_parts.empty() || at < 0.0 || at > 1.0);
		cursor->SetProperty(Rml::PropertyId::Left, percent(at));
	}

	void KeyEditor::followCursor()
	{
		if (!m_ruler || m_parts.empty() || !m_autoScroll.on() || m_autoScrollSuspended || !m_lanes->playing())
			return;
		const int64_t cursor = m_lanes->cursorTicks();
		const auto length = static_cast<double>(m_to - m_from);
		if (m_autoScroll.mode() == AutoScrollMode::Stationary)
			showRange(static_cast<double>(cursor), 0.5, length);
		else if (cursor < m_from || cursor >= m_to)
			showRange(static_cast<double>(cursor), 0.0, length);
	}

	void KeyEditor::suspendAutoScroll()
	{
		if (!m_autoScroll.on() || !m_autoScroll.suspendWhenEditing() || !m_lanes->playing())
			return;
		m_autoScrollSuspended = true;
		showAutoScroll();
	}

	void KeyEditor::toggleAutoScroll()
	{
		m_autoScroll.setOn(std::exchange(m_autoScrollSuspended, false) || !m_autoScroll.on());
		showAutoScroll();
		followCursor();
	}

	void KeyEditor::chooseAutoScroll(const std::string& choice)
	{
		if (choice == "on")
		{
			toggleAutoScroll();
			return;
		}
		if (choice == "suspend")
			m_autoScroll.setSuspendWhenEditing(!m_autoScroll.suspendWhenEditing());
		else
			m_autoScroll.setMode(choice == "stationary" ? AutoScrollMode::Stationary : AutoScrollMode::Page);
		showAutoScroll();
		followCursor();
	}

	void KeyEditor::setLinkCursors(std::function<bool()> on, std::function<void()> toggle,
		std::function<void()> changed, std::function<void()> shown)
	{
		m_linkOn = std::move(on);
		m_linkToggle = std::move(toggle);
		m_viewChanged = std::move(changed);
		m_shown = std::move(shown);
		showLinkCursors();
	}

	void KeyEditor::showLinkCursors()
	{
		Rml::Element* button = m_root ? m_root->QuerySelector(".key-link-cursors") : nullptr;
		if (button == nullptr)
			return;
		const bool on = m_linkOn && m_linkOn();
		setClass(button, "checked", on);
		// Not while the independent track loop is on (reference manual pp. 89, 1192).
		const bool blocked = m_view.value("trackLoop", false);
		if (blocked)
			button->SetAttribute("disabled", "");
		else
			button->RemoveAttribute("disabled");
	}

	void KeyEditor::showAutoScroll()
	{
		if (!m_ruler || !m_root)
			return;
		Rml::Element* button = m_root->QuerySelector(".key-auto-scroll");
		setClass(button, "checked", m_autoScroll.on());
		setClass(button, "suspended", m_autoScrollSuspended);
		Rml::ElementDocument* document = m_root->GetOwnerDocument();
		if (document == nullptr)
			return;
		const std::string mode = m_autoScroll.mode() == AutoScrollMode::Stationary ? "stationary" : "page";
		checkItems(document->GetElementById("key-auto-scroll-menu" + m_menuSuffix), "auto-scroll",
			[&](const std::string& name)
			{ return name == "suspend" ? m_autoScroll.suspendWhenEditing() : name == mode; });
	}
}
