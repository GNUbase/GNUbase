// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/audition.h"
#include "engine/audio/automation.h"
#include "engine/audio/controlroom.h"
#include "engine/audio/extensionpreview.h"
#include "engine/audio/externaleffects.h"
#include "engine/audio/externalinstruments.h"
#include "engine/audio/hardwarerender.h"
#include "engine/audio/headtracking.h"
#include "engine/audio/linksync.h"
#include "engine/audio/meters.h"
#include "engine/audio/midiports.h"
#include "engine/audio/miditap.h"
#include "engine/audio/performance.h"
#include "engine/audio/playback.h"
#include "engine/audio/preview.h"
#include "engine/audio/recorder.h"
#include "engine/audio/sampleloader.h"
#include "engine/audio/sequencer.h"
#include "engine/audio/syncoutput.h"
#include "engine/audio/transport.h"
#include "engine/audio/warploader.h"
#include "engine/automationstamp.h"
#include "engine/controllerautomation.h"
#include "engine/graph/graph.h"
#include "engine/jobs/jobs.h"
#include "engine/metronome/metronome.h"
#include "engine/midi/mackiecontrol.h"
#include "engine/plugins/slotinstances.h"
#include "engine/processors/midieffects.h"
#include "engine/processors/sampler.h"
#include "engine/schema.h"
#include "platform/audio/device.h"
#include "platform/audio/dummydevice.h"
#include "platform/rt/mpmcqueue.h"
#include "platform/rt/snapshotpublisher.h"
#include "platform/rt/triplebuffer.h"
#include "platform/rt/workerpool.h"

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class MixdownFiles;
	struct RenderSnapshot;

	namespace plugins
	{
		class SlotInstances;
	}

	namespace settings
	{
		class Store;
	}

	// Plays the project through an audio device. On the command thread it compiles the processing graph for the
	// device's format whenever the project's render snapshot changes, and hands it to the audio thread. On the audio
	// thread it copies the device inputs into the input busses, processes the graph where the transport plays and
	// copies the output busses to the device outputs. Audio tracks play their events from disk streams (Playback):
	// offline rendering waits for the streams before every block; in real time a cue thread keeps them ahead. MIDI
	// and instrument tracks play their parts through sequencers, which last across rebuilds, as do instruments.
	//
	// Busses use device ports by name (docs/features/busses.md): the engine finds each bus channel's device channel
	// when it compiles the graph. Input busses copy their ports, output busses add to theirs in bus order; ports the
	// device doesn't have are silent, and so are device outputs no bus reaches.
	//
	// The graph runs on the audio thread and a pool of real-time workers (audio.setProcessing): by default half the
	// hardware threads, the audio thread included, and only workers that got real-time priority.
	//
	// The device comes from one of the audio backends (audio.devices, audio.setDevice). When its driver asks for a
	// reset, the engine opens it again with the same settings and restarts it if it ran (audio.reset); when it reports
	// a new latency, the engine reads it into the record offset (audio.updateLatency). A device that can't be opened
	// again, e.g. because it was unplugged, is lost: the engine goes on without it, or on the fallback device the user
	// setting audio.fallbackDevice names, and tries again until it returns.
	// The device runs at the project's sample rate where it can (docs/features/audio-devices.md). The dummy
	// device also renders offline and captures its output; its input can be one of the built-in generators.
	//
	// Audio tracks hear their input bus while they monitor it: with the monitor button, or record-enabled by the user
	// setting audio.autoMonitoring and the transport's state (docs/features/latency-and-monitoring.md).
	class AudioEngine : public audio::AudioCallback
	{
	public:
		// The user settings are the engine's; only the command thread reads them.
		AudioEngine(rt::SnapshotPublisher<RenderSnapshot>& snapshots, const settings::Store& settings,
			std::vector<std::unique_ptr<audio::Backend>> backends,
			std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends);
		~AudioEngine() override; // stops the device

		// Registers audio.devices, audio.setDevice, audio.ports, audio.setProcessing, audio.get, audio.performance,
		// audio.resetPerformance, audio.simulateOverload, audio.simulateDeviceLoss, audio.reset, audio.reconnect,
		// audio.updateLatency, audio.updatePlugins,
		// audio.controlPanel, audio.testSignal, audio.render, audio.start, audio.stop, audio.capture and
		// audio.captureInput, the transport commands transport.play, transport.stop, transport.toggle,
		// transport.record, transport.locate, transport.set, transport.exchangeLocators and transport.get, and the MIDI
		// port commands (MidiPorts). audition.start, audition.scrub and audition.stop are in audition.cpp.
		// audio.analyze, audio.compare and audio.record are in analysiscommands.cpp, midi.inject and midi.capture in
		// miditap.cpp.
		void registerCommands(Engine& engine);
		// Command thread: audition a draft in place of the normal click; nullopt restores the project settings.
		void auditionClick(std::optional<metronome::MetronomeSettings> settings);
		bool clickAuditioning() const { return m_clickAudition; }
		// project is project.get's, for names. compiled renders that project, whose JSON project then is, instead of
		// the live snapshot (track.renderInPlace's complete signal path).
		Jobs::Work mixdownWork(const Json& parameters, const Json& project, const Project* compiled = nullptr,
			std::shared_ptr<MixdownFiles> batch = {});
		// The work of mixdown.export and of an export queue's entry: a render per cycle marker or arranger chain, and
		// with the complete signal path per channel, one after the other. project is project.get's, and document a
		// copy of the live one, which the first export that needs it makes for those after it.
		Jobs::Work exportWork(const Json& settings, const Json& project, std::shared_ptr<const Project>& document,
			const std::shared_ptr<MixdownFiles>& batch = {});

		// Command thread: the user setting audio.stopAfterPunchOut, for the transport.
		void setStopAfterPunchOut(bool stop);
		// Command thread: the synchronization setup, for its user setting.
		SyncOutput& syncSetup() { return m_sync; }
		// Head tracking, for its user settings and the decoder.
		HeadTracking& headTracking() { return m_headTracking; }
		// Command thread: Ableton Link, for its user settings and tests.
		LinkSync& link() { return m_link; }
		// The user setting meter.resetOnStart.
		void setMeterResetOnStart(bool reset) { m_meterResetOnStart.store(reset, std::memory_order_relaxed); }
		// The user settings meter.measureLoudness and meter.holdOnStop.
		void setMeterLoudness(bool measure, bool holdOnStop)
		{
			m_meterMeasureLoudness.store(measure, std::memory_order_relaxed);
			m_meterHoldOnStop.store(holdOnStop, std::memory_order_relaxed);
		}
		// The user settings meter.rmsResolution and meter.rmsAes17, for the master meter.
		void setMeterRms(int milliseconds, bool aes17) { m_mainMeter.setRms(milliseconds, aes17); }
		// The one reader that reads all meters once a frame (Engine::readMeters); not the audio thread.
		void readMeters(MeterFrame& frame); // metercommands.cpp
		// Command thread: what the MIDI and instrument tracks chase when playback jumps (MidiSequencer).
		void setChase(const MidiChase& chase);
		// Command thread: plays one MIDI 1.0 message on the MIDI output port with this key (backend/out/id) now
		// (drumMap.audition, MidiPorts::playOutput). False if no such port is present.
		bool playMidiOutput(const std::string& key, const audio::MidiMessage& message)
		{
			return m_midi.playOutput(key, message);
		}
		// Command thread: the MIDI preference Reset on Stop.
		void setMidiResetOnStop(bool on) { m_midiResetOnStop.store(on, std::memory_order_relaxed); }
		// Command thread: the MIDI input port (key backend/in/id) whose control changes go to the quick controls'
		// remote control, or "" for none (#195).
		void setQuickControlRemoteInput(const std::string& key) { m_midi.setRemoteControlInput(key); }
		// Command thread: the same for the global (VST) quick controls' remote control.
		void setQuickControlGlobalRemoteInput(const std::string& key) { m_midi.setGlobalRemoteControlInput(key); }
		// Command thread: the MIDI input port whose channel messages go to the generic remote (#194), or "" for none.
		void setGenericRemoteInput(const std::string& key) { m_midi.setGenericRemoteInput(key); }
		// Command thread: the MIDI input ports whose channel messages go to the Mackie Control devices
		// (mackieControl.remoteInput, #194), in the devices' order, "" for none.
		void setMackieControlInputs(const std::vector<std::string>& keys) { m_midi.setMackieControlInputs(keys); }
		// Command thread: the same for the controller surfaces (controllerSurface.remoteInput, #193).
		void setControllerSurfaceInputs(const std::vector<std::string>& keys)
		{
			m_midi.setControllerSurfaceInputs(keys);
		}
		// Command thread: when the cue thread posts mackieControl.refresh for those devices' displays.
		void setRemoteDisplay(midi::RemoteDisplay display)
		{
			m_remoteDisplay.store(display, std::memory_order_relaxed);
		}
		// Any thread: reads the samplers' samples asked for from now on with read (SampleLoader::setRead).
		void setSampleReader(SampleLoader::Read read);
		// Any thread: stretches the samplers' warped samples asked for from now on with stretch
		// (WarpLoader::setStretch), for tests that hold one back.
		void setWarpStretcher(WarpLoader::Stretch stretch) { m_warps.setStretch(std::move(stretch)); }
		// The stretches requested from now on, which offline render jobs run with.
		WarpLoader::Stretch warpStretch() const { return m_warps.stretch(); }
		// Substitute the plugin factory for tests: for private renders and for the slots made from now on, including
		// instrument slots (#73). Set before issuing render commands.
		void setRenderPluginFactory(plugins::SlotInstances::Factory factory)
		{
			m_renderPluginFactory = factory;
			if (m_slots)
				m_slots->setFactory(std::move(factory));
		}
		// Any thread: how long an offline render waits for the samplers' samples before it logs a warning and waits
		// again (30 s), 20 rounds at most before it fails.
		void setOfflineSampleWait(std::chrono::milliseconds wait) { m_offlineSampleWait = wait; }
		// Any thread: how long an offline render waits before each block for the disk streams before it fails (30 s).
		void setOfflineStreamWait(std::chrono::milliseconds wait) { m_offlineStreamWait = wait; }
		// For tests: opens the files that tracks, auditions and private renders stream with open instead of
		// AudioFileReader::open. Call it while no command runs.
		void setOpenFile(Playback::OpenFile open);
		// Any thread: calls hook on the cue thread that a device start starts, when the thread first runs, before
		// anything else it does (Engine::setCueStartHook). The thread gets a copy: a new hook applies from the next
		// start on.
		void setCueStartHook(std::function<void()> hook);
		// Any thread: calls hook in transport.locate between its exact cue and sending it (Engine::setLocateCuedHook).
		void setLocateCuedHook(std::function<void()> hook);
		// Command thread: the next graph build runs while a block of this many frames, at most the block size, is in
		// flight on the graph from before, on the dummy device while it is stopped (Engine::renderAcrossNextGraph).
		void renderAcrossNextGraph(uint64_t frames) { m_acrossFrames = frames; }
		// For tests: how many graphs the audio engine has built so far.
		uint64_t graphBuilds() const { return m_graphBuilds.load(std::memory_order_relaxed); }
		// Command thread: blocks wait for a prefetch thread as long as it takes, and audio.render processes chains
		// ahead on threads too, as a running device does (Engine::waitForPrefetch).
		void waitForPrefetch(bool wait)
		{
			m_waitForPrefetch = wait;
			m_prefetch->setPatient(wait);
		}
		// Command thread: calls hook after every transport command ran, with that command's context and name and the
		// transport's status before and after it. The document uses it to punch running automation write passes out
		// when playback stops or jumps (reference manual p. 885).
		using TransportHook = std::function<void(
			CommandContext& context, const std::string& command, const Json& before, const Json& status)>;
		void setTransportHook(TransportHook hook) { m_transportHook = std::move(hook); }
		// Command thread: whether the transport records, or counts in to a recording.
		bool records() const
		{
			// In a cycle that punches in again the recording stays open while it is punched out.
			const TransportSettings& settings = m_transport.settings();
			return m_transport.recording() || m_transport.countingIn() || m_transport.recordingNow() ||
				(m_transport.playing() && settings.cycle && settings.punchIn);
		}
		// Command thread: the live project, which renders that play something else of it copy. Not the JSON of
		// project.get, which lacks what isn't in the file.
		void setProject(std::function<const Project&()> project) { m_project = std::move(project); }
		// Before a device starts: whether any automation plays, for the cue thread to post automation.syncValues.
		void setPlaysAutomation(std::function<bool()> plays) { m_playsAutomation = std::move(plays); }
		void setWaitsForFaderWrites(std::function<bool()> waits) { m_waitsForFaderWrites = std::move(waits); }
		FaderWritePosition faderWritePosition(ObjectId channel, const Json& transport);
		// Temporarily solos the tracks of a selection for Play Selection Solo and restores the solo state when playback
		// stops: the project document's, wired in Engine.
		using SelectionSolo = std::function<void(CommandContext& context, const std::vector<ObjectId>& tracks)>;
		void setSelectionSolo(SelectionSolo begin, std::function<void(CommandContext&)> restore)
		{
			m_selectionSoloBegin = std::move(begin);
			m_selectionSoloRestore = std::move(restore);
		}

		// Command thread, after a command changed the user settings audio.portSettings (audioPorts),
		// midi.portSettings (midiPorts) or midi.windowsMidiServices (midiBackends): emits the audio ports as
		// audio.portsChanged, and the MIDI ports follow their settings (MidiPorts::applySettings) or are listed again
		// from the backends used now (MidiPorts::backendsChanged).
		void portSettingsChanged(CommandContext& context, bool audioPorts, bool midiPorts, bool midiBackends);

		// Command thread: the transport's state that a project file keeps (#2881), and the state of a project that was
		// opened, which sync() gives the transport.
		TransportState transportState() const;
		void restoreTransport(const TransportState& state) { m_restoredTransport = state; }
		// Command thread, after the synchronization setup's settings changed (sync.set, a restart): a record that
		// waits for the timecode to lock is off when MMC master no longer waits for it.
		void syncSettingsChanged();
		// Command thread: the transport's status if sync() moved it since the last call, for another project, tempo or
		// sample rate, or its modes changed with the user settings, for the caller to announce with transport.changed;
		// else null.
		Json takeTransportMove();
		// Command thread: the start mode, return to start and the record modes follow the user settings transport.*,
		// which transport.set and transport.toggle change, so that they outlive a restart (#2881).
		void applyTransportModes();

		// Any thread but the audio thread, without waiting: the project cursor (Transport::position).
		time::Samples position() const { return m_transport.position(); }
		// The same: whether the transport plays, counts in to a recording or records (Transport::rolling).
		bool transportRunning() const { return m_transport.rolling(); }

		// Command thread: opens the device again at a new project sample rate if it supports it, and compiles a new
		// graph if the project or the automatic monitoring mode changed since the last one.
		void sync();

		// Command thread: the project's preview (reference manual pp. 132-133). renderPreview renders the main mix
		// offline for seconds seconds from start samples, or from a middle section of the project without one, on the
		// timeline also in arranger mode, and fails without a device, a stereo main mix or audio to play. previewWork
		// is the work of a job that renders it in real time through the external effects and instruments on the way, or
		// empty without any: it returns the path of its file, which goes with the work; project is the project's JSON.
		// With waiting the command thread runs it, so the device has to play by its own clock. playPreview
		// plays samples at sampleRate, named as file, on the device's first two outputs, replacing what played;
		// stopPreview stops it; previewPlaying and previewFile say whether one plays and which. The preview belongs to
		// the hub, not to the open project.
		PreviewAudio renderPreview(double seconds, std::optional<time::Samples> start);
		Jobs::Work previewWork(double seconds, std::optional<time::Samples> start, const Json& project, bool waiting);
		void playPreview(std::vector<float> samples, int channels, double sampleRate, std::string file);
		void stopPreview();
		bool previewPlaying() const { return m_preview.playing(); }
		const std::string& previewFile() const { return m_preview.file(); }

		// Command thread, before a device is open: what runs the plugins of the open extension editors (#185).
		void setExtensionPreview(std::shared_ptr<ExtensionPreview> preview) { m_extensions = std::move(preview); }

		// Command thread: the status of a slot's plugin, as the plugin.* commands report it.
		std::string slotStatus(ObjectId slot) const;
		// Command thread: the slot plugin's own text for a parameter value, or the value a text names; nullopt when
		// the plugin has no such conversion or no plugin is made for the slot.
		plugins::ParameterText slotParameterValueToText(ObjectId slot, uint32_t parameter, double value) const;
		plugins::ParameterNumber slotParameterTextToValue(
			ObjectId slot, uint32_t parameter, const std::string& text) const;
		// Command thread: the slot plugin's audio output ports, empty while it isn't made.
		std::vector<plugin::AudioPortInfo> slotOutputs(ObjectId slot) const;
		std::vector<plugin::AudioPortInfo> slotSideChainInputs(ObjectId slot) const;
		// Command thread: the slot plugin's remote control pages, empty for no plugin or without the extension.
		std::vector<plugin::RemoteControlsPage> slotRemoteControls(ObjectId slot) const;
		// Command thread: the key switches of the preset the slot's plugin has loaded, asked now; empty while the slot
		// doesn't run this plugin or without the extension.
		std::vector<plugin::KeySwitch> slotKeySwitches(ObjectId slot, const std::string& plugin) const;
		// Command thread: the note expressions of a note input port and channel of the slot's plugin, asked now;
		// empty while the slot doesn't run this plugin or without the NoteExpressions extension (#1516).
		std::vector<plugin::NoteExpressionInfo> slotNoteExpressions(
			ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel) const;
		// Command thread: a plugin's cached preset list, and whether discovery is still running. The first request
		// starts a background job.
		struct PluginPresetList
		{
			std::vector<plugin::PresetInfo> presets;
			bool pending = false;
		};
		PluginPresetList pluginPresets(const std::string& plugin);
		// Command thread: starts loading on the slot's current plugin instance on the plugin job thread.
		plugins::SlotInstances::PendingLoad loadSlot(ObjectId slot, std::function<bool(plugins::PluginSlot&)> action);
		// Command thread: starts saving the slot's plugin state on the plugin job thread.
		plugins::SlotInstances::PendingSave saveSlotState(
			ObjectId slot, plugin::StateContext context, const std::map<uint32_t, double>& own = {});
		// Command thread: starts fetching what the hosted plugins of these slots, or of all, hold now (#2937).
		plugins::SlotInstances::PendingStates saveSlotStates(const std::optional<std::vector<ObjectId>>& slots) const;
		// Called on the command thread when a slot's plugin marked its state as changed.
		void setPluginStateChanged(std::function<void()> changed) { m_pluginStateChanged = std::move(changed); }
		// Command thread: starts opening, closing, showing, hiding or resizing the slot's plugin editor on the plugin
		// job thread.
		plugins::SlotInstances::PendingEditor openSlotEditor(
			ObjectId slot, bool floating, double scale, bool allowWindowResize);
		// Command thread: starts giving the open editors of the slots with this plugin another scale on the plugin job
		// thread.
		void setSlotEditorScale(const std::string& plugin, double scale);
		plugins::SlotInstances::PendingEditor closeSlotEditor(ObjectId slot);
		plugins::SlotInstances::PendingEditor setSlotEditorShown(ObjectId slot, bool shown);
		plugins::SlotInstances::PendingEditor resizeSlotEditor(ObjectId slot, uint32_t width, uint32_t height);
		// Command thread: starts taking a picture of the slot's plugin editor on the plugin job thread.
		std::future<plugins::SlotInstances::EditorCapture> captureSlotEditor(ObjectId slot) const;
		// Command thread: empties the latch buffer of a MIDI or instrument channel (MidiSequencer::resetLatchBuffer).
		void resetLatchBuffer(ObjectId channel);
		// Command thread: identifies the slot's current plugin instance.
		uint64_t slotGeneration(ObjectId slot) const;
		// Command thread: the editor changes since the last call, e.g. a plugin that closed, resized, hid or showed its
		// editor, or a slot whose plugin was removed, replaced, failed or reloaded.
		std::vector<plugins::SlotInstances::EditorEvent> takeSlotEditorEvents();
		// Command thread: the plugin menu's view of the project, and what its entries do.
		void setSlotHostMenuData(std::shared_ptr<const plugins::hostmenu::Snapshot> snapshot);
		void setSlotHostMenuAction(std::function<void(uint64_t slot, uint32_t parameter, uint32_t action)> action);
		// Command thread: the menu events since the last call, e.g. a popup that a plugin asked for or one that closed.
		std::vector<plugins::SlotInstances::HostMenuEvent> takeSlotHostMenuEvents();
		// Command thread: tells the slot's plugin that its popup closed, chosen with that action of the plugin's or
		// not.
		void slotHostMenuClosed(ObjectId slot, uint32_t popup, bool chosen, uint32_t action);
		// Command thread: the slot's plugin has this state now, so it needn't be made again.
		void adoptSlotState(ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> state);
		// Gives a slot's plugin the state back that it had before the last load. Only on the command thread.
		void restoreSlotState(ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> before);
		// Command thread: what the channel.latency command reports for a slot's plugin: its latency in samples and
		// whether latency constraining turned it off (off) or switched it to its low-latency mode (lowLatency).
		Json slotLatency(ObjectId slot) const;
		// Command thread: the load of the slot's plugin and its peak since the last reset, for plugin.performance; none
		// while the graph has no such plugin or latency constraining turned it off.
		std::optional<Json> slotLoad(ObjectId slot) const;
		// Command thread: a scan found plugins that were not known, starts or is done; makes those that slots wait for,
		// or announces that they are loading again or weren't found.
		void pluginsFound();
		// Command thread: the plugins of the slots that couldn't be loaded, as plugin.problems reports them but for the
		// names, and whether the engine tried all plugins (settled).
		Json pluginProblems();
		// Command thread: describes a slot for the plugin.changed that audio.updatePlugins and the device commands emit
		// when the status of its plugin changed (ProjectModel::describeSlot).
		void setSlotDescriber(std::function<Json(ObjectId slot)> describe) { m_describeSlot = std::move(describe); }
		// Command thread: where a recording that starts writes, in which format, and which tracks it records, from
		// the project; the audio engine adds the device inputs of each track's input bus and the transport's audio
		// record mode (docs/features/recording.md).
		void setRecordSetup(std::function<RecordSetup()> setup) { m_describeRecording = std::move(setup); }
		// Command thread: where the peaks of recordings in progress go (Recorder::setPeakCache).
		void setPeakCache(peaks::PeakCache* peaks) { m_recorder.setPeakCache(peaks); }
		// Command thread: the recording in progress, for recording.get.
		Json recordingState() const;
		// Command thread, once the transport no longer records: waits until the recording's input has come in and the
		// recorder has posted its recording.add, or false if that takes too long.
		bool finishRecording();

		// Command thread: the controller data that record-enabled tracks that write automation received from their
		// MIDI input since the last call, oldest first (reference manual pp. 1183-1185). The audio thread queues it
		// lock-free, and the cue thread asks the command thread to write it onto the automation tracks
		// (automation.writeInput).
		std::vector<ControllerAutomationInput> takeControllerAutomationInput();
		// Command thread or cue thread: the parameter changes the slots' plugins made themselves since the last call,
		// automation.pluginChanges parameter objects, one per slot for each of the first gesture sessions and the rest
		// in the last one, each parameter's changes in the order they happened. The command thread drains it before a
		// stop or jump punches the write passes out, so changes that played just before join the pass that command ends
		// (#70).
		std::vector<Json> takePluginChanges();

		// Audio thread.
		void process(const audio::DeviceBlock& block) noexcept override;

	private:
		// The user settings audio.listenDim and audio.listenLevel, as linear gains.
		struct ListenGains
		{
			float dim = 0.0f;
			float level = 1.0f;

			bool operator==(const ListenGains& other) const { return dim == other.dim && level == other.level; }
			bool operator!=(const ListenGains& other) const { return !(*this == other); }
		};

		// Where a bus node meets the device.
		struct BusLink
		{
			int node = 0;
			std::vector<int> ports;          // the device channel each channel of the bus uses, or -1
			bool mainMix = false;            // all active hardware destinations of the main mix follow Listen dim
			std::vector<float> monitorGains; // main-mix-format monitoring audio to this hardware slot's format
			// While lanes play the bus's direct routing switches: how far this slot's is on in the block, frame by
			// frame, in the control's channel (BusStrip::tapSwitches).
			std::shared_ptr<PreFaderTap> switches;
			int control = 0;
		};

		// A channel of the audio the graph feeds a track's input, which the recorder records (Recorder::g_graphChannels
		// of them, after the device's inputs).
		struct GraphFeed
		{
			int node = -1; // -1: silence
			int channel = 0;
		};

		// A track's input that the graph feeds (reference manual pp. 472-473): the channel or output bus it records.
		struct RecordSource
		{
			ObjectId channel = 0;     // the channel of the track that records it, 0 if none is armed any longer
			ObjectId source = 0;      // the channel or bus whose audio it records
			int node = -1;            // its node, or -1 once it is gone
			int base = -1;            // the first of Recorder::g_graphChannels it takes, or -1 if there was no room
			int channels = 0;         // how many of them it takes
			bool deviceInput = false; // input bus feeds already arrived through the device latency
		};

		// The notes of a MIDI track that left an instrument track, for the audio thread to end
		// (InstrumentChannel::releaseNotesOf).
		struct Release
		{
			std::shared_ptr<InstrumentChannel> channel;
			std::shared_ptr<MidiSequencer> departed; // or a MIDI send of another track that played there:
			std::shared_ptr<MidiSendTap> departedSend;
			std::shared_ptr<metronome::Metronome> departedClick;    // or the MIDI click
			std::vector<std::shared_ptr<MidiSequencer>> staying;    // the MIDI tracks still routed to the instrument
			std::vector<std::shared_ptr<MidiSendTap>> stayingSends; // the other tracks' MIDI sends still playing there
			// The notes that arrived from the staying tracks, in their order (InstrumentChannel::PassedNotes).
			std::vector<InstrumentChannel::PassedNotes> passed;
			std::shared_ptr<SoundTap> departedSound;              // or a drum sound that played there and goes
			std::vector<std::shared_ptr<SoundTap>> stayingSounds; // the drum sounds still playing there
			InstrumentChannel::PassedNotes delivered = nullptr;   // notes delivered by the departing MIDI route
		};

		// What the audio thread runs: the graph and its links to the device, and the releases to do before its first
		// block, then each sequencer's instrument channel (MidiSequencer::playOn). A program carries the releases of
		// the programs before it until the audio thread started one of them, as it may skip programs that follow each
		// other quickly.
		// A MIDI channel or the MIDI click on a MIDI output port (Program::midiOutputs, Program::portReleases).
		struct PortOutput
		{
			int node = -1; // the channel's or the MIDI click's graph node; -1 for a release
			int slot = 0;
			std::shared_ptr<MidiPorts::HeldNotes> held;
			// For the port of some of a MIDI track's drum sounds: what its strip took out for them, and their output
			// index.
			std::shared_ptr<const SoundPortEvents> sounds;
			uint32_t output = 0;
			bool send = false;                    // sends and the click end only notes they started on this port
			std::shared_ptr<midi::MpeOutput> mpe; // the slot's MPE zone
		};

		// What the outputs of a port leave there (ControlReset): the port's, across graphs, the sequencers that play
		// to it, whose MIDI input may hold a pedal, and which of Program::midiOutputs are its. A program has it for
		// every slot, by slot, also without outputs: a port that nothing plays to any more still gets its MPE zone's
		// setup and the note-offs that had no room before.
		struct PortControls
		{
			int slot = 0;
			std::shared_ptr<ControlReset> reset;
			std::vector<std::shared_ptr<MidiSequencer>> sources;
			std::shared_ptr<midi::MpeOutput> mpe; // the slot's MPE zone
			// The audio thread's: what its outputs and the resets play into the zone in a block.
			std::shared_ptr<std::vector<midi::MpeOutput::Source>> mpeSources;
			std::vector<size_t> outputs;
		};

		struct Program
		{
			Program(const graph::GraphDesc& desc, double sampleRate, uint32_t maxFrames,
				const graph::CompiledGraph* previous)
				: graph(desc, sampleRate, maxFrames, previous)
			{
			}

			graph::CompiledGraph graph;
			std::map<ObjectId, uint32_t> faderDelays;
			std::vector<BusLink> inputs;
			std::vector<BusLink> outputs;
			std::vector<ExternalEffect*> externalSlots; // the external effects in the graph's slots, in node order
			std::vector<ExternalInstrument*> externalInstruments; // the external instruments the tracks play
			time::TempoMap tempo{120.0};                  // the project's, for the tempo in each transport block
			time::SignatureMap signatures;                // the project's, for Ableton Link's bars
			std::shared_ptr<const ArrangerPlan> arranger; // what arranger mode plays
			double sampleRate = 48000.0;                  // the project's: transport positions are in its samples
			time::FrameRate frameRate = time::g_fps25;    // the project's, and its start time, for MIDI timecode
			double startTime = 0.0;
			uint64_t generation = 0; // counts up from 1
			std::vector<Release> releases;
			MidiTap::Sequencers sequencers;     // of the MIDI and instrument channels, for midi.inject
			std::vector<uint64_t> destinations; // per sequencer, where it plays (MidiSequencer::playOn)
			// Per sequencer, 1 if it plays all MIDI inputs (MidiTap::thru), 2 + n if it plays the port ports[n] (#641).
			std::vector<uint8_t> thru;
			std::array<uint64_t, PortInputs::g_max> ports{}; // the single ports that sequencers play (PortInputs)
			// Per chord pads player, per sequencer: 1 if it plays that player's notes (#1089).
			std::array<std::vector<uint8_t>, ChordPadKeys::g_maxPlayers> padThru;
			ChordPadKeys chordPadKeys; // what MIDI inputs' notes on the chord pads' remote keys play
			// Per sequencer, the track whose MIDI input's controllers go to an automation track while it records and
			// writes automation, and which controllers (CC Automation Setup, reference manual p. 1184).
			struct ControllerInput
			{
				ObjectId track = 0;
				std::bitset<128> controllers;
				bool latencyCompensation = false;
			};
			std::vector<ControllerInput> controllerInput;
			MidiTap::Instruments instruments;
			// Channels whose chains run ahead on the prefetch threads (#3209): the audio thread must not touch their
			// sequencers or instruments, which the prefetch threads process.
			std::set<ObjectId> aheadChannels;
			// The sequencers the audio thread may read after the graph for MIDI recording: those of tracks that
			// don't run ahead, as only they can record input; the same for midi.capture, with each instrument's
			// played events, from its prefetched chain or its own buffer.
			MidiTap::Sequencers recordingSequencers;
			MidiTap::Played capturedInstruments;
			std::vector<std::shared_ptr<ChannelState>> midiStates;  // the strips' held notes and deferred controllers
			std::vector<std::shared_ptr<MidiSendTap>> midiSendTaps; // instrument sends' held notes
			std::vector<std::shared_ptr<SoundTap>> soundTaps;       // drum sounds' held notes on other instruments
			// The MIDI channels that play to a MIDI output port: their node, the port's slot and the notes they hold
			// there (MidiPorts::send), in the order of the channels.
			std::vector<PortOutput> midiOutputs;
			std::vector<PortControls> portControls;
			// The channels that left a port, whose notes there end before the first block (MidiPorts::release).
			std::vector<PortOutput> portReleases;
			std::vector<int> mainPorts; // the first active main-mix hardware slot, for metering
			int mainNode = -1;          // the main mix's bus, or -1, which an export's private engine meters
			std::vector<float> monitorBuffer;
			std::vector<float*> monitorAudio;
			std::vector<int> monitorPorts;     // consecutive channels in monitorAudio, in the main bus's format
			std::vector<float> auditionBuffer; // auditions and previews, in the main bus's format
			std::vector<float*> auditionAudio;
			int mainOutput = -1;     // the main mix's index in outputs, or -1
			bool stereoMain = false; // the main mix is a stereo output bus, the only one the test signal plays on
			int listenNode = -1;     // the listen bus (graph::NodeKind::ListenBus), or -1
			bool listening = false;  // a channel listens; the listen bus may also have channels gliding out
			ListenGains listen;
			std::unique_ptr<const ControlRoomRouting> controlRoom; // while the control room is enabled
			bool metersMix = false; // the control room plays the main mix or its ports: meter its node, not mainPorts
			// The audio the graph feeds the tracks that record a channel or an output bus, per slot of the recorder's
			// graph channels (Recorder::g_graphChannels), which the audio thread hands it every block.
			std::vector<GraphFeed> recordSources;
			std::bitset<g_graphChannels> recordInputs;
			// The path latency of each graph feed, to read it at the right frame when recordings follow the graph's
			// latency (#71), an input bus's own on a device-input feed; zero while adjustRecordLatency is off.
			std::array<uint32_t, g_graphChannels> recordLatencies{};
			// The longest latency among the input busses of all audio tracks, record-enabled or not, so that arming
			// doesn't move a running recording; zero while adjustRecordLatency is off (Recorder::process).
			uint32_t recordInputDelay = 0;
		};

		// A channel that left a port, waiting for the audio thread to start a program that releases its notes there.
		struct PendingPortRelease
		{
			std::tuple<ObjectId, size_t, int> channelAndSlot; // channel, 0 for its output or 1 + send, port slot
			std::shared_ptr<MidiPorts::HeldNotes> held;
			uint64_t generation = 0; // the first program that has it
		};

		// A release waiting for the audio thread to start a program that has it.
		struct PendingRelease
		{
			ObjectId instrument = 0; // the instrument channel
			ObjectId source = 0;     // the MIDI channel that left it
			std::shared_ptr<InstrumentChannel> channel;
			std::shared_ptr<MidiSequencer> departed;
			std::shared_ptr<MidiSendTap> departedSend;           // or the MIDI send of source's channel that left it
			std::shared_ptr<metronome::Metronome> departedClick; // or the MIDI click, which left it
			size_t sendSlot = 0;
			uint64_t generation = 0;                 // the first program that has it
			std::shared_ptr<SoundTap> departedSound; // or the drum sound of source's channel that left it
			uint32_t soundOutput = 0;                // the sound output the departed drum sound played on
			InstrumentChannel::PassedNotes delivered =
				nullptr; // shared with the last graph that has the departing route
		};

		// One of an export's renders: mixdownWork's parameters, what its files' results name their range with, and what
		// it plays instead of the live project: an arranger chain, or a channel's complete signal path, or 0.
		struct MixdownRender
		{
			Json request;
			Json range;
			ObjectId chain = 0;
			ObjectId alone = 0;
			bool masterFx = false;
		};
		// document is the live project's copy (copyFor in mixdown.cpp), or null for settings that don't need it.
		std::vector<MixdownRender> mixdownRenders(
			const Json& settings, const Json& project, const Project* document) const;
		struct MixdownStart;
		// Command thread: checks a render's parameters against the live engine and returns them with the defaults and
		// what the file's chunks take from the project.
		Json mixdownRequest(const Json& parameters, const Json& project) const;
		// Command thread: takes what renders of the channels in snapshot need from the live engine.
		std::shared_ptr<const MixdownStart> mixdownStart(
			const RenderSnapshot& snapshot, const Json& request, const Json& project);
		// The job's thread: renders snapshot with a private engine into the files that request asks for.
		static Json renderMixdown(const MixdownStart& start, const Json& request, RenderSnapshot snapshot,
			MixdownFiles* batch, JobContext& job);
		// The files that exist already where the renders would write theirs.
		std::vector<std::string> takenFiles(const std::vector<MixdownRender>& renders) const;
		// What an export with settings does with its files once they are written (After Export): on the job's thread,
		// given its result, to which it adds what it made. Checks settings.
		static std::function<void(JobContext& job, Json& result)> afterExport(
			const Json& settings, const Json& project, CommandContext& context);
		// started is called before the block that the range starts in, after what plays before the range.
		Json mixdown(const Json& parameters, const Json& project, JobContext* job, MixdownFiles* batch = nullptr,
			const std::function<void()>& started = {});
		void rebuild(bool takeOverDelayLines = true);
		// audio.setDevice with these parameters: opens the device, starts it if asked or if the one it replaces ran,
		// falls back to the backend's default device (audio.fallbackDevice default) or the dummy device and saves the
		// choice as the user's if asked (start, fallBackToDummy, remember). dummy: what the dummy device opens with if
		// it falls back to it, by default without capture memory at the sample rate and block size asked for. With
		// retry, a device that can't be opened or started is tried once more before falling back. announceFallback:
		// emits audio.fallback when a fallback plays instead.
		void replaceDevice(CommandContext& context, Json parameters, const Json& dummy = nullptr, bool retry = false,
			bool announceFallback = false);
		// keepMeasurement: a reset, which keeps the loudness measurement if the sample rate stays.
		void setDevice(const Json& parameters, bool keepMeasurement = false);
		void openDummy(const Json& parameters);
		void closeDevice();
		// audio.reset; a device that can't be opened is lost, and so is one that ran and doesn't start again, unless
		// loseIfStartFails is false: then it stays open and stopped and the start's DeviceError is thrown. While a
		// device is lost, opens it instead of the fallback that plays. True if the status changed.
		bool reset(bool loseIfStartFails = true);
		// Ends recording while no device runs, as the one that recorded or its input is gone: it would go on from
		// another input, or as silence, over what is there (#2952).
		void endRecording();
		// audio.reconnect: while a fallback plays, only once the lost device is listed as available again, so that
		// tries don't interrupt the fallback, or every g_uncertainReconnectInterval while it is listed as unavailable
		// by a backend that doesn't know whether it is there. A listed device that still fails is tried less often,
		// up to every g_uncertainReconnectInterval, until the backend's list changes (#467). None while the fallback
		// records, waits to, counts in or will punch in, or while recorded input is still on its way (#3019). True if
		// the status changed.
		bool reconnect();
		// Whether the lost device is available again, as far as its backend's device list says: Maybe if it is listed
		// as unavailable by a backend whose list doesn't say whether it is there (Backend::listsPresence).
		enum class Listed : uint8_t
		{
			No,
			Yes,
			Maybe,
		};
		// listing: what the list says, to notice when it changes.
		Listed lostDeviceListed(Json& listing) const;
		// Opens the fallback device for the lost device (audio.fallbackDevice) and starts it if the lost one ran.
		// input: the inputIdentity of the fallback that played until now, if one did; opening another one ends
		// recording.
		void failOver(const std::optional<std::string>& input);
		// Tells the open device from another one, also from one with the same id but another input or none.
		std::string deviceIdentity() const;
		// Tells the open device's input from another device's: a recording goes on across a reset only if it stays the
		// same (#2952).
		std::string inputIdentity() const;
		// Starts trying to open the lost device again, every g_reconnectInterval, with audio.reconnect: one try at a
		// time, so that tries don't queue up behind a long command and reset the device again once it is back.
		void waitForDevice();
		// Opens the device again with the parameters, and starts it again if it was running.
		void reopen(const Json& parameters, bool running);
		void set(const Json& changes); // audio.set
		int64_t recordOffset() const;  // from the device's latency, the record shift and the main mix's path latency
		bool updateLatency(const Json& parameters); // audio.updateLatency; true if anything changed
		// The MIDI channels of the program that play to MIDI output ports, and the releases of those that left one.
		void attachPorts(const RenderSnapshot& snapshot, Program& program, uint64_t generation);
		// Audio thread, after the graph: what it played to the MIDI output ports, with the pedals, modulation and
		// pitch bend that a jump or a stop leaves stuck there put back to rest (ControlReset).
		// hardware: the render that has its MIDI ports now, or null.
		void sendToPorts(const Program& program, const graph::TransportBlock& transport, HostTime portTime,
			double sampleRate, const HardwareRender* hardware) noexcept;
		std::string midiOutputPort(const RenderChannel& channel) const;
		// Command thread: the stable event output index of a drum sound's output (RenderChannel::soundOutputs): a
		// MIDI output port's slot plus one, or g_instrumentOutputBase plus an instrument output's index, which the
		// keys keep for good.
		uint32_t soundOutputId(const std::string& output);
		Json devices() const;
		Json ports() const;                                    // audio.ports
		Json setPort(Engine& engine, CommandContext& context); // audio.setPort
		// Where the user setting audio.portSettings keeps a port of the device: its backend, device id, direction and
		// name.
		std::string portKey(bool input, const std::string& name) const;
		void setProcessing(const Json& parameters);
		// Workers for the device's format and the processing settings, as many as get real-time priority. Throws
		// std::system_error if threads can't be started; the fallback processes on the audio thread only.
		void startWorkers();
		void startWorkersOrFallBack();
		size_t plannedThreads() const; // the setting, at most one per hardware thread
		static size_t defaultThreads();
		Json processingStatus() const;
		Json status() const;
		Json performance();
		Json performance(uint64_t deviceOverloads); // with what the device's overloads() returned
		Json resetPerformance();
		// Command thread, while no block runs: the next measurement starts from nothing.
		void clearPerformance();
		// Command thread: the disk's dropouts and the plugins' peaks, which the meter doesn't have, start over.
		void resetSideMeasurements();
		void publishPerformance(const PerformanceData& data);
		Json performanceHistory(const Json& parameters) const;
		audio::DummyDevice& requireDummy();
		void registerTransportCommands(Engine& engine);
		void registerArrangerCommands(Engine& engine); // arranger.goToStep and arranger.trigger (#167)
		// Arranger playback: makes state the one playing, from the start of its step or event, or while playing with a
		// jump mode lets it take over at the next jump point. Returns whether it applied at once (while stopped or
		// with the jump mode none), not queued for a jump point.
		bool arrange(const ArrangerState& state);
		void registerAnalysisCommands(Engine& engine);    // analysiscommands.cpp
		void registerMeterCommands(Engine& engine);       // metercommands.cpp
		void registerMixdownCommands(Engine& engine);     // mixdown.cpp
		void registerVideoExportCommands(Engine& engine); // videoexport.cpp (#198)
		void registerQueueCommands(Engine& engine);       // exportqueue.cpp
		void registerAdmCommands(Engine& engine);         // admexport.cpp
		// adm.export's work: exportWork's renders of the bed and the objects, then one file of them.
		Jobs::Work admWork(const Json& parameters, const Json& project);
		void registerMidiTapCommands(Engine& engine);  // miditap.cpp
		void registerAuditionCommands(Engine& engine); // audition.cpp
		// Any thread but the audio thread: has the command thread end an audition whose end the audio thread reached
		// (audition.update), once per audition.
		void postAuditionEnd();
		void setTransport(const Json& parameters);
		Json setSelection(const Json& parameters);
		Json playProjectRange(const std::string& action, CommandContext& context);
		void locate(const Json& parameters);
		void sent(bool accepted);                              // after a transport request
		bool syncTransport(CommandContext* context = nullptr); // Transport::sync; whether anything changed
		// Returns linkStart's time. Renders play with it too, so it leaves the peers alone.
		HostTime play(time::Samples from = -1, time::Samples stopAt = -1);
		// As the user or a peer asked: Ableton Link's peers start and stop too.
		void startPlayback(time::Samples from = -1, time::Samples stopAt = -1);
		void stop();
		// Off punches out; on while a recording runs starts it again with the record mode Re-Record.
		void record(bool on);
		// Command thread: throws the CommandError that refuses an MMC command the machine control output didn't
		// take, naming the output.
		void refuseMmcSend(const std::string& command) const;
		// Where a recording from stop starts by the setting recordStart, or -1 for where playback would.
		time::Samples recordFrom() const;
		// When playback sent now has to start for Ableton Link's peers (LinkSync::startAt), from position, after a
		// count-in that lasts counted; 0 for at once.
		HostTime linkStart(time::Samples position, HostTime counted = 0) const;
		// Records from stop, from from or where play would start, or starts the count-in again. Returns when playback
		// starts, 0 for at once.
		HostTime sendRecord(const graph::CountIn& countIn, time::Samples from = -1);
		// Cues where a recording from stop starts playback, less the pre-roll before from or where play would start,
		// and returns its count-in (length 0 for none).
		graph::CountIn cueCountIn(time::Samples from = -1);
		// The count-in of a recording whose playback starts at first, with the pre-roll before from (length 0 for
		// none).
		graph::CountIn countInAt(time::Samples first, time::Samples from = -1) const;
		// The count-in again from where playback now starts, for one that runs: the cue thread cues there.
		void restartCountIn();
		// New transport settings; a count-in that runs starts again if they move where playback starts.
		void setTransportSettings(const TransportSettings& settings);
		// The count-in before a recording from stop, as the metronome's settings have it, or length 0 for none: it ends
		// where playback starts (start, the pre-roll's start), in the signature and tempo where recording starts.
		graph::CountIn countInFrom(time::Samples start, time::Samples recordStart) const;
		Json transportStatus() const;
		// Keeps the transport's positions at their musical places in a new tempo map or sample rate (Transport::retime)
		// that the program of that generation brings to the audio thread, or none for 0.
		void retimeTransport(uint64_t program);
		// Gives the transport the state of a project that was opened (restoreTransport).
		void placeTransport(const TransportState& state);
		// Keeps the modes that transport.set or transport.toggle changed in the user settings.
		void rememberTransportModes(CommandContext& context);
		Json arrangerStatus() const; // transport.get's arranger: step, repeat and the event playing
		time::Samples projectEnd() const;
		// Command thread, while the device stands: processes frames frames offline, as fast as possible, calling
		// rendered after each block with its frames. The dummy device renders them; any other device's blocks are
		// processed here, with silent inputs.
		void render(uint64_t frames, const std::function<void(uint32_t)>& rendered = {});
		void cue(time::Samples position, bool playing, time::Samples window, bool wait, time::Samples enter = -1,
			time::Samples playsOn = -1, bool starting = false, bool timecode = false);
		// Command thread, before it cues a start from stop exactly, a play or a recording, and sends the request:
		// from then on, until the audio thread has applied that request, the cue thread cues there too, as for a
		// playing transport that starts there, and not where the cursor is.
		void cueStart(time::Samples start, time::Samples enter);
		// Command thread, before a locate cues its position exactly, and with -1 if that cue fails: until the locate is
		// sent (sent()), the cue thread cues as the locate does, at its position and keeping the voices that the
		// transport plays on from, rather than for the old position, which could take the voices the locate cued
		// (#1136).
		void cueLocate(time::Samples position);
		// Command thread, for an exact cue while the device runs: where the audio thread plays on from meanwhile
		// (CueState::playsOn), as the cue thread reads it. Before cueStart, which takes the transport for playing.
		time::Samples playsOn();
		void startCueing();
		void stopCueing();
		// What the chord pads' remote keys did since the last call, as chordPads.remoteInput takes it; null for
		// nothing. Only one thread at a time: the cue thread, or the command thread while it doesn't run.
		Json padEvents();
		// What the remote control inputs received since the last call: the control changes of the quick controls'
		// inputs, as quickControl.remoteInput takes them, and the channel messages of the generic remote's input
		// (#194), as genericRemote.remoteInput takes them, and of the Mackie Control devices' inputs, as
		// mackieControl.remoteInput takes them; null for none. Only one thread at a time, like padEvents.
		struct RemoteEvents
		{
			Json controlChanges;
			Json messages;
			Json mackie;
			Json surfaces; // of the controller surfaces' inputs, as controllerSurface.remoteInput takes them
		};
		RemoteEvents remoteControlEvents();
		// [cue thread] Has the command thread apply what the slots' plugins changed themselves
		// (automation.takePluginChanges), unless it is still to do so: a plugin that changes faster than the command
		// thread applies it can't fill its queue (#3172). The changes wait here and not in the queue, so that a stop or
		// jump queued before finds them.
		void postPluginChanges();
		// Moves what the audio thread queued to m_waitingChanges. Under m_pluginChangesMutex.
		void collectPluginChanges();
		void startDevice();
		void stopDevice();
		void prepareRecorder(); // for the device, while it stands; ends a recording
		// Gives MIDI and instrument channels their sequencers and instruments, and notes the MIDI tracks that left an
		// instrument track for the program of the generation.
		void attachMidi(const RenderSnapshot& snapshot, graph::GraphDesc& desc, uint64_t generation);
		// Hands the samples the sample loader read to the samplers that wait for them, and lets go of the others;
		// returns the files that samplers still wait for.
		std::set<std::string> updateSamples();
		// Hands the samplers the time-stretched samples that are ready, keeps the others playing their sample before,
		// and lets go of the stretches that nothing waits for any more (#1122).
		void updateWarps();
		// Whether a sampler still waits for its sample's stretch (#1122).
		bool warpsPending() const;
		// A render job's private engine: opens its audio files with open on threads of their own, so that the job can
		// be cancelled, and fails as when a read hangs (setOfflineStreamWait), while a disk doesn't answer (#3195).
		void openInRenderJob(Playback::OpenFile open);
		// Runs work, which may hang on a disk, on a thread of its own and waits for it as openInRenderJob says: false
		// if it takes too long. The thread then ends by itself, so work mustn't refer to anything that may go.
		bool waitForDisk(std::function<void()> work);
		// A render job's private engine: notes which of the files it plays are missing before it starts. It plays them
		// as silence and names them in the job's result.
		void findMissingFiles();
		// After a block of an offline render: fails it if the block has silence where an audio file couldn't be opened
		// or read, or ended early, unless the file was missing from the start.
		void requirePlayed();
		// Waits until the sample loader has read every file the samplers wait for, at most timeout, and hands them
		// over (updateSamples); returns the files not read in time.
		std::set<std::string> waitForSamples(std::chrono::milliseconds timeout);
		// Sample loader thread, and the warp loader's: have the command thread hand over what is ready.
		void postSampleUpdate();
		void postWarpUpdate();
		// The releases for a new program: those pending that the audio thread hasn't done yet.
		std::vector<Release> releases(const graph::CompiledGraph& graph);
		// A send's node that glides out of the destination the send left: its gain slot (ChannelState::sends).
		struct GoingSend
		{
			graph::FadingSend node;
			size_t number = 0;
			size_t slot = 0;
		};
		// The sends that went or moved to another destination since the last graph and are still above 0 there. When
		// both of a send's gains glide out while it has a new destination, the quieter one stops at once.
		std::vector<GoingSend> goingSends(const RenderSnapshot& snapshot) const;
		// Puts every channel's processor into a channel strip with the channel's fader and automation, and the
		// plugins of its slots into slot strips that get their automation; after attachSlots.
		void attachStrips(const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::vector<GoingSend>& going);
		// Tells the strips how late the audio is where their automation applies (AutomationDelays), from the path
		// latencies of the graph compiled from desc (#71); before it plays.
		void delayAutomation(const RenderSnapshot& snapshot, const graph::GraphDesc& desc, Program& program) const;
		void followFaderWrites(const graph::TransportBlock& transport) noexcept;
		// Adds the metronome's node, always, with its audio and MIDI routing, and compiles what it plays
		// when that changed.
		int attachMetronome(const RenderSnapshot& snapshot, graph::GraphDesc& desc, uint64_t generation);
		const metronome::MetronomeSettings& clickSettings(const RenderSnapshot& snapshot) const;
		void configureClick(const RenderSnapshot& snapshot);
		// Brings the slots' plugins in line with the snapshot and gives the slot nodes those that are ready. Instrument
		// slots (#73) are made here too, before attachMidi takes their processors.
		void attachSlots(const RenderSnapshot& snapshot, graph::GraphDesc& desc);
		// Makes the plugins of instrument slots that only a host process can run (#73): an id the plugin manager knows
		// gets its file and vendor, another is passed to the host by id.
		// patient: the plugins' blocks wait as long as offline ones, for a real-time export (#2430).
		plugins::SlotInstances::RemoteFactory remoteFactory(bool patient = false);
		// Emits plugin.changed for the slots whose plugin's status changed since the last call, e.g. to or from
		// noDevice when the device closed or opened. Without a context, as for a failed command, every client gets it
		// at once.
		void announceSlots(CommandContext* context);
		// Emits plugin.sideChainInputsChanged if the slots' plugins with several side-chain inputs aren't those of the
		// last call, or have others (#74). announceSlots calls it.
		void announceSideChainInputs(CommandContext* context);
		// Emits plugin.problemsChanged if other plugins couldn't be loaded than at the last call, or if the engine has
		// tried all plugins now. announceSlots calls it.
		void announceProblems(CommandContext* context);
		// External effects (#1867, externaleffects.cpp).
		void registerExternalEffectCommands(Engine& engine);
		Json externalEffects() const; // externalEffect.list
		// External instruments (#1867, externalinstruments.cpp).
		void registerExternalInstrumentCommands(Engine& engine);
		Json externalInstruments() const; // externalInstrument.list
		// The open device's input and output latency, in frames.
		uint32_t deviceRoundTrip() const;
		// How the slot plugin's external effect meets the open device; none for another plugin, for an effect that
		// isn't set up, or in a private render that doesn't play through the hardware (m_hardware).
		std::shared_ptr<const ExternalEffectSetup> externalSetup(const std::string& plugin) const;
		// The same for an external instrument: its return channels and latency; none for another plugin, for one that
		// isn't set up, or in a private render that doesn't play through the hardware (m_hardware).
		std::shared_ptr<const ExternalInstrumentSetup> externalInstrumentSetup(const std::string& plugin) const;
		// Command thread: the slots of the external effects and instruments that play in the snapshot (mixdown.cpp).
		std::set<ObjectId> externalHardware(const RenderSnapshot& snapshot) const;
		// Command thread: fails if rendering one of objects from point needs an external effect or instrument while the
		// device can't play it. project, its JSON, names the slot (mixdown.cpp).
		void requireHardware(const RenderSnapshot& snapshot, const Json& project, const std::vector<ObjectId>& objects,
			const std::string& point) const;
		// Command thread: the project, with what plays into the MIDI devices of the external instruments that a render
		// of channels holds as the render plays it (playThroughInstruments), or null if nothing does (mixdown.cpp).
		std::shared_ptr<const Project> throughInstruments(const std::vector<ObjectId>& channels) const;
		// Command thread: what a preview renders; fails where renderPreview does.
		struct PreviewRange
		{
			ObjectId bus = 0;
			time::Samples from = 0;
			time::Samples length = 0;
		};
		PreviewRange previewRange(double seconds, std::optional<time::Samples> start) const;
		// Command thread: whether a render can play through external hardware now: the device runs, or it is the dummy
		// device, which audio.render drives.
		bool playsHardware() const { return m_device != nullptr && (m_device->running() || m_dummy != nullptr); }
		// Command thread: the open device and MIDI ports for the renders through external hardware that start now.
		HardwareRender::Setup hardwareSetup(const RenderSnapshot& snapshot);
		// A render job's thread: gives the external hardware to the render, once another render or a delay measurement
		// is done with it, and takes it back. The live engine's external hardware is silent meanwhile.
		void connectHardware(const std::shared_ptr<HardwareRender>& render, const JobContext& job);
		void disconnectHardware(const HardwareRender& render);
		// Command thread: ends the render through external hardware that runs, while the device stands or for a reason
		// that leaves it running.
		void abortHardware();
		void failHardware(const char* reason);
		// Command thread, before an offline block: waits for the render through external hardware, which can't be late
		// then.
		void waitForHardware(uint32_t frames);
		// Audio thread, after the graph: the render through external hardware takes and plays its part of the block.
		void processHardware(HardwareRender& render, const audio::DeviceBlock& block, HostTime portTime) noexcept;
		// The external effects in the graph's slot nodes, with their gains, after attachSlots.
		std::vector<ExternalEffect*> externalSlots(const graph::GraphDesc& desc) const;
		// The external instruments the instrument tracks play, with their gains, after attachMidi.
		std::vector<ExternalInstrument*> externalInstrumentSlots() const;
		// Audio thread, after the graph: the external effects' sends, or the click of a delay measurement.
		void processExternalSends(const audio::DeviceBlock& block, const Program& program) noexcept;
		void abortMeasurement(); // while the device stands
		// The node that plays what a channel plays in the graph rebuild describes: its source node if it has plugin
		// slots (graph::describe), else its own; for a VCA fader its meter's node; -1 for none.
		int sourceNode(ObjectId channel) const;
		AutoMonitoring autoMonitoring() const; // the user setting
		ListenGains listenGains() const;       // the user settings
		MeterPosition meterPosition() const;   // the user setting
		bool eqQuick() const;                  // the user setting audio.eqTransition
		// Audio thread: adds the outputs to the device, the main mix gliding down while channels listen.
		void output(const audio::DeviceBlock& block, const Program& program) noexcept;
		// Audio thread: render monitoring once, then convert it to every active main-mix hardware slot.
		void outputMonitoring(
			const audio::DeviceBlock& block, const Program& program, const graph::TransportBlock& transport) noexcept;
		// Direct monitoring: audio tracks that play into an output bus hear their input bus through the device
		// instead of the graph. ports: the device channels of each bus (devicePorts).
		void monitorDirectly(
			const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::vector<std::vector<int>>& ports);
		// Routes the inputs of the tracks that monitor while the transport is as requested; again after every
		// transport command, since monitoring may follow the transport.
		void routeDirectly(const RenderSnapshot& snapshot, const std::vector<std::vector<int>>& ports);
		void stopMonitoringDirectly();
		// Audio thread: the master meter and the loudness meter on the main mix's device channels.
		void meterMainMix(const audio::DeviceBlock& block, const Program& program, bool playing) noexcept;
		// Audio thread: adds the test signal to the main mix's device channels while audio.testSignal has it on and the
		// main mix is stereo.
		void playTestSignal(const audio::DeviceBlock& block, const std::vector<int>& ports, bool stereo) noexcept;
		// Command thread: whether a stereo output bus is the main mix, which the test signal needs.
		bool stereoMainMix() const;
		// Audio thread: the device's input where recording places it (audio.captureInput).
		void captureInput(const audio::DeviceBlock& block) noexcept;
		// Audio thread: queues the controllers that record-enabled tracks that write automation received from their
		// MIDI input (automation.writeInput, reference manual p. 1184).
		void captureControllerAutomation(
			const audio::DeviceBlock& block, const Program& program, const graph::TransportBlock& transport) noexcept;
		// Command thread: tells the recorder what the next recording records, if that changed.
		void updateRecorder();
		// What MIDI thru leaves out: midi.thruFilter's types, with midi.recordFilter's channels and controllers.
		MidiFilter thruFilter() const;
		// Command thread: the tracks' inputs that the graph feeds, in the order the recorder's graph channels carry
		// them (reference manual pp. 472-473).
		bool processedInput(const RenderSnapshot& snapshot, int index) const;
		// While a recording runs, the feeds it started with stay on their graph channels (#2998).
		std::vector<RecordSource> recordSources(const RenderSnapshot& snapshot) const;
		// Whether audio is recorded now, or what was recorded is still on its way to the recorder.
		bool recordsAudio() const { return m_transport.recordingNow() || m_recorder.sending(); }

		rt::SnapshotPublisher<RenderSnapshot>& m_snapshots;
		uint64_t m_revision = 0;
		const settings::Store& m_settings;
		AutoMonitoring m_autoMonitoring = AutoMonitoring::TapeMachine; // the graph's
		ListenGains m_listenGains;                                     // the graph's
		bool m_mutePreSends = false;                                   // the graph's audio.mutePreSends
		MeterPosition m_meterPosition = MeterPosition::PostPanner;     // the graph's meter.position
		bool m_eqQuick = false;                                        // the graph's audio.eqTransition
		bool m_treatMutedAudioLikeDeleted = true; // the playlists' editing.treatMutedAudioLikeDeleted
		MidiFilter m_thruFilter;                  // the sequences' MidiSequence::thruFilter
		bool m_recordEnableThru = true;           // and midi.recordEnableThru, for their thruOff
		// The graph's latency constraining (the user settings audio.constrainLatency and
		// audio.constrainLatencyThreshold, reference manual p. 994): while on, the insert slots of channels on a live
		// path whose plugins report more latency than the threshold are turned off or switched to their low-latency
		// mode (#119). The slots the last graph build left out (off); the low-latency switches live in the slots'
		// instances (SlotInstances::setLowLatency).
		bool m_constrainLatency = false;
		uint32_t m_constrainThreshold = 0; // in samples, at the device's rate
		std::set<ObjectId> m_constrainedOff;
		bool constrainLatency() const;       // the user setting audio.constrainLatency
		uint32_t constrainThreshold() const; // the user setting audio.constrainLatencyThreshold, in samples
		float m_dim = 1.0f;                  // audio thread: the main mix's gain at the end of the last block
		float m_listenLevel = 1.0f;          // audio thread: the listen bus's gain at the end of the last block

		Engine* m_engine = nullptr;
		std::vector<std::unique_ptr<audio::Backend>> m_backends;
		std::string m_backend; // the device's
		Json m_parameters;     // what audio.setDevice opened the device with
		// The device the last audio.setDevice couldn't open or start, so a fallback plays instead (fallBackToDummy):
		// its backend, id and the reason. Null if it opened. And the parameters it was to open with, for audio.reset.
		Json m_failed = nullptr;
		Json m_failedParameters = nullptr;
		// The last audio.setDevice failed and left no running device although it was to run one: the next one
		// starts unless told otherwise. audio.stop and an audio.start that succeeds decide anew.
		bool m_startAfterFailure = false;
		std::unique_ptr<audio::Device> m_device;
		audio::DummyDevice* m_dummy = nullptr; // m_device, if it is the dummy device
		std::vector<std::string> m_inputPorts; // the device's port names, each one once
		std::vector<std::string> m_outputPorts;
		double m_projectRate = 0.0;   // the project's sample rate the device last followed
		std::string m_recordBitDepth; // the project's record bit depth last announced; empty before the first sync

		// The device that couldn't be opened again (audio.reset), while the engine waits for it to return. A device
		// that plays meanwhile is the fallback (failOver).
		struct Lost
		{
			std::string backend;
			Json parameters;    // what audio.setDevice opened it with
			std::string device; // its id
			std::string name;   // its name while it was open
			std::string reason;
			bool restart = false; // it ran, or the fallback runs
		};
		std::optional<Lost> m_lost;
		bool m_dummyUnplugged = false; // audio.simulateDeviceLoss
		bool m_failingOver = false;    // the fallback dummy device can't be unplugged
		// When reconnect next tries the lost device while a fallback plays, the wait after a listed device's failed
		// try, and the listing that the wait is for.
		std::chrono::steady_clock::time_point m_nextTry;
		std::chrono::steady_clock::duration m_backoff{};
		Json m_lostListing;
		// The thread that tries to open a lost device again, started with the first loss.
		std::mutex m_reconnectMutex; // guards m_stopReconnecting
		bool m_stopReconnecting = false;
		std::atomic<bool> m_waitingForDevice{false}; // m_lost, for that thread
		std::atomic<bool> m_reconnecting{false};     // a try it posted hasn't run yet
		std::condition_variable m_reconnectWake;
		uint64_t m_closed = 0; // counts the devices closed and the losses ended, to announce what a failed command did
		std::thread m_reconnectThread;

		// Latency compensation and monitoring (docs/features/latency-and-monitoring.md), set with the device.
		int64_t m_recordShift = 0;
		// Adjust for Record Latency (reference manual p. 20): whether recordings add the main mix's path latency
		// and make up for an input bus's own.
		bool m_adjustRecordLatency = true;
		// The main mix's path latency of the last compiled graph, in frames.
		uint32_t m_recordLatency = 0;
		// input + output latency + the path latency while adjusting - record shift, from 0 to g_maxRecordOffset.
		// Written by the command thread, taken by the audio thread at the start of each block.
		std::atomic<int64_t> m_recordOffset{0};
		// The device's output latency in frames, for MIDI output, which goes out that far ahead. Written by the
		// command thread with the record offset, read by the audio thread in each block.
		std::atomic<uint32_t> m_outputLatency{0};
		// The same for its input latency, for following linear timecode, which came in that long ago.
		std::atomic<uint32_t> m_inputLatency{0};
		// The latency MIDI recording compensates for: the device's output latency plus the main mix's path latency.
		// Written by the command thread, read by the audio thread.
		std::atomic<int64_t> m_midiLatency{0};
		PlayedPositions m_played; // audio thread; for any record offset
		bool m_directMonitoring = false;
		std::string m_silenceReason;                   // the device's, as audio.changed last announced it
		std::map<int, audio::InputMonitor> m_monitors; // by input port, those the device monitors directly
		// Per input channel of the device, what it recorded at each project position from 0, for captureSeconds.
		// Written by the audio thread, read while the device stands.
		std::vector<std::vector<float>> m_capturedInput;
		// Audio thread: the audio the graph feeds the tracks that record a channel or an output bus, per slot of the
		// program's recordSources, which the recorder copies every block.
		std::array<const float*, g_graphChannels> m_recordGraph{};
		Recorder m_recorder;                              // records the record-enabled audio tracks
		RecordSetup m_recordSetup;                        // what it was told last
		std::vector<RecordSource> m_recordSources;        // what the latest program feeds it
		bool m_recordSourcesHeld = false;                 // ... made while a recording ran: rebuilt after it
		std::function<RecordSetup()> m_describeRecording; // setRecordSetup
		Playback m_playback;                              // before m_programs: their track players use it
		Audition m_audition;
		std::atomic<uint64_t> m_auditionEndPosted{0}; // the serial of the audition postAuditionEnd last had ended
		std::map<ObjectId, Playback::Track> m_auditionTracks; // rebuild: each audio track's channel and playlist
		std::map<ObjectId, std::string> m_mediaPaths;         // rebuild: by media

		struct Instrument
		{
			std::string id;             // the built-in instrument, or empty
			std::set<ObjectId> sources; // the MIDI channels routed to it
			// The MIDI sends of other tracks that play to it, by channel and slot.
			std::map<std::pair<ObjectId, size_t>, std::shared_ptr<MidiSendTap>> sends;
			// The drum sounds of other tracks that play to it, by channel and their resolved output index.
			std::map<std::pair<ObjectId, uint32_t>, std::shared_ptr<SoundTap>> soundTaps;
			std::shared_ptr<InstrumentChannel> channel;
			// The processor the instrument channel plays: a built-in instrument, or a plugin instrument's slot (#73).
			// When it changes, e.g. a plugin becomes ready, the channel is made again.
			std::shared_ptr<graph::Processor> playing;
			// A return that plays a further output of another channel's plugin: that plugin's slot, and the port.
			std::shared_ptr<plugins::PluginSlot> outputOf;
			uint32_t outputPort = 0;
			// A sampler or drum machine, which loads its samples when they change.
			std::shared_ptr<processors::SamplePlayer> player;
			std::vector<std::string> samples; // the media files it is to play, by slot (RenderChannel::samples)
			// The media files whose samples it has: until samples are read, the ones before or none.
			std::vector<std::string> loaded;
			// For each loaded sample, whether it is loaded, missing or couldn't be read.
			std::vector<processors::SampleStatus> states;
		};
		std::map<ObjectId, std::shared_ptr<MidiSequencer>> m_sequencers; // per MIDI and instrument channel
		// Per MIDI and instrument channel with an input transformer.
		std::map<ObjectId, std::shared_ptr<processors::InputTransformerProcessor>> m_inputTransformers;
		MidiChase m_chase;                            // what they chase
		std::map<ObjectId, Instrument> m_instruments; // per instrument channel
		uint64_t m_opened = 0;                        // the project of the instruments (RenderSnapshot::opened)
		std::map<ObjectId, std::shared_ptr<ChannelState>> m_channelStates; // per channel
		std::mutex m_channelStatesMutex; // the command thread changes m_channelStates with it, readMeters reads with it
		// Update Display (reference manual p. 1486): the private engine of the export whose levels the meters show in
		// place of the live ones, and the maxima that exports left, which count until meter.reset.
		struct ExportMeters
		{
			std::mutex mutex; // of all of it: the export's job, the command thread and the meters' reader use it
			AudioEngine* renderer = nullptr;
			bool main = false;   // it plays the main mix
			uint64_t opened = 0; // m_opened
			std::map<ObjectId, LevelReading> maxima;
			LevelReading mainMaxima;
			std::array<float, g_maxMeterChannels> truePeakHold{};
			MeterFrame frame; // what readMeters reads of renderer
		};
		ExportMeters m_exportMeters;
		// Command thread, as playback starts: with meter.resetOnStart the main mix's maxima that exports left go too.
		void resetExportMaximaOnStart(); // metercommands.cpp
		class ShownExport;
		// The channels that mixdown.export renders from a point inside their strip while it renders, and where their
		// audio goes; attachStrips taps their strips.
		struct RenderTap
		{
			RenderPoint point = RenderPoint::Strip;
			std::shared_ptr<PreFaderTap> tap;
		};
		std::map<ObjectId, RenderTap> m_renderTaps;
		std::vector<PendingRelease> m_releases;
		// By MIDI channel and output slot, the notes of the channels the newest program plays to MIDI output ports,
		// and those of the channels that left a port, until the audio thread started a program that releases them.
		std::map<std::tuple<ObjectId, size_t, int>, std::shared_ptr<MidiPorts::HeldNotes>> m_portNotes;
		std::map<int, std::shared_ptr<ControlReset>> m_portControls; // by output slot, kept: slots never change
		graph::EventBuffer m_portEvents{graph::g_maxEventsPerBlock}; // audio thread: for sendToPorts
		std::vector<PendingPortRelease> m_portReleases;
		// The MIDI sends that pass a strip of their own: those to MIDI output ports, and MIDI tracks' to other
		// instrument tracks.
		struct StripSend
		{
			int node = -1;
			std::string port;                    // empty: to an instrument track
			std::shared_ptr<ChannelState> state; // the send's MIDI mute, independent of the track's main output
		};
		std::map<std::pair<ObjectId, size_t>, StripSend> m_stripSends;
		uint32_t m_sendSerial = 0; // the last MidiSendTap::id given
		// The newest program's MIDI and instrument tracks whose drum sounds play on outputs of their own, by channel.
		std::map<ObjectId, std::shared_ptr<SoundPortEvents>> m_soundPorts;
		// The stable event output indices of the drum sound outputs that name an instrument, by their text: a MIDI
		// output port's index is its port slot plus one below g_instrumentOutputBase, an instrument's is the base plus
		// its index here. Command thread only; the keys keep their indices for good, so a sounding note keeps its
		// destination when a map changes.
		static constexpr uint32_t g_instrumentOutputBase = 0x40000000u;
		std::map<std::string, uint32_t> m_soundOutputIds;
		uint64_t m_instrumentSerial = 0; // the last InstrumentChannel::serial given, counting up from 1

		// The metronome lasts across rebuilds; its sounds are compiled again only when they change.
		struct ClickSource
		{
			metronome::MetronomeSettings settings;
			time::TempoMap tempo{120.0};
			time::SignatureMap signatures;
			double projectRate = 0.0;
			double deviceRate = 0.0;
			std::array<metronome::SoundLibrary::Stamp, metronome::g_accents> samples; // the files as they were
		};
		std::shared_ptr<metronome::Metronome> m_metronome = std::make_shared<metronome::Metronome>();
		metronome::SoundLibrary m_clickSounds;
		std::optional<ClickSource> m_clickSource; // what m_metronome's config was compiled from
		bool m_clickAudition = false;
		uint64_t m_clickAuditionSerial = 0;
		metronome::MetronomeSettings m_clickDraft;
		metronome::ConstantTimeline m_clickTimeline;
		// The instrument the MIDI click plays on (0 for none) and its channel, as the last rebuild connected it.
		ObjectId m_clickInstrument = 0;
		std::shared_ptr<InstrumentChannel> m_clickChannel;
		int m_clickNode = -1; // the metronome's node in the newest graph; the audio thread reads the click bus node of
							  // the program that plays (ControlRoomRouting::clickNode), never this one
		// The output ports of the installed MIDI devices that have one, by name (midi.devices), as the newest program
		// plays to them.
		std::map<std::string, std::string> m_deviceOutputs;
		std::map<std::string, std::string> deviceOutputs() const;
		Json m_externalEffects = Json::object(); // the user setting audio.externalEffects, as the newest program has it
		Json m_externalInstruments =
			Json::object();               // the user setting audio.externalInstruments, as the newest program has it
		uint32_t m_externalRoundTrip = 0; // deviceRoundTrip, as the newest program's external hardware has it
		// A delay measurement that runs (externalEffect.measureDelay): the audio thread lets go of it once it is done,
		// and the command thread frees it with the next one.
		std::shared_ptr<DelayMeasurement> m_measurementOwner;
		std::atomic<DelayMeasurement*> m_measurement{nullptr};
		// The render that plays through the external hardware, for the audio thread, which lets go of it once it is
		// finished. Render jobs, the command thread and offline blocks take the mutex, never an audio thread.
		struct HardwareAccess
		{
			std::mutex mutex;
			uint64_t device = 0;  // counts the devices, and their latencies
			bool running = false; // an audio thread may process
			std::shared_ptr<HardwareRender> owner;
			std::atomic<HardwareRender*> render{nullptr};
		};
		HardwareAccess m_hardwareAccess;
		// Of a private render's engine that plays through external hardware: its connection to the live engine.
		std::shared_ptr<HardwareRender> m_hardware;
		AudioEngine* m_hardwareEngine = nullptr;

		// Anticipative processing (#1866, #3209, prefetching.cpp): the setting audio.prefetch the threads run with, the
		// chains of channels, groups, effect channels and busses and, in the newest graph, how many of them may run
		// ahead, and the slots whose editors were open then, which keep their chains from it.
		std::optional<graph::PrefetchLevel> prefetchLevel() const; // none: off
		uint32_t prefetchFrames(graph::PrefetchLevel level) const; // its lead on the device
		void applyPrefetch(bool running);                          // also starts and ends the threads
		void stopPrefetching(); // once the audio thread has stopped, which kept its graph and voices for them
		std::set<ObjectId> queuedChains() const; // the channels whose chains hold frames, or may until the next graph
		void attachPrefetch(const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::set<ObjectId>& queued);
		Json prefetchStatus() const;
		std::shared_ptr<graph::PrefetchStream> m_prefetch = std::make_shared<graph::PrefetchStream>();
		std::optional<graph::PrefetchLevel> m_prefetchLevel;
		// The rings a chain's other outputs go to, by role, source object, destination object and side-chain port,
		// and node identity: a send's number, also for the node that glides out of the send it replaces, or a
		// side-chain send's place among the channel's sends to that destination and port, past the sends' numbers.
		using RingKey = std::tuple<uint32_t, ObjectId, ObjectId, int, uint64_t>;
		struct KeptChain
		{
			std::shared_ptr<graph::PrefetchChain> chain;
			std::map<RingKey, std::shared_ptr<graph::PrefetchRing>> rings;
			std::shared_ptr<graph::MeterSink> meters; // what ran ahead measured, kept with the chain
			std::shared_ptr<ChannelState> meterState; // whose meters they are
			bool ahead = false;                       // the newest graph lets it run ahead
		};
		std::map<ObjectId, KeptChain> m_prefetchChains;
		size_t m_prefetchedChannels = 0;
		std::set<uint64_t> m_prefetchEditors;
		bool m_waitForPrefetch = false;                            // waitForPrefetch
		std::unique_ptr<graph::PrefetchThreads> m_prefetchThreads; // while the device runs

		std::unique_ptr<rt::SnapshotPublisher<Program>> m_programs;
		uint64_t m_generation = 0;          // the newest program's
		rt::BlockGenerations m_blocks;      // the graphs a block may still run, as the newest build found them
		std::atomic<uint64_t> m_started{0}; // the newest program the audio thread started
		uint64_t m_running = 0;             // audio thread: the program it runs
		std::atomic<bool> m_deviceRunning{false};
		// The plugins of the project's slots. After m_started and m_programs: it waits for jobs that read the former,
		// and destroys the plugins before the programs that hold their slots go.
		std::unique_ptr<plugins::SlotInstances> m_slots;
		// What the slots' plugins change themselves and their gestures, from the audio thread to the cue thread (#70).
		rt::MpmcQueue<plugins::ParameterChange> m_parameterChanges{4096};
		// takePluginChanges drains on the cue thread or, before a stop punches the passes out, on the command thread.
		std::mutex m_pluginChangesMutex;
		// The gesture session commands share a merge key in, so that concurrent gestures are one undo step: it grows
		// when the first gesture begins after none runs.
		uint64_t m_pluginGestureSession = 0;
		size_t m_openPluginGestures = 0;
		// What the plugins changed and no command took yet, in the order it happened, each with the gesture session it
		// belongs to (0 for a change no gesture is open during), and where each parameter's last one is.
		struct WaitingChange
		{
			plugins::ParameterChange change;
			uint64_t session = 0;
		};
		std::vector<WaitingChange> m_waitingChanges;
		std::map<std::pair<uint64_t, uint32_t>, size_t> m_lastWaiting;
		std::atomic<bool> m_updatingPlugins{false}; // an audio.updatePlugins it posted hasn't run yet
		std::function<void()> m_pluginStateChanged;
		std::function<Json(ObjectId)> m_describeSlot;
		std::map<ObjectId, std::string> m_slotStatuses;                 // as announced last
		std::map<ObjectId, std::vector<std::string>> m_sideChainInputs; // their names, as announced last
		bool m_slotsHadDevice = false;   // whether a device was open when they were announced last
		Json m_problems = Json::array(); // pluginProblems' plugins as announced last
		bool m_scanningPlugins = false;  // whether a plugin scan ran at the last pluginsFound
		bool m_problemsSettled = false;  // what clients know: false since pluginProblems wasn't settled at some time
		// Cached plugin presets, by plugin id and its file's modification time and size; command thread only.
		struct PluginPresetKey
		{
			std::string plugin;
			int64_t modified = 0;
			uint64_t size = 0;
			bool operator<(const PluginPresetKey& other) const
			{
				return std::tie(plugin, modified, size) < std::tie(other.plugin, other.modified, other.size);
			}
		};
		struct PluginPresetEntry
		{
			std::vector<plugin::PresetInfo> presets;
			bool ready = false;
		};
		std::map<PluginPresetKey, PluginPresetEntry> m_pluginPresets;
		void startPresetDiscovery(const PluginPresetKey& key);
		std::map<ObjectId, int> m_sourceNodes;   // rebuild: per channel, VCA fader and bus with slots
		std::map<ObjectId, int> m_busFaderNodes; // rebuild: per bus with post-fader slots, the node with its strip
		Transport m_transport;                   // advanced by the audio thread
		time::TempoMap m_transportTempo{120.0};  // what its positions are in, with the sample rate; command thread
		double m_transportRate = 0.0;            // 0 before the first sync
		std::optional<TransportState> m_restoredTransport;
		bool m_transportMoved = false; // takeTransportMove
		// A record asked for while MMC master waits for the timecode (p. 1513): it starts when playback locks.
		bool m_recordWhenLocked = false;
		// While the project's preview renders: playback is linear, also in arranger mode (#2948). Set on the command
		// thread only while the device is stopped, so that no block runs meanwhile.
		bool m_linear = false;
		MidiPorts m_midi;
		SyncOutput m_sync; // MIDI clock and timecode to the ports
		LinkSync m_link;
		bool m_offline = false; // render() makes the blocks, which don't follow Link; set only while the device stands
		// The block's events from all MIDI inputs: MIDI thru (MidiTap::thru), the recorder.
		graph::EventBuffer m_midiInput;
		PortInputs m_portInputs;           // and from the single ports that tracks play
		MidiPorts::PadBuffers m_padOutput; // and the chord pads' notes, by player
		// Which wait for the grid with Snap Playback to Musical Grid, by player.
		std::array<midi::PadSnap, ChordPadKeys::g_maxPlayers> m_padSnap;
		std::array<midi::PadPattern, ChordPadKeys::g_maxPlayers> m_padPattern; // the pattern player mode's, by player
		MidiTap m_tap;                                                         // midi.inject and midi.capture
		// Controller data from MIDI input on the audio thread for the command thread to write onto automation tracks,
		// and whether some waits (the cue thread posts automation.writeInput).
		rt::SpscQueue<ControllerAutomationInput> m_controllerInput{4096};
		std::atomic<bool> m_controllerInputPending{false};

		// Changed only while the device is stopped.
		enum class Limit : uint8_t
		{
			None,
			Realtime, // workers didn't get real-time priority
			System,   // threads couldn't be started
		};
		bool m_multiProcessing = true;
		size_t m_threads = defaultThreads(); // processing threads, the audio thread included
		std::unique_ptr<rt::WorkerPool> m_workers;
		size_t m_workersWanted = 0; // what m_workers started with
		double m_workersPeriod = 0.0;
		Limit m_limitedBy = Limit::None; // why m_workers has fewer than planned

		// Performance data: measured by the audio thread, read by the command thread.
		PerformanceMeter m_meter; // audio thread, or the command thread while the device is stopped
		// The main mix as the device plays it (docs/features/metering.md).
		LevelMeter m_mainMeter;
		LoudnessMeter m_loudness;
		bool m_meterPlaying = false; // audio thread: whether the last block played, for meter.resetOnStart
		std::atomic<bool> m_meterResetOnStart{false};
		std::atomic<bool> m_meterMeasureLoudness{true};
		std::atomic<bool> m_meterHoldOnStop{true};
		// The hub's Play Test Signal (audio.testSignal, reference manual p. 122): on, set by the command thread, and
		// the sine's phase in cycles, which the audio thread keeps.
		std::atomic<bool> m_testSignal{false};
		double m_testSignalPhase = 0.0;
		// The hub's project preview (reference manual pp. 132-133), which plays without opening the project.
		Preview m_preview;
		std::shared_ptr<ExtensionPreview> m_extensions; // none in an export's private engine
		ControlRoom m_controlRoom{m_settings};
		HeadTracking m_headTracking{m_settings};
		rt::TripleBuffer<PerformanceData> m_performance;
		std::atomic<bool> m_resetPerformance{false};
		PerformanceHistory m_performanceHistory; // written like m_meter
		uint64_t m_overloadsSeen = 0;            // like m_meter: the device's overloads() that m_performanceHistory has
		uint64_t m_prefetchDropoutsSeen = 0;     // and m_prefetch's dropouts() that the two have
		std::atomic<bool> m_midiReset{false};    // manual reset requested by the command thread
		std::atomic<midi::RemoteDisplay> m_remoteDisplay{midi::RemoteDisplay::Off};
		std::atomic<bool> m_midiResetOnStop{false};
		uint64_t m_midiStopRequests = 0;      // audio thread: the transport's stops seen last
		bool m_midiWasPlaying = false;        // audio thread: playing or counting in in the preceding block
		uint64_t m_deviceOverloadsBefore = 0; // the device's overloads when the measurement started
		uint64_t m_deviceOverloadsKept = 0;   // the dropouts of the devices before an audio.reset
		uint64_t m_diskDropoutsBefore = 0;    // m_playback's dropouts when the measurement started

		// The cue thread, while the device runs in real time. It reads the transport's settings and play state from
		// m_cueState, which the command thread updates.
		struct CueState
		{
			bool playing = false;
			TransportSettings settings;
			std::shared_ptr<const ArrangerPlan> arranger = std::make_shared<const ArrangerPlan>();
			// The plan before the newest, kept while the transport's published arranger state still walks its
			// generation, so a chain edit the audio thread hasn't played yet doesn't leave a cue without the plan
			// the state's indices mean; rotatePlans frees it on the command thread (#885).
			std::shared_ptr<const ArrangerPlan> previousArranger;
			// A start that the command thread cues exactly (-1 for none), where an arranger chain enters with it, and
			// how many requests the audio thread applies before it plays from there (cueStart).
			time::Samples start = -1;
			time::Samples enter = -1;
			uint64_t startRequests = 0;
			// Where a locate goes that the command thread cues exactly and hasn't sent yet (-1 for none, cueLocate).
			time::Samples locate = -1;

			// Where the audio thread plays on from while a locate's cue gets voices elsewhere, or -1 while it stands:
			// where a count-in (countInStart) or a start cued here starts playback, until it plays from there, so that
			// a count-in that ends meanwhile has its voices; else the cursor (#747). It may play while playing is false
			// already (Transport::rolling): a cue that took its voice would leave it silent until it stops.
			time::Samples playsOn(
				uint64_t applied, time::Samples countInStart, time::Samples position, bool rolling) const
			{
				if (!playing && !rolling)
					return -1;
				if (countInStart >= 0)
					return countInStart;
				return start >= 0 && applied < startRequests ? start : position;
			}
		};
		std::mutex m_cueMutex;             // guards m_cueState, held only to read or change it
		std::mutex m_cueOrderMutex;        // held while the cue thread cues; cueStart and cueLocate before m_cueMutex
		ArrangerState m_announcedArranger; // as transport.changed last announced it
		CueState m_cueState;
		// Command thread, under m_cueMutex, at every rebuild: hands the newest plan over for the cue thread and the
		// audio thread's next block, and keeps the plan before it while the transport's published arranger state
		// still walks it. What leaves these two slots is freed here, never on the audio thread (#885).
		void rotatePlans(const std::shared_ptr<const ArrangerPlan>& newest);
		// The plan the transport's published arranger state walks, with that state, so a cue never walks a new plan
		// with an old plan's indices (#885); the newest plan when it plays no chain and the state's indices don't
		// matter, and null while the state's generation is neither of the two plans: the caller skips the cue then,
		// rather than walk a plan the indices don't mean. The caller passes a CueState copy that keeps the returned
		// plan alive while the cue runs.
		std::pair<const ArrangerPlan*, ArrangerState> cuePlan(const CueState& state) const;
		std::atomic<bool> m_cueing{false};
		std::thread m_cueThread;
		std::mutex m_cueStartHookMutex; // guards m_cueStartHook, which startCueing copies for the cue thread
		std::function<void()> m_cueStartHook;
		std::mutex m_locateCuedHookMutex; // guards m_locateCuedHook
		std::function<void()> m_locateCuedHook;
		TransportHook m_transportHook;             // setTransportHook
		std::function<const Project&()> m_project; // setProject
		std::function<bool()> m_playsAutomation;   // setPlaysAutomation
		std::function<bool()> m_waitsForFaderWrites;
		struct FaderClock
		{
			int64_t start = -1;
			TransportStamp end;
		};
		FaderClock m_faderClock; // written only as blocks run
		rt::TripleBuffer<FaderClock> m_faderClockForWrites;
		uint64_t m_acrossFrames = 0; // renderAcrossNextGraph
		std::atomic<uint64_t> m_graphBuilds{0};
		// Its block calls this after it took its program; set while no other thread processes.
		std::function<void()> m_programTaken;
		SelectionSolo m_selectionSoloBegin; // setSelectionSolo
		std::function<void(CommandContext&)> m_selectionSoloRestore;
		// The project window's current selection, for the selection start modes and Play Project Range; -1 without one.
		time::Samples m_selectionStart = -1;
		time::Samples m_selectionEnd = -1;
		std::vector<ObjectId> m_selectionTracks;

		// The dummy device's input generator, if any; runs on the audio thread.
		std::shared_ptr<graph::Processor> m_generator;
		graph::EventBuffer m_generatorEvents;
		graph::EventBuffer m_generatorOut;

		// A round of an offline render's wait for the samplers' samples (setOfflineSampleWait).
		std::atomic<std::chrono::milliseconds> m_offlineSampleWait{std::chrono::seconds(30)};
		std::atomic<std::chrono::milliseconds> m_offlineStreamWait{std::chrono::seconds(30)}; // setOfflineStreamWait
		std::set<std::string> m_missingFiles; // a render job's: those of its audio files that were missing at its start
		Playback::OpenFile m_openFile = &AudioFileReader::open; // for private renders

		// Reads the samplers' samples (#1122). Last, so that it stops first: it posts audio.updateSamples.
		std::atomic<bool> m_updatingSamples{false}; // an audio.updateSamples it posted hasn't started yet
		SampleLoader* m_renderSamples = nullptr;    // render jobs share immutable sample reads, never processors
		JobContext* m_renderJob = nullptr;
		plugins::SlotInstances::Factory m_renderPluginFactory;
		SampleLoader m_sampleLoader{[this] { postSampleUpdate(); }};
		// Stretches the samplers' warped samples (#1122). Last, so that it stops first: it posts audio.updateWarps.
		std::atomic<bool> m_updatingWarps{false}; // an audio.updateWarps it posted hasn't started yet
		WarpLoader m_warps{[this] { postWarpUpdate(); }};
	};
}
