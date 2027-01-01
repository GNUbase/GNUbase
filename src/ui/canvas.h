// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/fades.h"
#include "engine/document/document.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Geometry.h>
#include <RmlUi/Core/Mesh.h>
#include <RmlUi/Core/Texture.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// The canvas elements (#55): what editors show on a timeline, drawn as geometry built from data, with only what is in
// view built. docs/features/canvas.md has the reasoning and the numbers.
namespace gnubase::ui
{
	class RmlUi;

	// Registers <event-lanes>, <event-names>, <part-contents>, <waveform>, <curve>, <fade-lines> and <ruler>, and the
	// style properties they draw with:
	// stroke-color and stroke-width, and how colors that are user data show (#1312): own-fill-opacity (a number, 1 by
	// default) is how opaque an event's body is in its own color; own-color-tint (none by default, or a color) is laid
	// over an own color by its alpha for the event's outline and for a waveform, which otherwise use stroke-color and
	// color; event-inset (a length, 0 by default) keeps events, and waveforms inside their padding, that far off their
	// lane's top and bottom. ui::RmlUi does it when it starts, so every document has them.
	void registerCanvas(RmlUi& rmlui);

	// A stretch of a timeline, in the units of whoever fills the element: ticks, samples or seconds. The elements only
	// map them to the screen.
	struct TimeSpan
	{
		double start = 0.0;
		double length = 0.0;
		// A color that is user data, such as an event's or its track's color (#94), as 0xRRGGBBAA, drawn instead of
		// the style sheet's color as the style sheet's own-* properties say; 0 for the style sheet's. <event-lanes>
		// fill events with it, a <waveform> draws in it if own-color-tint isn't none.
		uint32_t color = 0;

		double end() const { return start + length; }
	};

	// A color as "#rrggbb" for TimeSpan::color: opaque, or 0 if it isn't one.
	uint32_t spanColor(const std::string& text);

	// The major key signature in fifths for a project root key name ("C" 0, "G" 1, "F" -1, "C#" -5, "G#" -4, ...),
	// 0 for none: sharps positive, flats negative, taking the enharmonic key with fewer accidentals.
	int keySignatureForRoot(const std::string& rootKey);

	// Base of the canvas elements. The attributes start (the timeline position at the left edge, default 0) and scale
	// (units per dp, default 1) are the time axis, or start and end (the position at the right edge, past start),
	// which fit that stretch into the element's width whatever it is; scroll-top (dp, default 0) scrolls vertically.
	// Geometry is built for the view and one view's width and height around it; scrolling within that only moves it, so
	// it is rebuilt once per view's width scrolled, and when the data, the scale, the size or the style changes.
	// Positions are snapped to whole pixels. The content box clips what is drawn (by scissor, so not inside a
	// transform).
	class Canvas : public Rml::Element
	{
	public:
		explicit Canvas(const Rml::String& tag) : Rml::Element(tag) {}

		// How often the element built its geometry.
		uint64_t builds() const { return m_builds; }

	protected:
		// What a build covers, in pixels: x counts from timeline position 0 (a position divided by unitsPerPixel),
		// y from the top of what scroll-top scrolls. Vertices are relative to (left, top), so they stay small.
		struct Frame
		{
			double unitsPerPixel = 1.0;
			double left = 0.0;
			double top = 0.0;
			double right = 0.0;
			double bottom = 0.0;
			Rml::Vector2f size; // the content box
			float dpRatio = 1.0F;

			// The timeline positions the build covers.
			double from() const { return left * unitsPerPixel; }
			double to() const { return right * unitsPerPixel; }
			// A timeline position as a vertex's x, on a whole pixel.
			float x(double position) const;
			// A height in pixels from the top of the scrolled content as a vertex's y.
			float y(double pixels) const { return static_cast<float>(pixels - top); }
		};

		// Adds the meshes for the frame. Untextured meshes go with an empty texture.
		virtual void build(const Frame& frame, Rml::TexturedMeshList& meshes) = 0;

		// The data changed: builds again and draws the window.
		void changed();

