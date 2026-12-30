// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/snap.h"
#include "engine/engine.h"
#include "engine/schema.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

// Time formats for rulers and position displays (#84, reference manual pp. 69-70, 317): positions on a timeline in
// seconds from the project start, read as bars and beats, seconds, timecode or samples, the way the engine converts
// them (engine/time).
namespace gnubase::ui
{
	enum class TimeFormat : uint8_t
	{
		BarsBeats,
		Seconds,
		Timecode,   // at the project's frame rate
		Samples,    // at the project's sample rate
		UserFrames, // timecode at a frame rate of the user's
	};

	// "barsBeats", "seconds", "timecode", "samples" and "userFrames".
	std::string timeFormatName(TimeFormat format);
	std::optional<TimeFormat> timeFormatFromName(const std::string& name);

	// What converts the project's time: its tempo and signatures, its sample rate and frame rate, the project setup's
	// start time and bar offset (#78), and the user's frame rate.
	struct TimeContext
	{
		time::TempoMap tempo{120.0};
		time::SignatureMap signatures;
		double sampleRate = 48000.0;
		time::FrameRate frameRate = time::g_fps25;
		double startTime = 0.0;       // what seconds, timecode and user frames show at the project start
		double sampleStart = 0.0;     // what samples show at the project start, in seconds: ruler tracks' time offset
		int barOffset = 0;            // added to the bars shown
		time::Ticks barShift = 0;     // how much later than the signatures' the bars shown start: ruler tracks' offset
		int userFramesPerSecond = 30; // the user setting transport.userFramesPerSecond, until read
	};

	// The user setting transport.userFramesPerSecond, the frame rate of the user frames time format.
	inline constexpr const char* g_userFramesPerSecondKey = "transport.userFramesPerSecond";

	// Follows the user setting transport.userFramesPerSecond: reads it when made and follows settings.changed,
	// calling changed with each new rate (at least 1). Use it on the UI thread; the binding must outlive it.
	class UserFramesSetting
	{
	public:
		UserFramesSetting(EngineBinding& binding, std::function<void(int)> changed);
		~UserFramesSetting();
		UserFramesSetting(const UserFramesSetting&) = delete;
		UserFramesSetting& operator=(const UserFramesSetting&) = delete;
		UserFramesSetting(UserFramesSetting&&) = delete;
		UserFramesSetting& operator=(UserFramesSetting&&) = delete;

		int framesPerSecond() const { return m_framesPerSecond; }

	private:
		void apply(const engine::Json& value, bool fromChange);

		std::function<void(int)> m_notify;
		int m_framesPerSecond = 30;
		bool m_known = false; // settings.changed came before settings.get's answer
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the answer after it went
		std::optional<Subscription> m_changed;
	};

	// The tempo, signatures, sample rate, frame rate, start time and bar offset of a project as project.get returns
	// it, with userFramesPerSecond for the user frames format (30 by default). Keeps the defaults, with a warning in
	// the log, for a tempo or signature map it can't read. Views that show time every frame keep a context and read
	// it again per project answer instead (EventDisplay::time, readTimeContext); building one walks the project's JSON
	// and costs what its tempo and signature maps do.
	TimeContext projectTime(const engine::Json& project, int userFramesPerSecond = 30);

	// The time format an editor view shows its ruler's and its times in (reference manual pp. 1132, 69): the view's
	// timeFormat (editor.set), or the project's primary time format (project.get's timeFormat) while it is "project".
	TimeFormat editorTimeFormat(const engine::Json& view, const engine::Json& project);

	// The Event Colors' Grid Match (reference manual p. 1133): where a position lies on a grid of grid ticks, as its
	// cell's index within its bar, around at cells — or nothing when the position is off the grid, for the palette's
	// last color. The grid counts from each bar's start, as quantize's does (midi/quantize.cpp).
	std::optional<int64_t> gridMatchCell(int64_t position, int64_t grid, const TimeContext& time, int64_t cells);

	// How often projectTime built a context since the program started, e.g. for tests that a view keeps its context
	// while the frames go by.
	uint64_t projectTimeBuilds();

	// Where a time in project ticks lies on a view's time axis from one tick to another, 0 at from and 1 at to, and the
	// ticks at such a place: linear in ticks, or with a tempo map linear in seconds, as the project window's timeline
	// is, which the in-place editor's notes lie on (docs/features/in-place-editor.md).
	double axisFraction(double ticks, int64_t from, int64_t to, const time::TempoMap* tempo);
	double axisTicks(double fraction, int64_t from, int64_t to, const time::TempoMap* tempo);

	// Bounds a UI time to the largest project position before converting it to samples or tempo-map ticks.
	// This also keeps NaN and negative input at the project start.
	double clampPositionSeconds(double seconds, double sampleRate);
	time::Samples positionSamples(double seconds, double sampleRate);

	// A position, in seconds from the project start, as position displays show it: "0001.01.01.000",
	// "0:00:01.500", "00:00:01:12" or "72000". The parts of bars and beats are padded with zeros, so that no digit
	// moves while the transport runs; typed ones need none. Seconds, timecode and user frames count from the start
	// time, bars from the bar offset and the bar shift.
	std::string formatTime(TimeFormat format, double seconds, const TimeContext& context);

	// A position typed in the format, in seconds, or nothing for text that isn't one or is before the project start.
	// Numbers may be separated by any other characters; those left out count from the start: "3.2" is bar 3, beat 2,
	// "1:30" a minute and a half, and for timecode "5:12" five seconds and twelve frames. In bars and beats a minus
	// before the bar number types a bar before bar 1, which a negative bar offset shows: "-3.1.1.0" with a bar offset
	// of -4 (lengths take no minus).
	std::optional<double> parseTime(TimeFormat format, const std::string& text, const TimeContext& context);

	// A length from one position to another, in seconds: bars, beats, sixteenths and display ticks counted from zero,
	// "0001.01.00.000" for a bar and a beat, or a time in the other formats. parseLength reads one typed from a start.
	std::string formatLength(TimeFormat format, double from, double to, const TimeContext& context);
	std::optional<double> parseLength(
		TimeFormat format, const std::string& text, double from, const TimeContext& context);

	// Reads what projectTime does of a project as project.get returns it into the context. Returns false, and leaves
	// the context, if they aren't valid.
	bool readTimeContext(const engine::Json& project, TimeContext& context);

	// A ruler scale for a timeline in seconds: bars and beats where the tempo and signature maps put them, down to
	// display ticks; seconds, frames and samples in round steps. Labels leave out what is zero, e.g. "5.2" for the
	// second beat of bar 5. Nothing before the project start.
	RulerScale rulerScale(TimeFormat format, const TimeContext& context);

	// A ruler scale for an axis in quarter notes, linear in ticks as the list editor's event display is: the marks
	// are made in real time, from the context's tempo map, and each mark's position is mapped back to quarter notes,
	// so that a ruler in a time format follows the tempo (reference manual p. 70). Labelled marks stay at least
	// minimum apart, also where a slower tempo brings the real-time steps closer.
	RulerScale rulerScaleInQuarters(TimeFormat format, const TimeContext& context);

	// What the grid type menu and its button, and the nudge settings menu, call a grid type (reference manual
	// pp. 107-108): "Bar", "Use Quantize", "100ms", and the engine's name for the rest.
	const char* gridTypeText(engine::GridType grid);

	// The string table's id for that name, as the grid type menus and the buttons that show the chosen one have it.
	const char* gridTypeMessageId(engine::GridType grid);
}
