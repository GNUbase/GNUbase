// SPDX-License-Identifier: GPL-3.0-or-later
// The LV2 adapter's test plugins and their editor (README.md; adaptertest.ttl describes them).
#include "adaptertest.h"

#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/patch/patch.h>
#include <lv2/state/state.h>
#include <lv2/time/time.h>
#include <lv2/ui/ui.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>

namespace gnubase::lv2test
{
	namespace
	{
		const void* featureData(const LV2_Feature* const* features, std::string_view uri)
		{
			for (; features != nullptr && *features != nullptr; ++features)
				if (uri == (*features)->URI)
					return (*features)->data;
			return nullptr;
		}

		// ---- The effect: gain times the input plus the side-chain; the gain is what the port says for a whole run().
		// It sends the atoms it gets back.

		struct Effect
		{
			std::array<float*, g_ports> ports{};
		};

		LV2_Handle makeEffect(const LV2_Descriptor* /*descriptor*/, double /*rate*/, const char* /*bundle*/,
			const LV2_Feature* const* /*features*/)
		{
			return std::make_unique<Effect>().release();
		}

		void runEffect(LV2_Handle instance, uint32_t frames)
		{
			const auto& ports = static_cast<Effect*>(instance)->ports;
			const bool enabled = *ports[8] > 0.0f;
			float level = 0.0f;
			for (uint32_t i = 0; i < frames; ++i)
				for (size_t c = 0; c < 2; ++c)
				{
					const float in = ports[c][i];
					ports[3 + c][i] = enabled ? (in * *ports[5]) + ports[2][i] : in;
					level = std::max(level, std::abs(ports[3 + c][i]));
				}
			*ports[11] = *ports[9];
			*ports[12] = level;
			*ports[13] = *ports[10];
			const auto* const in = reinterpret_cast<const LV2_Atom*>(ports[14]);
			auto* const out = reinterpret_cast<LV2_Atom*>(ports[15]);
			if (in->size <= out->size)
				std::memcpy(out, in, sizeof(LV2_Atom) + in->size);
		}

		// ---- The synth: its output is the velocity of the note that sounds, from the note's frame on. It sends its
		// MIDI on, an octave higher, and "loads a sample" in the worker, which gives twice the sample's number.

		Hooks g_hooks;

		struct Synth
		{
			std::array<void*, 9> ports{};
			std::atomic<int> exclusive{0}; // the calls that must not come at the same time and run now
			LV2_URID_Map* map = nullptr;
			LV2_Worker_Schedule* worker = nullptr;
			LV2_Atom_Forge forge{};
			LV2_URID midi = 0;
			LV2_URID position = 0;
			LV2_URID tempoKey = 0;
			LV2_URID loadedKey = 0;
			float amplitude = 0.0f;
			float tempo = 0.0f;
			float positions = 0.0f;
			float rate = 0.0f;
			int32_t asked = 0;
			std::atomic<int32_t> loaded{0}; // the sample whose data is here; save() may come during run()

			float& control(size_t port) const { return *static_cast<float*>(ports[port]); }
		};

		// One of the calls that must not come at the same time for an instance; it takes as long as the test wants.
		class Exclusive
		{
		public:
			explicit Exclusive(LV2_Handle instance) : m_running(static_cast<Synth*>(instance)->exclusive)
			{
				if (m_running.fetch_add(1) != 0)
					g_hooks.overlapped = true;
				std::this_thread::sleep_for(std::chrono::milliseconds(g_hooks.pause));
			}
			~Exclusive() { m_running.fetch_sub(1); }
			Exclusive(const Exclusive&) = delete;
			Exclusive& operator=(const Exclusive&) = delete;
			Exclusive(Exclusive&&) = delete;
			Exclusive& operator=(Exclusive&&) = delete;

		private:
			std::atomic<int>& m_running;
		};