		// The colors and widths of the style sheets: color fills, stroke-color and stroke-width (in pixels) draw lines
		// and outlines.
		Rml::ColourbPremultiplied fill();
		Rml::ColourbPremultiplied stroke();
		float strokeWidth();
		// How own colors (TimeSpan::color) show, as the style sheets say: read once per build, not per event.
		struct OwnColors
		{
			float fillOpacity = 1.0F;         // own-fill-opacity
			std::optional<Rml::Colourb> tint; // own-color-tint, nothing if it is none
			float opacity = 1.0F;             // the element's

			// An own color as a body: at own-fill-opacity.
			Rml::ColourbPremultiplied fill(uint32_t rgba) const;
			// An own color as a line, with the tint over it; nothing if the tint is none.
			std::optional<Rml::ColourbPremultiplied> line(uint32_t rgba) const;
		};
		OwnColors ownColors();
		// event-inset in pixels.
		float eventInset();
		// event-radius in pixels.
		float eventRadius();
		void OnRender() override;
		void OnAttributeChange(const Rml::ElementAttributes& changed) override;
		void OnPropertyChange(const Rml::PropertyIdSet& changed) override;
		// Whether attributes that the build reads changed, such as how bright or opaque it draws: they build again.
		virtual bool drawsWith(const Rml::ElementAttributes& /*changed*/) const { return false; }
		// Builds again when the element's font must be generated again, e.g. after RmlUi released its glyphs. Elements
		// that draw text call it before Canvas::OnRender.
		void followFont();

	private:
		struct Piece
		{
			Rml::Geometry geometry;
			Rml::Texture texture;
		};

		double m_start = 0.0;
		double m_scale = 1.0;
		double m_end = 0.0; // the end attribute, or m_start without one
		double m_scrollTop = 0.0;
		bool m_dirty = true;
		Frame m_built;
		std::vector<Piece> m_pieces;
		uint64_t m_builds = 0;
		int m_fontVersion = -1;
	};

	// A color drawn at a brightness from 0 to 1: 0.5 as it is, less dims it toward transparent, more lightens it
	// toward white (the event display's Waveform Brightness and Note Brightness, #1313).
	Rml::ColourbPremultiplied brightened(Rml::ColourbPremultiplied colour, double brightness);

	// <event-lanes>: rows of rectangles, such as the events of tracks or the notes of a key editor (one lane per
	// pitch). Fills them with color, or with their own color if they have one at own-fill-opacity, outlined by
	// stroke-color, or an own color with own-color-tint over it, event-inset off their lane's edges. An own-color-tint
	// outlines events with a color in stroke-width even if stroke-color is transparent. event-radius rounds the events'
	// corners (#3365). The attribute body-opacity (0
	// to 1, 1 by default; the event display's Event Opacity, #1313) makes the bodies more transparent, not the
	// outlines.
	class EventLanes final : public Canvas
	{
	public:
		struct Lane
		{
			float height = 0.0F;          // dp
			std::vector<TimeSpan> events; // by start
		};

		using Canvas::Canvas;

		void setLanes(std::vector<Lane> lanes);
		const std::vector<Lane>& lanes() const { return m_lanes; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;
		bool drawsWith(const Rml::ElementAttributes& changed) const override;

	private:
		std::vector<Lane> m_lanes;
		std::vector<double> m_tops;    // each lane's top in dp, and the bottom of the last
		std::vector<double> m_longest; // each lane's longest event
	};

	// <event-names>: the names of events at their top left, in color and the element's font, event-inset off the lane's
	// top (in lanes high enough for a line then) and a quarter em in from the event's left edge (#1313). A name that
	// doesn't fit its event is cut to the characters that fit, or left out with the attribute hide-truncated; a name of
	// which no character fits is left out. A stroke-color puts a plate in that color, rounded by event-radius, behind
	// each name, so that it reads over a waveform (#3365).
	class EventNames final : public Canvas
	{
	public:
		struct Name
		{
			double start = 0.0;
			double length = 0.0;
			std::string text;
			uint64_t id = 0; // the event's id, for a drag that moves it
			bool muted = false;

			double end() const { return start + length; }
		};
		struct Lane
		{
			float height = 0.0F;     // dp
			std::vector<Name> names; // by start
		};

		using Canvas::Canvas;

