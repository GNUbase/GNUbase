// SPDX-License-Identifier: GPL-3.0-or-later
// A libjack for the tests of the JACK MIDI backend, without a server: a client sees two ports of the ALSA sequencer
// bridge, as PipeWire's session manager names them, and two of an application. CMake builds it twice, as PipeWire's
// JACK layer (GNUBASE_FAKE_JACK_IS_PIPEWIRE) and as jackd2's library, which differ in the version string only.
#include <jack/jack.h>
#include <jack/midiport.h>

#include <array>

namespace
{
	const std::array<const char*, 3> g_outputs{
		"Midi-Bridge:Keys:(capture_0) Keys MIDI 1", "Synth:midi_out", nullptr}; // GNUbase's inputs
	const std::array<const char*, 3> g_inputs{"Midi-Bridge:Keys:(playback_0) Keys MIDI 1", "Synth:midi_in", nullptr};
	int g_client = 0; // what the opaque handles point to
	int g_port = 0;
	// Every function that only has to succeed.
	template <typename... Arguments> int succeed(Arguments... /*arguments*/)
	{
		return 0;
	}
}

extern "C"
{
	jack_client_t* jack_client_open(const char* /*name*/, jack_options_t /*options*/, jack_status_t* /*status*/, ...)
	{
		return reinterpret_cast<jack_client_t*>(&g_client);
	}
	char* jack_get_client_name(jack_client_t* /*client*/)
	{
		static std::array<char, 13> name{"gnubase-midi"};
		return name.data();
	}
	const char* jack_get_version_string()
	{
#ifdef GNUBASE_FAKE_JACK_IS_PIPEWIRE
		return "3.0.0.0 (using PipeWire 1.4.0)";
#else
		return "1.9.22";
#endif
	}
	const char** jack_get_ports(
		jack_client_t* /*client*/, const char* /*name*/, const char* /*type*/, unsigned long flags)
	{
		return const_cast<const char**>((flags & JackPortIsOutput) != 0 ? g_outputs.data() : g_inputs.data());
	}
	void jack_free(void* /*memory*/)
	{
	}
	jack_port_t* jack_port_register(jack_client_t* /*client*/, const char* /*name*/, const char* /*type*/,
		unsigned long /*flags*/, unsigned long /*size*/)
	{
		return reinterpret_cast<jack_port_t*>(&g_port);
	}
	const char* jack_port_name(const jack_port_t* /*port*/)
	{
		return "gnubase-midi:in_1";
	}
	jack_port_t* jack_port_by_name(jack_client_t* /*client*/, const char* /*name*/)
	{
		return reinterpret_cast<jack_port_t*>(&g_port);
	}
	void* jack_port_get_buffer(jack_port_t* /*port*/, jack_nframes_t /*frames*/)
	{
		return nullptr;
	}
	void jack_port_get_latency_range(
		jack_port_t* /*port*/, jack_latency_callback_mode_t /*mode*/, jack_latency_range_t* /*range*/)
	{
	}
	void jack_on_info_shutdown(jack_client_t* /*client*/, JackInfoShutdownCallback /*callback*/, void* /*data*/)
	{
	}
	void jack_set_error_function(void (* /*callback*/)(const char*))
	{
	}
	void jack_set_info_function(void (* /*callback*/)(const char*))
	{
	}
	void jack_midi_clear_buffer(void* /*buffer*/)
	{
	}
	uint32_t jack_midi_get_event_count(void* /*buffer*/)
	{
		return 0;
	}
	jack_nframes_t jack_get_buffer_size(jack_client_t* /*client*/)
	{
		return 256;
	}
	jack_nframes_t jack_get_sample_rate(jack_client_t* /*client*/)
	{
		return 48000;
	}
	int jack_activate(jack_client_t* client)
	{
		return succeed(client);
	}
	int jack_deactivate(jack_client_t* client)
	{
		return succeed(client);
	}
	int jack_client_close(jack_client_t* client)
	{
		return succeed(client);
	}
	int jack_connect(jack_client_t* client, const char* /*source*/, const char* /*destination*/)
	{
		return succeed(client);
	}
	int jack_port_unregister(jack_client_t* client, jack_port_t* port)
	{
		return succeed(client, port);
	}
	int jack_midi_event_get(jack_midi_event_t* event, void* buffer, uint32_t index)
	{
		return succeed(event, buffer, index);
	}
	int jack_midi_event_write(void* buffer, jack_nframes_t time, const jack_midi_data_t* data, size_t size)
	{
		return succeed(buffer, time, data, size);
	}
	int jack_set_buffer_size(jack_client_t* client, jack_nframes_t frames)
	{
		return succeed(client, frames);
	}
	int jack_set_latency_callback(jack_client_t* client, JackLatencyCallback callback, void* arg)
	{
		return succeed(client, callback, arg);
	}
	int jack_set_port_registration_callback(jack_client_t* client, JackPortRegistrationCallback callback, void* arg)
	{
		return succeed(client, callback, arg);
	}
	int jack_set_process_callback(jack_client_t* client, JackProcessCallback callback, void* arg)
	{
		return succeed(client, callback, arg);
	}
	int jack_set_sample_rate_callback(jack_client_t* client, JackSampleRateCallback callback, void* arg)
	{
		return succeed(client, callback, arg);
	}
	int jack_set_xrun_callback(jack_client_t* client, JackXRunCallback callback, void* arg)
	{
		return succeed(client, callback, arg);
	}
}