		LV2_Handle makeSynth(const LV2_Descriptor* /*descriptor*/, double rate, const char* /*bundle*/,
			const LV2_Feature* const* features)
		{
			auto synth = std::make_unique<Synth>();
			synth->map = static_cast<LV2_URID_Map*>(const_cast<void*>(featureData(features, LV2_URID__map)));
			synth->worker =
				static_cast<LV2_Worker_Schedule*>(const_cast<void*>(featureData(features, LV2_WORKER__schedule)));
			if (synth->map == nullptr || synth->worker == nullptr)
				return nullptr;
			const auto urid = [&synth](const char* uri) { return synth->map->map(synth->map->handle, uri); };
			lv2_atom_forge_init(&synth->forge, synth->map);
			synth->midi = urid(LV2_MIDI__MidiEvent);
			synth->position = urid(LV2_TIME__Position);
			synth->tempoKey = urid(LV2_TIME__beatsPerMinute);
			synth->loadedKey = urid("urn:gnubase:test:loaded");
			synth->rate = static_cast<float>(rate);
			return synth.release();
		}

		void runSynth(LV2_Handle instance, uint32_t frames)
		{
			auto& synth = *static_cast<Synth*>(instance);
			const auto* const in = static_cast<const LV2_Atom*>(synth.ports[0]);
			const auto* const events = reinterpret_cast<const LV2_Atom_Sequence_Body*>(
				static_cast<const uint8_t*>(synth.ports[0]) + sizeof(LV2_Atom));
			auto* const thru = static_cast<LV2_Atom_Sequence*>(synth.ports[1]);
			auto* const out = static_cast<float*>(synth.ports[2]);
			lv2_atom_forge_set_buffer(
				&synth.forge, reinterpret_cast<uint8_t*>(thru), thru->atom.size + sizeof(LV2_Atom));
			LV2_Atom_Forge_Frame sequence;
			lv2_atom_forge_sequence_head(&synth.forge, &sequence, 0);

			uint32_t done = 0;
			for (const LV2_Atom_Event* event = lv2_atom_sequence_begin(events);
				!lv2_atom_sequence_is_end(events, in->size, event); event = lv2_atom_sequence_next(event))
			{
				const auto frame = static_cast<uint32_t>(event->time.frames);
				std::fill(out + done, out + frame, synth.amplitude);
				done = frame;
				const auto* const bytes = reinterpret_cast<const uint8_t*>(event) + sizeof(LV2_Atom_Event);
				if (event->body.type == synth.midi && bytes[0] == 0xF0)
				{
					lv2_atom_forge_frame_time(&synth.forge, event->time.frames);
					lv2_atom_forge_atom(&synth.forge, event->body.size, synth.midi);
					lv2_atom_forge_write(&synth.forge, bytes, event->body.size);
				}
				else if (event->body.type == synth.midi)
				{
					std::array<uint8_t, 3> message{};
					std::memcpy(message.data(), bytes, std::min<size_t>(event->body.size, message.size()));
					if ((message[0] & 0xF0) == 0x90)
						synth.amplitude = static_cast<float>(message[2]) / 127.0f;
					else if ((message[0] & 0xF0) == 0x80 || (message[0] & 0xF0) == 0xB0)
						synth.amplitude = 0.0f;
					message[1] = static_cast<uint8_t>(message[1] + 12);
					lv2_atom_forge_frame_time(&synth.forge, event->time.frames);
					lv2_atom_forge_atom(&synth.forge, 3, synth.midi);
					lv2_atom_forge_write(&synth.forge, message.data(), 3);
				}
				else if (lv2_atom_forge_is_object_type(&synth.forge, event->body.type))
				{
					const auto* const object = reinterpret_cast<const LV2_Atom_Object*>(&event->body);
					const LV2_Atom* tempo = nullptr;
					lv2_atom_object_get(object, synth.tempoKey, &tempo, 0);
					if (object->body.otype != synth.position)
						continue;
					++synth.positions;
					if (tempo != nullptr)
						synth.tempo = reinterpret_cast<const LV2_Atom_Float*>(tempo)->body;
				}
			}
			std::fill(out + done, out + frames, synth.amplitude);
			lv2_atom_forge_pop(&synth.forge, &sequence);

			if (const auto wanted = static_cast<int32_t>(synth.control(3)); wanted != synth.asked)
			{
				synth.asked = wanted;
				synth.worker->schedule_work(synth.worker->handle, sizeof(wanted), &wanted);
			}
			synth.control(4) = static_cast<float>(synth.loaded.load());
			synth.control(5) = synth.tempo;
			synth.control(6) = synth.positions;
			synth.control(7) = synth.rate;
			synth.control(8) = 0.0f;
		}

