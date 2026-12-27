// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/winmm.h"

#include "platform/log.h"
#include "platform/midi/sysex.h"
#include "platform/winutf8.h"

#include <cfgmgr32.h>
#include <mmeapi.h>
// After mmeapi.h, whose types it uses.
#include <mmddk.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::midi
{
	namespace
	{
		// A port as WinMM lists it now: WinMM's index changes when devices come and go, the id doesn't.
		struct Listed
		{
			std::string id;
			std::string name;
			UINT index = 0;
		};

		std::wstring lowerCase(std::wstring text)
		{
			std::transform(text.begin(), text.end(), text.begin(),
				[](wchar_t character) { return static_cast<wchar_t>(std::towlower(character)); });
			return text;
		}

		std::vector<Listed> list(bool input)
		{
			std::vector<Listed> ports;
			std::map<std::string, int> named; // ports so far per name
			const UINT count = input ? midiInGetNumDevs() : midiOutGetNumDevs();
			for (UINT i = 0; i < count; ++i)
			{
				std::string name;
				if (input)
				{
					MIDIINCAPSW caps{};
					if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
						continue;
					name = utf8(caps.szPname);
				}
				else
				{
					MIDIOUTCAPSW caps{};
					if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
						continue;
					name = utf8(caps.szPname);
				}
				const int number = ++named[name];
				ports.push_back({number == 1 ? name : name + " #" + std::to_string(number), name, i});
			}
			return ports;
		}

		// The device interface of a port, in lower case: unlike the name, no two devices share it. Empty if the driver
		// doesn't tell.
		std::wstring interfaceOf(UINT index, bool input)
		{
			const auto ask = [index, input](UINT message, void* answer, DWORD_PTR size)
			{
				const auto to = reinterpret_cast<DWORD_PTR>(answer);
				// NOLINTBEGIN(performance-no-int-to-ptr): WinMM takes a port's index as its handle
				const MMRESULT result = input
					? midiInMessage(reinterpret_cast<HMIDIIN>(static_cast<UINT_PTR>(index)), message, to, size)
					: midiOutMessage(reinterpret_cast<HMIDIOUT>(static_cast<UINT_PTR>(index)), message, to, size);
				// NOLINTEND(performance-no-int-to-ptr)
				return result == MMSYSERR_NOERROR;
			};
			ULONG size = 0; // in bytes, with the terminating zero
			if (!ask(DRV_QUERYDEVICEINTERFACESIZE, &size, 0) || size < sizeof(wchar_t))
				return {};
			std::wstring path(size / sizeof(wchar_t), L'\0');
			if (!ask(DRV_QUERYDEVICEINTERFACE, path.data(), size))
				return {};
			return lowerCase(path.c_str());
		}

		UINT indexOf(const std::string& id, bool input)
		{
			for (const Listed& port : list(input))
				if (port.id == id)
					return port.index;
			throw std::runtime_error(std::string(input ? "no MIDI input " : "no MIDI output ") + id);
		}

		std::runtime_error failure(const std::string& what, MMRESULT result, bool input)
		{
			std::array<wchar_t, MAXERRORLENGTH> text{};
			if (input)
				midiInGetErrorTextW(result, text.data(), static_cast<UINT>(text.size()));
			else
				midiOutGetErrorTextW(result, text.data(), static_cast<UINT>(text.size()));
			return std::runtime_error(what + ": " + utf8(text.data()));
		}

		class WinmmInput : public Input
		{
		public:
			WinmmInput(UINT index, Receiver receiver) : m_receiver(std::move(receiver))
			{
				MMRESULT result = midiInOpen(&m_handle, index, reinterpret_cast<DWORD_PTR>(&WinmmInput::received),
					reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
				if (result != MMSYSERR_NOERROR)
					throw failure("cannot open the MIDI input", result, true);
				// Each buffer goes to midiInAddBuffer prepared: Windows refuses an unprepared one with
				// MIDIERR_UNPREPARED, and no input would open at all.
				for (size_t i = 0; i < m_sysexHeaders.size(); ++i)
				{
					MIDIHDR& header = m_sysexHeaders[i];
					header.lpData = reinterpret_cast<LPSTR>(m_sysexBuffers[i].data());
					header.dwBufferLength = static_cast<DWORD>(m_sysexBuffers[i].size());
					header.dwUser = i; // which buffer this header carries
					result = midiInPrepareHeader(m_handle, &header, sizeof(header));
					if (result == MMSYSERR_NOERROR)
					{
						++m_prepared;
						result = midiInAddBuffer(m_handle, &header, sizeof(header));
					}
					if (result != MMSYSERR_NOERROR)
					{
						close();
						throw failure("cannot post a SysEx buffer to the MIDI input", result, true);
					}
				}
				result = midiInStart(m_handle);
				if (result != MMSYSERR_NOERROR)
				{
					close();
					throw failure("cannot start the MIDI input", result, true);
				}
			}

			~WinmmInput() override { close(); }

			WinmmInput(const WinmmInput&) = delete;
			WinmmInput& operator=(const WinmmInput&) = delete;

		private:
			// Stops the input, hands the posted buffers back, unprepares them and closes the port. Also on the way out
			// of the constructor, where only the first m_prepared headers were prepared.
			void close() noexcept
			{
				m_closing.store(true, std::memory_order_release); // the callback adds no buffer again from now on
				midiInStop(m_handle);
				midiInReset(m_handle); // hands every posted buffer back through the callback, which drops it now
				for (size_t i = 0; i < m_prepared; ++i)
					midiInUnprepareHeader(m_handle, &m_sysexHeaders[i], sizeof(MIDIHDR));
				midiInClose(m_handle); // no callback comes after this, so the instance may go
				m_handle = nullptr;
			}

			// WinMM's thread. Short messages come as MIM_DATA; a SysEx as MIM_LONGDATA in the buffers posted above.
			static void CALLBACK received(
				HMIDIIN handle, UINT message, DWORD_PTR instance, DWORD_PTR packed, DWORD_PTR /*milliseconds*/)
			{
				// NOLINTNEXTLINE(performance-no-int-to-ptr): WinMM hands the instance back as an integer
				WinmmInput& self = *reinterpret_cast<WinmmInput*>(instance);
				if (self.m_closing.load(std::memory_order_acquire))
					return; // closing: the buffers come back through here once and aren't posted again
				const HostTime time = hostTime(); // finer than WinMM's milliseconds
				if (message == MIM_DATA)
				{
					audio::MidiMessage midi;
					midi.bytes = {static_cast<uint8_t>(packed), static_cast<uint8_t>(packed >> 8U),
						static_cast<uint8_t>(packed >> 16U)};
					const int size = messageSize(midi.bytes[0]);
					if (size == 0)
						return;
					midi.size = static_cast<uint8_t>(size);
					for (size_t i = midi.size; i < midi.bytes.size(); ++i)
						midi.bytes[i] = 0;
					self.m_receiver(midi, time);
					return;
				}
				if (message != MIM_LONGDATA && message != MIM_LONGERROR)
					return;
				MIDIHDR* header = reinterpret_cast<MIDIHDR*>(packed);
				if (message == MIM_LONGDATA)
					self.takeSysex(*header, time);
				else
					self.m_sysex.abort(); // the driver dropped part of it: the message is lost
				// The buffer is done; post it again for the next SysEx — not when it came back empty, as on a reset.
				if (header->dwBytesRecorded > 0)
				{
					header->dwBytesRecorded = 0;
					midiInAddBuffer(handle, header, sizeof(MIDIHDR));
				}
			}

			// Assembles one header's chunk into whole SysEx messages with m_sysex and sends each once its F7 came:
			// WinMM delivers a whole SysEx in one header when it fits, but a longer one may come in pieces.
			void takeSysex(const MIDIHDR& header, HostTime time)
			{
				const std::array<uint8_t, g_sysexBuffer>& buffer = m_sysexBuffers[static_cast<size_t>(header.dwUser)];
				const size_t recorded = std::min<size_t>(header.dwBytesRecorded, buffer.size());
				m_sysex.take(buffer.data(), recorded,
					[this, time](const audio::MidiMessage& message) { m_receiver(message, time); });
			}

			static constexpr size_t g_sysexBuffers = 4;
			static constexpr size_t g_sysexBuffer = 512; // bytes per posted SysEx header

			HMIDIIN m_handle = nullptr;
			Receiver m_receiver;
			std::atomic<bool> m_closing{false}; // set before the reset that hands the buffers back
			size_t m_prepared = 0;              // headers midiInPrepareHeader took, of m_sysexHeaders
			std::array<std::array<uint8_t, g_sysexBuffer>, g_sysexBuffers> m_sysexBuffers{};
			std::array<MIDIHDR, g_sysexBuffers> m_sysexHeaders{};
			SysexStream m_sysex; // the SysEx the posted headers' chunks assemble to
		};

		// WinMM sends at once; a thread sends what is scheduled for later.
		class WinmmOutput : public Output
		{
		public:
			explicit WinmmOutput(UINT index)
			{
				const MMRESULT result = midiOutOpen(&m_handle, index, 0, 0, CALLBACK_NULL);
				if (result != MMSYSERR_NOERROR)
					throw failure("cannot open the MIDI output", result, false);
				m_thread = std::thread([this] { run(); });
			}

			~WinmmOutput() override
			{
				{
					const std::scoped_lock lock(m_mutex);
					m_stopping = true;
				}
				m_wake.notify_one();
				m_thread.join();
				midiOutReset(m_handle);
				midiOutClose(m_handle);
			}

			WinmmOutput(const WinmmOutput&) = delete;
			WinmmOutput& operator=(const WinmmOutput&) = delete;

			void send(const audio::MidiMessage& message, HostTime time) override
			{
				{
					const std::scoped_lock lock(m_mutex);
					if (time <= hostTime())
					{
						sendNow(message);
						return;
					}
					m_scheduled.emplace(time, message);
				}
				m_wake.notify_one();
			}

			void flush(HostTime until) override
			{
				std::unique_lock lock(m_mutex);
				m_sent.wait_for(
					lock, std::chrono::nanoseconds(until - hostTime()), [this] { return m_scheduled.empty(); });
			}

		private:
			// With m_mutex held.
			void sendNow(const audio::MidiMessage& message)
			{
				if (message.bytes[0] == 0xf0) // a SysEx goes out as one long message
				{
					MIDIHDR header{};
					header.lpData = reinterpret_cast<LPSTR>(const_cast<uint8_t*>(message.bytes.data()));
					header.dwBufferLength = message.size;
					header.dwBytesRecorded = message.size;
					if (midiOutPrepareHeader(m_handle, &header, sizeof(header)) != MMSYSERR_NOERROR)
						return;
					if (midiOutLongMsg(m_handle, &header, sizeof(header)) != MMSYSERR_NOERROR)
						midiOutUnprepareHeader(m_handle, &header, sizeof(header));
					else
					{
						// The header must stay valid until the driver is done with it. One that never gives it
						// back, e.g. after its device was unplugged, would hold this port's lock forever: give up
						// after a second and reset, which returns the buffers.
						const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(1);
						while (midiOutUnprepareHeader(m_handle, &header, sizeof(header)) == MIDIERR_STILLPLAYING)
						{
							if (std::chrono::steady_clock::now() >= giveUp)
							{
								midiOutReset(m_handle);
								midiOutUnprepareHeader(m_handle, &header, sizeof(header));
								break;
							}
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
						}
					}
					return;
				}
				const DWORD packed =
					message.bytes[0] | (DWORD{message.bytes[1]} << 8U) | (DWORD{message.bytes[2]} << 16U);
				midiOutShortMsg(m_handle, packed);
			}

			void run()
			{
				std::unique_lock lock(m_mutex);
				while (!m_stopping)
				{
					if (m_scheduled.empty())
					{
						m_wake.wait(lock);
						continue;
					}
					const auto next = m_scheduled.begin();
					const HostTime now = hostTime();
					if (next->first > now)
					{
						m_wake.wait_for(lock, std::chrono::nanoseconds(next->first - now));
						continue;
					}
					sendNow(next->second);
					m_scheduled.erase(next);
					if (m_scheduled.empty())
						m_sent.notify_all();
				}
			}

			HMIDIOUT m_handle = nullptr;
			std::mutex m_mutex; // guards everything below and the handle's use
			std::condition_variable m_wake;
			std::condition_variable m_sent; // nothing is scheduled any more
			std::multimap<HostTime, audio::MidiMessage> m_scheduled;
			bool m_stopping = false;
			std::thread m_thread;
		};

		class WinmmBackend : public Backend
		{
		public:
			WinmmBackend() = default;

			~WinmmBackend() override
			{
				if (m_notification != nullptr)
					CM_Unregister_Notification(m_notification);
			}

			WinmmBackend(const WinmmBackend&) = delete;
			WinmmBackend& operator=(const WinmmBackend&) = delete;

			std::string name() const override { return "winmm"; }

			std::vector<PortInfo> ports() override
			{
				watch();
				std::vector<PortInfo> ports;
				for (const bool input : {true, false})
					for (const Listed& port : list(input))
					{
						// A device that comes back at the same USB port has its old interface again, so how often that
						// went is part of it. A listing before its removal was reported is followed by another one.
						const std::wstring path = interfaceOf(port.index, input);
						const std::scoped_lock lock(m_removedMutex);
						const auto removed = m_removed.find(path);
						ports.push_back({port.id, port.name, input, false,
							utf8(path.c_str()) + ' ' +
								std::to_string(removed == m_removed.end() ? 0 : removed->second)});
					}
				return ports;
			}

			std::unique_ptr<Input> openInput(const std::string& id, Receiver receiver) override
			{
				return std::make_unique<WinmmInput>(indexOf(id, true), std::move(receiver));
			}

			std::unique_ptr<Output> openOutput(const std::string& id) override
			{
				return std::make_unique<WinmmOutput>(indexOf(id, false));
			}

		private:
			// From the first listing on, any device interface that comes or goes may be a MIDI port.
			void watch()
			{
				if (m_notification != nullptr)
					return;
				CM_NOTIFY_FILTER filter{};
				filter.cbSize = sizeof(filter);
				filter.Flags = CM_NOTIFY_FILTER_FLAG_ALL_INTERFACE_CLASSES;
				filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
				if (CM_Register_Notification(&filter, this, &WinmmBackend::changed, &m_notification) != CR_SUCCESS)
				{
					m_notification = nullptr;
					logging::warning("WinMM won't notice MIDI devices plugged in or out");
				}
			}

			static DWORD CALLBACK changed(HCMNOTIFICATION /*notification*/, PVOID context, CM_NOTIFY_ACTION action,
				PCM_NOTIFY_EVENT_DATA data, DWORD /*size*/)
			{
				auto& self = *static_cast<WinmmBackend*>(context);
				if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
				{
					const std::scoped_lock lock(self.m_removedMutex);
					++self.m_removed[lowerCase(data->u.DeviceInterface.SymbolicLink)];
				}
				if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL ||
					action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
					self.portsChanged();
				return ERROR_SUCCESS;
			}

			HCMNOTIFICATION m_notification = nullptr;
			std::mutex m_removedMutex;             // guards m_removed
			std::map<std::wstring, int> m_removed; // how often each device interface went
		};
	}

	std::unique_ptr<Backend> makeWinmmBackend()
	{
		return std::make_unique<WinmmBackend>();
	}
}