		void setLanes(std::vector<Lane> lanes);
		const std::vector<Lane>& lanes() const { return m_lanes; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;
		bool drawsWith(const Rml::ElementAttributes& changed) const override;
		void OnRender() override;

	private:
		std::vector<Lane> m_lanes;
		std::vector<double> m_tops;
		std::vector<double> m_longest;
	};

	// <part-contents>: what MIDI parts hold, inside their part's box event-inset off the lane's edges (#1313): notes as
	// lines in color, from the part's highest pitch at the top to its lowest at the bottom, each as long as the note
	// and as high as a pitch's share of the box, at most a sixth of it; controllers and the other events that aren't
	// notes as bars in stroke-color from the box's bottom, as high as their value of a quarter of the box. The
	// attribute brightness (0 to 1, 0.5 by default; the event display's Note Brightness) draws the notes brighter or
	// dimmer (brightened), controller-brightness (Controller Brightness) the controllers. A part with drums shows its
	// notes as drum symbols: diamonds a line high, at least 4 dp, centred on their starts inside the part's box, in
	// rows in its drum map's order, as the drum editor has them. A part with scores (Part Data Mode Scores) shows its
	// notes as noteheads with stems on a five-line staff in stroke-color, the clef chosen from their range, with
	// ledger lines past it, hollow heads for half and whole notes, flags or beams for shorter notes grouped by the
	// part's time signature, and key-aware spellings and accidentals from its key signature, the noteheads inside the
	// part's box. With a drum map (percussion) the notation has a percussion clef and each note its sound's display
	// note, notehead, voice and technique, without accidentals; sounds without an instrument type don't show.
	class PartContents final : public Canvas
	{
	public:
		struct Note
		{
			double start = 0.0;
			double length = 0.0;
			int pitch = 0;
			int64_t ticks = 0;       // its position in project ticks, for beams
			int64_t lengthTicks = 0; // its length in project ticks, for its note value
		};
		struct Controller
		{
			double position = 0.0;
			double value = 0.0; // 0 to 1
		};
		// The notehead sets of a drum map's sounds, in the order of engine::midi::g_drumNoteheads: each has a hollow
		// or ringed head for half and whole notes.
		enum class Notehead : uint8_t
		{
			Default,
			Circled,
			X,
			CircleX,
			Plus,
			Diamond,
			TriangleUp,
			TriangleDown,
			TriangleLeft,
			TriangleRight,
			Slash,
			Rectangular,
		};
		// What marks a drum sound's playing technique, on the notehead's side away from the stem.
		enum class TechniqueMark : uint8_t
		{
			None,
			Open,     // a ring
			HalfOpen, // a ring with a line through it
			Closed,   // a plus, also for muted
		};
		// How notation shows a drum sound's notes: its map's score settings (reference manual p. 1237, #1838).
		struct DrumNotation
		{
			bool shown = false; // it has an instrument type
			int displayNote = 0;
			Notehead notehead = Notehead::Default;
			size_t voice = 0; // 0 to 3, whose stems and beams the notes share: even ones up, odd ones down
			TechniqueMark mark = TechniqueMark::None;
		};
		struct Part
		{
			double start = 0.0;
			double length = 0.0;
			std::vector<Note> notes;             // by start
			std::vector<Controller> controllers; // by position
			bool drums = false;                  // its notes as drum symbols
			std::vector<int> drumRows;           // by pitch, its sound's row in the drum map's order, from 0 at the top
			uint64_t id = 0;                     // the part's id, for a drag that moves it
			bool muted = false;
			bool scores = false;  // its notes as notation on a staff
			int keySignature = 0; // sharps positive, flats negative, for spelling notes
			int beats = 4;        // the time signature at its start, for grouping beams
			int beatType = 4;
			// By pitch, how the track's drum map has notation show its sounds, or none without a map.
			std::shared_ptr<const std::vector<DrumNotation>> percussion = nullptr;

			// How notation shows a note's sound; null without a drum map.
			const DrumNotation* drum(const Note& note) const
			{
				return percussion == nullptr ? nullptr : &percussion->at(static_cast<size_t>(note.pitch));
			}
			double end() const { return start + length; }
			// A note's row, the highest at the top: its pitch, or with drums its row in the drum map's order.
			int row(const Note& note) const
			{
				const auto pitch = static_cast<size_t>(note.pitch);
				return drums && pitch < drumRows.size() ? 127 - drumRows[pitch] : note.pitch;
			}
		};
		struct Lane
		{
			float height = 0.0F;     // dp
			std::vector<Part> parts; // by start
		};