		LV2_Worker_Status work(LV2_Handle instance, LV2_Worker_Respond_Function respond,
			LV2_Worker_Respond_Handle handle, uint32_t size, const void* data)
		{
			g_hooks.working = true;
			{
				const Exclusive call(instance);
			}
			g_hooks.working = false;
			int32_t sample = 0;
			if (size != sizeof(sample))
				return LV2_WORKER_ERR_UNKNOWN;
			std::memcpy(&sample, data, sizeof(sample));
			sample *= 2;
			return respond(handle, sizeof(sample), &sample);
		}

		LV2_Worker_Status workDone(LV2_Handle instance, uint32_t /*size*/, const void* data)
		{
			int32_t sample = 0;
			std::memcpy(&sample, data, sizeof(sample));
			static_cast<Synth*>(instance)->loaded = sample;
			return LV2_WORKER_SUCCESS;
		}

		LV2_State_Status save(LV2_Handle instance, LV2_State_Store_Function store, LV2_State_Handle handle,
			uint32_t /*flags*/, const LV2_Feature* const* /*features*/)
		{
			const auto& synth = *static_cast<Synth*>(instance);
			const int32_t loaded = synth.loaded;
			return store(handle, synth.loadedKey, &loaded, sizeof(loaded), synth.forge.Int,
				LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
		}

		// Asks for work with the state's own feature, which gives the data.
		LV2_State_Status restore(LV2_Handle instance, LV2_State_Retrieve_Function retrieve, LV2_State_Handle handle,
			uint32_t /*flags*/, const LV2_Feature* const* features)
		{
			const auto& synth = *static_cast<Synth*>(instance);
			g_hooks.restoring = true;
			while (g_hooks.holdRestore)
				std::this_thread::yield();
			g_hooks.restoring = false;
			size_t size = 0;
			uint32_t type = 0;
			uint32_t flags = 0;
			const void* const value = retrieve(handle, synth.loadedKey, &size, &type, &flags);
			const auto* const worker =
				static_cast<const LV2_Worker_Schedule*>(featureData(features, LV2_WORKER__schedule));
			if (value == nullptr || size != sizeof(int32_t) || worker == nullptr)
				return LV2_STATE_ERR_NO_PROPERTY;
			int32_t loaded = 0;
			std::memcpy(&loaded, value, sizeof(loaded));
			const int32_t sample = loaded / 2;
			worker->schedule_work(worker->handle, sizeof(sample), &sample);
			return LV2_STATE_SUCCESS;
		}

		const void* synthExtension(const char* uri)
		{
			static const LV2_Worker_Interface worker{work, workDone, nullptr};
			static const LV2_State_Interface state{save, restore};
			if (std::string_view(uri) == LV2_WORKER__interface)
				return &worker;
			return std::string_view(uri) == LV2_STATE__interface ? &state : nullptr;
		}

		// ---- The properties plugin: what it is sent with patch:Set it keeps, says at which frame the last one came
		// and how often run() came, and answers patch:Get with patch:Set. Its state holds what it was sent.

		struct PropValue
		{
			LV2_URID key = 0;
			uint32_t type = 0;
			uint32_t size = 0;
			std::array<char, 4096> bytes{};
		};

		// What the plugin asks its worker to load, as a sampler its file: only the work's answer reaches the state.
		struct ScheduledFile
		{
			LV2_URID key = 0;
			uint32_t type = 0;
			uint32_t size = 0;
			std::array<char, 4096> bytes{};
		};

		struct Props
		{
			std::array<void*, 2> ports{};
			LV2_URID_Map* map = nullptr;
			LV2_Worker_Schedule* worker = nullptr;
			LV2_Atom_Forge forge{};
			LV2_URID patchSet = 0;
			LV2_URID patchGet = 0;
			LV2_URID patchProperty = 0;
			LV2_URID patchValue = 0;
			LV2_URID atomUrid = 0;
			LV2_URID atomObject = 0;
			LV2_URID intType = 0;
			LV2_URID pathType = 0;
			LV2_URID midiEvent = 0;
			LV2_URID position = 0;
			LV2_URID frameKey = 0;
			LV2_URID runsKey = 0;
			LV2_URID fileKey = 0;
			LV2_URID plainIntKey = 0;
			std::array<PropValue, 16> dict{};
			int32_t frame = -1; // the frame of the last patch:Set
			int32_t runs = 0;
			int32_t reportNext = 0;  // paths of its own it reported, one per run()
			int32_t reportCount = 0; // how many to report, set with Plain Int
		};

		void propSend(Props& self, LV2_URID key, uint32_t type, const void* data, uint32_t size, uint32_t frame)
		{
			LV2_Atom_Forge_Frame object;
			lv2_atom_forge_frame_time(&self.forge, frame);
			lv2_atom_forge_object(&self.forge, &object, 0, self.patchSet);
			lv2_atom_forge_key(&self.forge, self.patchProperty);
			lv2_atom_forge_urid(&self.forge, key);
			lv2_atom_forge_key(&self.forge, self.patchValue);
			lv2_atom_forge_atom(&self.forge, size, type);
			lv2_atom_forge_write(&self.forge, data, size);
			lv2_atom_forge_pop(&self.forge, &object);
		}

		void propSendEntry(Props& self, const PropValue& entry, uint32_t frame)
		{
			propSend(self, entry.key, entry.type, entry.bytes.data(), entry.size, frame);
		}

		LV2_Handle makeProps(const LV2_Descriptor* /*descriptor*/, double /*rate*/, const char* /*bundle*/,
			const LV2_Feature* const* features)
		{
			auto props = std::make_unique<Props>();
			props->map = static_cast<LV2_URID_Map*>(const_cast<void*>(featureData(features, LV2_URID__map)));
			props->worker =
				static_cast<LV2_Worker_Schedule*>(const_cast<void*>(featureData(features, LV2_WORKER__schedule)));
			if (props->map == nullptr)
				return nullptr;
			const auto urid = [&props](const char* uri) { return props->map->map(props->map->handle, uri); };
			lv2_atom_forge_init(&props->forge, props->map);
			props->patchSet = urid(LV2_PATCH__Set);
			props->patchGet = urid(LV2_PATCH__Get);
			props->patchProperty = urid(LV2_PATCH__property);
			props->patchValue = urid(LV2_PATCH__value);
			props->atomUrid = urid(LV2_ATOM__URID);
			props->atomObject = urid(LV2_ATOM__Object);
			props->intType = urid(LV2_ATOM__Int);
			props->pathType = urid(LV2_ATOM__Path);
			props->midiEvent = urid(LV2_MIDI__MidiEvent);
			props->position = urid(LV2_TIME__Position);
			props->frameKey = urid("urn:gnubase:test:frame");
			props->runsKey = urid("urn:gnubase:test:runs");
			props->fileKey = urid("urn:gnubase:test:file");
			props->plainIntKey = urid("urn:gnubase:test:plainint");
			// The dict knows the properties, so that restore() can fill them.
			size_t i = 0;
			for (const char* uri : {"urn:gnubase:test:rate", "urn:gnubase:test:count", "urn:gnubase:test:toggle",
					 "urn:gnubase:test:file", "urn:gnubase:test:frame", "urn:gnubase:test:runs",
					 "urn:gnubase:test:plain", "urn:gnubase:test:plainint", "urn:gnubase:test:plainlong"})
				props->dict[i++].key = urid(uri);
			return props.release();
		}

		void runProps(LV2_Handle instance, uint32_t /*frames*/)
		{
			auto& self = *static_cast<Props*>(instance);
			++self.runs;
			g_hooks.atomLogSize = 0; // what this run's input sequence holds, for the tests to check its order
			const auto* const in = static_cast<const LV2_Atom*>(self.ports[0]);
			auto* const out = static_cast<LV2_Atom*>(self.ports[1]);
			lv2_atom_forge_set_buffer(&self.forge, reinterpret_cast<uint8_t*>(out), out->size + sizeof(LV2_Atom));
			LV2_Atom_Forge_Frame sequence;
			lv2_atom_forge_sequence_head(&self.forge, &sequence, 0);
			const auto* const events = reinterpret_cast<const LV2_Atom_Sequence_Body*>(
				reinterpret_cast<const uint8_t*>(in) + sizeof(LV2_Atom));
			for (const LV2_Atom_Event* event = lv2_atom_sequence_begin(events);
				!lv2_atom_sequence_is_end(events, in->size, event); event = lv2_atom_sequence_next(event))
			{
				// Log the event, so that the tests see the order of the sequence's frames.
				if (g_hooks.atomLogSize < Hooks::g_maxAtomLog)
				{
					Hooks::AtomEvent& logged = g_hooks.atomLog[g_hooks.atomLogSize++];
					logged.frame = event->time.frames;
					logged.kind = 0;
					logged.key = 0;
					if (event->body.type == self.midiEvent)
					{
						logged.kind = 1;
					}
					else if (event->body.type == self.atomObject)
					{
						const auto* const object = reinterpret_cast<const LV2_Atom_Object*>(&event->body);
						if (object->body.otype == self.patchSet || object->body.otype == self.patchGet)
						{
							logged.kind = object->body.otype == self.patchSet ? 2 : 3;
							const LV2_Atom* property = nullptr;
							lv2_atom_object_get(object, self.patchProperty, &property, 0);
							if (property != nullptr && property->type == self.atomUrid)
							{
								logged.key = reinterpret_cast<const LV2_Atom_URID*>(property)->body;
							}
						}
						else if (object->body.otype == self.position)
						{
							logged.kind = 4;
						}
					}
				}
				if (event->body.type != self.atomObject)
					continue;
				const auto* const object = reinterpret_cast<const LV2_Atom_Object*>(&event->body);
				const auto frame = static_cast<uint32_t>(event->time.frames);
				if (object->body.otype == self.patchSet)
				{
					const LV2_Atom* property = nullptr;
					const LV2_Atom* value = nullptr;
					lv2_atom_object_get(object, self.patchProperty, &property, self.patchValue, &value, 0);
					if (property == nullptr || property->type != self.atomUrid || value == nullptr)
						continue;
					const LV2_URID key = reinterpret_cast<const LV2_Atom_URID*>(property)->body;
					for (PropValue& each : self.dict)
						if (each.key == key)
						{
							self.frame = static_cast<int32_t>(frame);
							if (key == self.fileKey && self.worker != nullptr)
							{
								// A sampler loads its file in the worker: the patch:Set only reaches the state
								// with the work's answer, so run() only asks for the work here.
								if (value->size <= each.bytes.size())
								{
									ScheduledFile scheduled{};
									scheduled.key = key;
									scheduled.type = value->type;
									scheduled.size = value->size;
									std::memcpy(scheduled.bytes.data(), value + 1, value->size);
									self.worker->schedule_work(self.worker->handle, sizeof(scheduled), &scheduled);
								}
							}
							else if (value->size <= each.bytes.size())
							{
								each.type = value->type;
								each.size = value->size;
								std::memcpy(each.bytes.data(), value + 1, value->size);
								if (key == self.plainIntKey && value->type == self.intType &&
									value->size == sizeof(int32_t))
								{
									int32_t count = 0;
									std::memcpy(&count, value + 1, sizeof(count));
									self.reportCount = count; // report that many paths, one per run()
									self.reportNext = 0;
								}
							}
							propSend(self, key, value->type, value + 1, value->size, frame); // confirm it
							break;
						}
				}
				else if (object->body.otype == self.patchGet)
				{
					const LV2_Atom* property = nullptr;
					lv2_atom_object_get(object, self.patchProperty, &property, 0);
					const LV2_URID key = property != nullptr && property->type == self.atomUrid
						? reinterpret_cast<const LV2_Atom_URID*>(property)->body
						: 0;
					if (key != 0)
					{
						for (const PropValue& each : self.dict)
							if (each.key == key && each.type != 0)
								propSendEntry(self, each, frame);
					}
					else
					{
						for (const PropValue& each : self.dict)
							if (each.key != 0 && each.type != 0)
								propSendEntry(self, each, frame);
					}
				}
			}
			// Say at which frame the last patch:Set came and how often run() came, at the last event's frame, so
			// that the output sequence stays in the order of its frames.
			int64_t lastFrame = 0;
			for (const LV2_Atom_Event* event = lv2_atom_sequence_begin(events);
				!lv2_atom_sequence_is_end(events, in->size, event); event = lv2_atom_sequence_next(event))
				lastFrame = std::max(lastFrame, event->time.frames);
			if (self.frame >= 0)
			{
				const int32_t frame = self.frame;
				propSend(self, self.frameKey, self.intType, &frame, sizeof(frame), static_cast<uint32_t>(lastFrame));
			}
			const int32_t runs = self.runs;
			propSend(self, self.runsKey, self.intType, &runs, sizeof(runs), static_cast<uint32_t>(lastFrame));
			if (self.reportNext < self.reportCount)
			{
				// Report a path of its own, one per run(), as a file chosen in the plugin's editor would be.
				char path[64];
				std::snprintf(path, sizeof(path), "/home/user/samples/report%d.wav", self.reportNext);
				const auto length = static_cast<uint32_t>(std::strlen(path)) + 1; // a path's NUL too
				propSend(self, self.fileKey, self.pathType, path, length, static_cast<uint32_t>(lastFrame));
				++self.reportNext;
			}
			lv2_atom_forge_pop(&self.forge, &sequence);
		}

		LV2_State_Status propsSave(LV2_Handle instance, LV2_State_Store_Function store, LV2_State_Handle handle,
			uint32_t /*flags*/, const LV2_Feature* const* /*features*/)
		{
			const auto& self = *static_cast<Props*>(instance);
			for (const PropValue& each : self.dict)
				if (each.key != 0 && each.type != 0)
				{
					const uint32_t flags =
						each.type == self.pathType ? LV2_STATE_IS_POD : LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE;
					if (store(handle, each.key, each.bytes.data(), each.size, each.type, flags) != LV2_STATE_SUCCESS)
						return LV2_STATE_ERR_UNKNOWN;
				}
			return LV2_STATE_SUCCESS;
		}

		LV2_State_Status propsRestore(LV2_Handle instance, LV2_State_Retrieve_Function retrieve,
			LV2_State_Handle handle, uint32_t /*flags*/, const LV2_Feature* const* /*features*/)
		{
			auto& self = *static_cast<Props*>(instance);
			for (PropValue& each : self.dict)
			{
				if (each.key == 0)
					continue;
				size_t size = 0;
				uint32_t type = 0;
				uint32_t flags = 0;
				const void* const value = retrieve(handle, each.key, &size, &type, &flags);
				if (value != nullptr && size <= each.bytes.size())
				{
					each.type = type;
					each.size = static_cast<uint32_t>(size);
					std::memcpy(each.bytes.data(), value, size);
				}
			}
			return LV2_STATE_SUCCESS;
		}

		LV2_Worker_Status propsWork(LV2_Handle instance, LV2_Worker_Respond_Function /*respond*/,
			LV2_Worker_Respond_Handle /*respondHandle*/, uint32_t size, const void* data)
		{
			auto& self = *static_cast<Props*>(instance);
			++g_hooks.workRuns;
			if (size != sizeof(ScheduledFile))
				return LV2_WORKER_ERR_UNKNOWN;
			const auto& scheduled = *static_cast<const ScheduledFile*>(data);
			for (PropValue& each : self.dict)
				if (each.key == scheduled.key)
				{
					if (scheduled.size <= each.bytes.size())
					{
						each.type = scheduled.type;
						each.size = scheduled.size;
						std::memcpy(each.bytes.data(), scheduled.bytes.data(), scheduled.size);
					}
					break;
				}
			return LV2_WORKER_SUCCESS;
		}

		const void* propsExtension(const char* uri)
		{
			static const LV2_State_Interface state{propsSave, propsRestore};
			static const LV2_Worker_Interface worker{propsWork, nullptr, nullptr};
			const std::string_view which(uri);
			if (which == LV2_STATE__interface)
				return &state;
			if (which == LV2_WORKER__interface)
				return &worker;
			return nullptr;
		}

		// ---- The editor, which opens no window and lets the test play the user.

		Editor* g_editor = nullptr; // the open one

		LV2UI_Handle makeEditor(const LV2UI_Descriptor* /*descriptor*/, const char* /*plugin*/, const char* /*bundle*/,
			LV2UI_Write_Function write, LV2UI_Controller controller, LV2UI_Widget* widget,
			const LV2_Feature* const* features)
		{
			auto editor = std::make_unique<Editor>();
			editor->write = write;
			editor->controller = controller;
			editor->parent = reinterpret_cast<uintptr_t>(featureData(features, LV2_UI__parent));
			editor->map = static_cast<const LV2_URID_Map*>(featureData(features, LV2_URID__map));
			editor->touch = static_cast<const LV2UI_Touch*>(featureData(features, LV2_UI__touch));
			const auto* const map = static_cast<const LV2UI_Port_Map*>(featureData(features, LV2_UI__portMap));
			editor->gainPort = map->port_index(map->handle, "gain");
			editor->unknownPort = map->port_index(map->handle, "no such port");
			const auto* const resize = static_cast<const LV2UI_Resize*>(featureData(features, LV2_UI__resize));
			resize->ui_resize(resize->handle, 320, 200);
			*widget = nullptr;
			return g_editor = editor.release();
		}

		void deleteEditor(LV2UI_Handle handle)
		{
			g_editor = nullptr;
			const std::unique_ptr<Editor> editor(static_cast<Editor*>(handle));
		}

		void portEvent(LV2UI_Handle handle, uint32_t port, uint32_t size, uint32_t format, const void* buffer)
		{
			auto& editor = *static_cast<Editor*>(handle);
			if (format == 0 && size == sizeof(float) && port < g_ports)
			{
				std::memcpy(&editor.values[port], buffer, sizeof(float));
			}
			else if (format != 0)
			{
				const auto* const bytes = static_cast<const uint8_t*>(buffer);
				editor.atom.assign(bytes, bytes + size);
				editor.atomPort = port;
				editor.atomFormat = format;
			}
		}

		const void* editorExtension(const char* uri)
		{
			static const LV2UI_Idle_Interface idle{[](LV2UI_Handle handle)
				{
					auto& editor = *static_cast<Editor*>(handle);
					++editor.idles;
					return editor.closing ? 1 : 0;
				}};
			static const LV2UI_Resize resize{nullptr, [](LV2UI_Feature_Handle handle, int width, int height)
				{
					auto& editor = *static_cast<Editor*>(handle);
					editor.width = width;
					editor.height = height;
					return 0;
				}};
			if (std::string_view(uri) == LV2_UI__idleInterface)
				return &idle;
			return std::string_view(uri) == LV2_UI__resize ? &resize : nullptr;
		}
	}
}

// NOLINTBEGIN(readability-identifier-naming): LV2's entry points
extern "C"
{
	__attribute__((visibility("default"))) const LV2_Descriptor* lv2_descriptor(uint32_t index)
	{
		using namespace gnubase::lv2test;
		static const std::array<LV2_Descriptor, 3> descriptors{
			{{"urn:gnubase:test:effect", makeEffect, [](LV2_Handle instance, uint32_t port, void* data)
				 { static_cast<Effect*>(instance)->ports[port] = static_cast<float*>(data); }, nullptr, runEffect,
				 nullptr,
				 [](LV2_Handle instance) { const std::unique_ptr<Effect> effect(static_cast<Effect*>(instance)); },
				 [](const char*) -> const void* { return nullptr; }},
				{"urn:gnubase:test:synth", makeSynth, [](LV2_Handle instance, uint32_t port, void* data)
					{ static_cast<Synth*>(instance)->ports[port] = data; },
					[](LV2_Handle instance) { const Exclusive call(instance); }, runSynth,
					[](LV2_Handle instance) { const Exclusive call(instance); }, [](LV2_Handle instance)
					{ const std::unique_ptr<Synth> synth(static_cast<Synth*>(instance)); }, synthExtension},
				{"urn:gnubase:test:props", makeProps, [](LV2_Handle instance, uint32_t port, void* data)
					{ static_cast<Props*>(instance)->ports[port] = data; }, nullptr, runProps, nullptr,
					[](LV2_Handle instance) { const std::unique_ptr<Props> props(static_cast<Props*>(instance)); },
					propsExtension}}};
		return index < descriptors.size() ? &descriptors[index] : nullptr;
	}

	__attribute__((visibility("default"))) const LV2UI_Descriptor* lv2ui_descriptor(uint32_t index)
	{
		using namespace gnubase::lv2test;
		static const LV2UI_Descriptor descriptor{
			"urn:gnubase:test:effect-ui", makeEditor, deleteEditor, portEvent, editorExtension};
		return index == 0 ? &descriptor : nullptr;
	}

	__attribute__((visibility("default"))) gnubase::lv2test::Editor* gnubaseTestEditor()
	{
		return gnubase::lv2test::g_editor;
	}

	__attribute__((visibility("default"))) gnubase::lv2test::Hooks* gnubaseTestHooks()
	{
		return &gnubase::lv2test::g_hooks;
	}
}
// NOLINTEND(readability-identifier-naming)