		using Canvas::Canvas;

		void setLanes(std::vector<Lane> lanes);
		const std::vector<Lane>& lanes() const { return m_lanes; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;
		bool drawsWith(const Rml::ElementAttributes& changed) const override;

	private:
		// What setLanes works out for each part: its pitch range, its spelled diatonic range and its longest note.
		struct Range
		{
			int lowest = 0;
			int highest = 0;
			int lowestStep = 41;
			int highestStep = 41;
			double longest = 0.0;
		};

		std::vector<Lane> m_lanes;
		std::vector<std::vector<Range>> m_ranges; // by lane and part
		std::vector<double> m_tops;
		std::vector<double> m_longest;
	};

	// One channel's peak columns as media.peaks returns them: the smallest and largest sample of each column, -32767
	// to 32767.
	struct PeakColumns
	{
		std::vector<int16_t> low;
		std::vector<int16_t> high;
	};

	// The volume of an audio event (#139) from start to end: its volume (gain, linear) times its volume curve, points
	// in its clip's frames, as the engine plays it (engine::curveGain); the clip frame at start is offset, rate its
	// frames per second. The line goes from silence at the bottom of the lane to g_volumeLineTop at the top.
	struct VolumeLine
	{
		double start = 0.0;
		double end = 0.0;
		double rate = 0.0;
		int64_t offset = 0;
		double gain = 1.0;
		std::vector<engine::GainPoint> points;
		bool handles = false;         // squares at the points
		std::vector<size_t> selected; // the points whose squares are drawn in stroke-color, as selected
		// The bend handle between this point and the next (reference manual p. 400): a square half as big, half way.
		std::optional<size_t> bend;
	};
	inline constexpr double g_volumeLineTop = 1.9952623149688795; // +6 dB, the most an event's volume can be

	// <waveform>: the peaks of one or more channels, one above the other, in color, or in the span's own color with
	// own-color-tint over it if that isn't none. As high as its lane, it keeps event-inset off the lane's edges inside
	// its padding, as <event-lanes> keeps events, unless that would leave it no pixel (as in lanes no higher than twice
	// the inset, where events drop it). A pixel shows the columns it covers; columns wider than a pixel are repeated.
	// The attribute brightness (0 to 1, 0.5 by default; the event display's Waveform Brightness, #1313) draws it
	// brighter or dimmer (brightened). An audio event's waveform is drawn with its volume and volume curve (setVolume,
	// reference manual pp. 399, 402).
	class Waveform final : public Canvas
	{
	public:
		using Canvas::Canvas;

		// The columns cover span evenly.
		void setPeaks(TimeSpan span, std::vector<PeakColumns> channels);
		// The span's own color (TimeSpan::color) changes, the peaks stay.
		void setColor(uint32_t color);
		const TimeSpan& span() const { return m_span; }
		const std::vector<PeakColumns>& channels() const { return m_channels; }
		// Scales each pixel's peaks by the volume there; one with rate 0, the default, leaves them as they are.
		void setVolume(VolumeLine volume);
		const VolumeLine& volume() const { return m_volume; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;
		bool drawsWith(const Rml::ElementAttributes& changed) const override;

	private:
		TimeSpan m_span;
		VolumeLine m_volume;
		std::vector<PeakColumns> m_channels;
	};

	// A point of a curve: value from 0 (bottom) to 1 (top), and the shape of the segment that starts at it, as the
	// engine plays automation (engine::AutomationPoint).
	struct CurvePoint
	{
		double position = 0.0;
		double value = 0.0;
		engine::AutomationShape shape = engine::AutomationShape::Linear;
		double curve = 0.0;
		bool selected = false;   // its handle is drawn as selected
		bool terminator = false; // the curve ends at it: no line up to the next point, a gap (engine::AutomationPoint)
	};

	// <curve>: an automation curve, a line in stroke-color, level with the first point before it and with the last
	// one after it. With handles, each point is a square filled with color, a selected one a larger one in
	// stroke-color (automation tracks, #121); dashed draws the line in dashes, as automation tracks' static value line.
	// Gaps (reference manual p. 881) have no line: from a terminator up to the next point, and in virgin territory
	// before the first point and after the last one.
	class Curve final : public Canvas
	{
	public:
		using Canvas::Canvas;

		// Points by position.
		void setPoints(std::vector<CurvePoint> points, bool handles = false, bool dashed = false);
		const std::vector<CurvePoint>& points() const { return m_points; }
		bool dashed() const { return m_dashed; }
		// Virgin territory instead of initial values (engine::Project::virginTerritory).
		void setVirginTerritory(bool on);
		bool virginTerritory() const { return m_virginTerritory; }
		// The value up to the first point, where the curve jumps to it, instead of the first point's: a trim curve's 0
		// dB (reference manual p. 888). Without points, a level line there.
		void setLevelBefore(std::optional<double> value);
		std::optional<double> levelBefore() const { return m_levelBefore; }
		// The segment from this point to the next with its Bézier handle half way along it (reference manual p. 874),
		// a square filled with color around stroke-color. setPoints keeps it.
		void setBendHandle(std::optional<size_t> point);
		std::optional<size_t> bendHandle() const { return m_bendHandle; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;

	private:
		std::vector<CurvePoint> m_points;
		std::optional<size_t> m_bendHandle;
		std::optional<double> m_levelBefore;
		bool m_handles = false;
		bool m_dashed = false;
		bool m_virginTerritory = false;
	};

	// A fade of an audio event (#138): from start over length, rising from the bottom of its lane to the top (a fade
	// in) or falling (a fade out), with the curve the engine plays (engine/audio/fades.h): its shape or its points.
	struct FadeLine
	{
		double start = 0.0;
		double length = 0.0;
		engine::Fade curve; // its length isn't used
		bool in = true;
	};

	// <fade-lines>: the fades and volume lines of the event lanes' events in stroke-color, and handles filled with
	// color: fade handles, squares at the top of a lane at the positions given, event volume controls, squares at its
	// bottom, and a volume line's points, the selected ones in stroke-color. Like <event-lanes>, they keep event-inset
	// off the lane's top and bottom, in lanes higher than twice the inset.
	class FadeLines final : public Canvas
	{
	public:
		struct Lane
		{
			float height = 0.0F; // dp
			std::vector<FadeLine> fades;
			std::vector<double> handles;
			std::vector<VolumeLine> volumes;
			std::vector<double> faders; // the event volume controls' middles
		};

		using Canvas::Canvas;

		void setLanes(std::vector<Lane> lanes);
		const std::vector<Lane>& lanes() const { return m_lanes; }

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;

	private:
		std::vector<Lane> m_lanes;
	};

	// A tick of a ruler: labelled ticks reach to the top, the others are a quarter as high.
	struct RulerMark
	{
		double position = 0.0;
		std::string label; // empty for a minor tick
	};

	// How a ruler divides the timeline: marks adds the ticks from `from` up to `to`, by position, with the labelled
	// ones at least minimum units apart. The default counts in decimal steps of 1, 2 and 5; ui/timeformat.h has bars
	// and beats, seconds, timecode and samples.
	struct RulerScale
	{
		std::function<void(double from, double to, double minimum, std::vector<RulerMark>& marks)> marks;

		RulerScale();
	};

	// The smallest of 1, 2 and 5 times a power of ten that is at least minimum, and how many parts minor ticks divide
	// it into.
	std::pair<double, int> decimalStep(double minimum);
	// A position with as many decimals as the step needs.
	std::string decimalLabel(double position, double step);
	// Marks every step from `from` up to `to`, labelled by label, each divided by minor ticks into parts. Adds nothing
	// for more than 10,000 steps.
	void evenMarks(double from, double to, double step, int parts, const std::function<std::string(double)>& label,
		std::vector<RulerMark>& marks);

	// <ruler>: ticks in stroke-color along the bottom, labelled major ticks reaching to the top, labels in color and
	// the element's font right of their tick.
	class Ruler final : public Canvas
	{
	public:
		using Canvas::Canvas;

		void setScale(RulerScale scale);

	protected:
		void build(const Frame& frame, Rml::TexturedMeshList& meshes) override;
		void OnRender() override;

	private:
		RulerScale m_scale;
	};
}
