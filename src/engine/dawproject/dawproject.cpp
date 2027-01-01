// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dawproject/dawproject.h"
#include "engine/audio/automation.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/dawproject/noteexpressions.h"
#include "engine/document/automationtrim.h"
#include "engine/document/layered.h"
#include "engine/document/projectmodel.h"
#include "engine/document/renderinplace.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/processors/builtin.h"
#include "platform/files.h"
#include "platform/log.h"

#include <miniz.h>
#include <pugixml.hpp>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr const char* g_extensionEntry = "gnubase.json";
		constexpr int g_extensionFormat = 1;
		// A project's preview (reference manual pp. 132-133): our entry, with a fixed header and then the interleaved
		// 32-bit float samples. Little-endian, as every platform GNUbase runs on is.
		constexpr const char* g_previewEntry = "gnubase-preview";
		constexpr char g_previewMagic[4] = {'G', 'B', 'P', 'V'};
		constexpr std::uint32_t g_previewVersion = 1;
		constexpr size_t g_previewHeaderSize = 24; // magic, version, channels, sample rate, frames

		// The DAWproject expression of a controller type, or null for types it has none for.
		const char* expressionOf(ControllerType type)
		{
			switch (type)
			{
			case ControllerType::Control:
				return "channelController";
			case ControllerType::PitchBend:
				return "pitchBend";
			case ControllerType::ChannelPressure:
				return "channelPressure";
			case ControllerType::PolyPressure:
				return "polyPressure";
			case ControllerType::Program:
			case ControllerType::SysEx:
			case ControllerType::Articulation:
			case ControllerType::Registered:
			case ControllerType::Assignable:
			case ControllerType::Text:
			case ControllerType::Lyrics:
			case ControllerType::Smf:
			case ControllerType::Dynamics:
				return nullptr;
			}
			return nullptr;
		}

		bool controllerTypeOf(const std::string& expression, ControllerType& type)
		{
			for (const ControllerType candidate : {ControllerType::Control, ControllerType::PitchBend,
					 ControllerType::ChannelPressure, ControllerType::PolyPressure})
				if (expression == expressionOf(candidate))
				{
					type = candidate;
					return true;
				}
			return false;
		}

		// Automation lanes DAWproject can describe: the fader, mute and MIDI controllers. Instrument, plugin and
		// channel strip parameters stay in GNUbase's entry until plugin slots are written as devices (#72), and so
		// do the sends' pre/post switches, the direct routing switches and a cue send's level, which has no
		// destination of its own (its cue mix is a bus of another kind).
		bool exportable(const AutomationTarget& target)
		{
			return target.type != AutomationTargetType::Instrument && target.type != AutomationTargetType::Plugin &&
				target.type != AutomationTargetType::Strip && target.type != AutomationTargetType::PanLeft &&
				target.type != AutomationTargetType::PanRight && target.type != AutomationTargetType::MidiEffect &&
				target.type != AutomationTargetType::SendPreFader && target.type != AutomationTargetType::DirectRoute &&
				target.type != AutomationTargetType::CueSendLevel;
		}

		// The built-in effect a slot's plugin id names, or nullptr.
		const processors::BuiltinInfo* builtinPlugin(const std::string& plugin)
		{
			const processors::BuiltinInfo* info = processors::findBuiltinPlugin(plugin);
			return info != nullptr && !info->instrument ? info : nullptr;
		}

		// The format prefix of a plugin id ("clap" of "clap:<id>"), empty for none.
		std::string_view pluginFormat(const std::string& plugin)
		{
			const size_t colon = plugin.find(':');
			return colon == std::string::npos ? std::string_view() : std::string_view(plugin).substr(0, colon);
		}

		// The DAWproject element of a slot's plugin, or nullptr for a plugin the format can't name. Built-in devices
		// are DAWproject devices too, so other applications keep them with GNUbase's state blob.
		const char* deviceElement(const std::string& plugin)
		{
			if (builtinPlugin(plugin) != nullptr)
				return "BuiltinDevice";
			const std::string_view format = pluginFormat(plugin);
			if (format == "vst3")
				return "Vst3Plugin";
			if (format == "clap")
				return "ClapPlugin";
			if (format == "au")
				return "AuPlugin";
			if (format == "fst")
				return "Vst2Plugin";
			return nullptr;
		}

		// The plugin id prefix of a DAWproject plugin element, or nullptr for other devices.
		const char* pluginPrefix(std::string_view element)
		{
			if (element == "Vst3Plugin")
				return "vst3:";
			if (element == "ClapPlugin")
				return "clap:";
			if (element == "AuPlugin")
				return "au:";
			if (element == "Vst2Plugin")
				return "fst:";
			return nullptr;
		}

		// The extension of a plugin's state file: the format's own preset file (#72).
		const char* stateExtension(std::string_view format, const std::vector<uint8_t>& state)
		{
			if (format == "vst3")
				return ".vstpreset";
			if (format == "clap")
				return ".clap-preset";
			if (format == "au")
				return ".aupreset";
			if (format == "fst")
			{
				// The file says after eight bytes whether it has a bank of programs or one program.
				const std::string kind = state.size() < 12 ? "" : std::string(state.begin() + 8, state.begin() + 12);
				return kind == "FBCh" || kind == "FxBk" ? ".fxb" : ".fxp";
			}
			return ".state";
		}

		// A built-in parameter's unit as a DAWproject unit, which RealParameter requires; "linear" for the values that
		// have none there, such as milliseconds.
		const char* dawprojectUnit(const std::string& unit)
		{
			if (unit == "dB")
				return "decibel";
			if (unit == "Hz")
				return "hertz";
			if (unit == "s")
				return "seconds";
			if (unit == "%")
				return "percent";
			return "linear";
		}

		// DAWproject has only a channel count: the format for it, the widest one for more than 8 channels.
		ChannelFormat importedFormat(int audioChannels)
		{
			return defaultFormat(std::clamp(audioChannels, 1, g_maxFormatChannels));
		}

		// Channel volume and pan in DAWproject's units: a linear gain and 0 to 1 with the center at 0.5.
		double volumeToGain(double decibels)
		{
			return volumeGain(decibels);
		}

		// A gain as a volume up to the project's maximum.
		double gainToVolume(double gain, double maximum)
		{
			if (gain <= 0.0)
				return g_minChannelVolume;
			return std::clamp(20.0 * std::log10(gain), g_minChannelVolume, maximum);
		}

		double panToNormalized(double pan)
		{
			return (pan + 1.0) / 2.0;
		}

		double normalizedToPan(double value)
		{
			return std::clamp((value * 2.0) - 1.0, -1.0, 1.0);
		}

		// A number attribute, or fallback if it is missing or not a finite number such as "nan" or "inf".
		double finiteNumber(const pugi::xml_attribute& attribute, double fallback)
		{
			const double value = attribute.as_double(fallback);
			return std::isfinite(value) ? value : fallback;
		}

		// Curved segments become this many straight pieces in project.xml.
		constexpr int g_curvePieces = 8;

		// Whether a controller's number means something: the controller, or the pitch of poly pressure.
		bool usesNumber(ControllerType type)
		{
			return type == ControllerType::Control || type == ControllerType::PolyPressure;
		}

		// FNV-1a of project.xml: tells whether another application changed it since GNUbase wrote it.
		std::string checksum(const std::string& text)
		{
			uint64_t hash = 14695981039346656037ULL;
			for (const char c : text)
			{
				hash ^= static_cast<unsigned char>(c);
				hash *= 1099511628211ULL;
			}
			std::ostringstream hex;
			hex << std::hex << std::setw(16) << std::setfill('0') << hash;
			return hex.str();
		}

		std::filesystem::path pathOf(const std::string& utf8)
		{
			return std::filesystem::u8path(utf8);
		}

		std::vector<char> readBytes(const std::string& path)
		{
			const detail::File file = detail::openFile(path, "rb");
			if (!file)
				throw DawProjectError("can't read " + path + ": " + detail::lastError());
			std::vector<char> bytes;
			char buffer[65536];
			while (const size_t got = std::fread(buffer, 1, sizeof buffer, file.get()))
				bytes.insert(bytes.end(), buffer, buffer + got);
			if (std::ferror(file.get()) != 0) // such as a folder, which opens outside Windows
				throw DawProjectError("can't read " + path);
			return bytes;
		}

		// Moves a finished temporary file over the one at path, which a failure leaves as it was.
		void moveOver(const std::string& temporary, const std::string& path)
		{
			try
			{
				files::replaceDurably(pathOf(temporary), pathOf(path));
			}
			catch (const std::system_error& error)
			{
				throw DawProjectError("can't save " + path + ": " + error.code().message());
			}
		}

		class ZipWriter
		{
		public:
			explicit ZipWriter(std::string path) : m_path(std::move(path)), m_file(detail::openFile(m_path, "wb"))
			{
				if (!m_file)
					throw DawProjectError("can't create " + m_path + ": " + detail::lastError());
				if (mz_zip_writer_init_cfile(&m_zip, m_file.get(), 0) == MZ_FALSE)
					throw DawProjectError("can't create " + m_path);
				m_open = true;
			}

			~ZipWriter()
			{
				if (m_open)
					mz_zip_writer_end(&m_zip);
			}

			ZipWriter(const ZipWriter&) = delete;
			ZipWriter& operator=(const ZipWriter&) = delete;

			void add(const std::string& name, const void* data, size_t size, bool compress)
			{
				const mz_uint level = compress ? MZ_DEFAULT_LEVEL : MZ_NO_COMPRESSION;
				// No lock: miniz is built without time stamps (MINIZ_NO_TIME), as it would take them from localtime(),
				// whose static result projects saved at the same time would race for outside Windows.
				if (mz_zip_writer_add_mem(&m_zip, name.c_str(), data, size, level) == MZ_FALSE)
					throw DawProjectError("can't write " + name + " into " + m_path);
			}

			void add(const std::string& name, const std::string& text) { add(name, text.data(), text.size(), true); }

			void finish()
			{
				const bool done = mz_zip_writer_finalize_archive(&m_zip) != MZ_FALSE;
				mz_zip_writer_end(&m_zip);
				m_open = false;
				if (!detail::closeFile(m_file) || !done)
					throw DawProjectError("can't complete " + m_path);
			}

		private:
			std::string m_path;
			detail::File m_file;
			mz_zip_archive m_zip{};
			bool m_open = false;
		};

		// The CRC-32s of the files that loads of this run extracted or compared, by path, with the size and write time
		// they had then: a file that still has both isn't read again, so loading a project or a track preset again
		// doesn't read every file it extracted before (#1827). Loads run on several threads, as jobs do.
		// ponytail: in memory, so the first load after a start reads them; an index file would keep them longer.
		struct KnownCrc
		{
			std::uintmax_t size = 0;
			std::filesystem::file_time_type written;
			mz_ulong crc = 0;
		};

		struct KnownCrcs
		{
			std::mutex mutex;
			std::map<std::string, KnownCrc> files;
		};

		KnownCrcs& knownCrcs()
		{
			static KnownCrcs known;
			return known;
		}

		std::optional<mz_ulong> knownCrc(
			const std::string& path, std::uintmax_t size, std::filesystem::file_time_type written)
		{
			KnownCrcs& known = knownCrcs();
			const std::scoped_lock lock(known.mutex);
			const auto found = known.files.find(path);
			if (found == known.files.end() || found->second.size != size || found->second.written != written)
				return std::nullopt;
			return found->second.crc;
		}

		void rememberCrc(
			const std::string& path, std::uintmax_t size, std::filesystem::file_time_type written, mz_ulong crc)
		{
			KnownCrcs& known = knownCrcs();
			const std::scoped_lock lock(known.mutex);
			known.files[path] = {size, written, crc};
		}

		class ZipReader
		{
		public:
			explicit ZipReader(std::string path) : m_path(std::move(path)), m_file(detail::openFile(m_path, "rb"))
			{
				if (!m_file)
					throw DawProjectError("can't open " + m_path + ": " + detail::lastError());
				if (mz_zip_reader_init_cfile(&m_zip, m_file.get(), 0, 0) == MZ_FALSE)
					throw DawProjectError("can't read " + m_path + ": not a DAWproject file");
				m_open = true;
			}

			~ZipReader()
			{
				if (m_open)
					mz_zip_reader_end(&m_zip);
			}

			ZipReader(const ZipReader&) = delete;
			ZipReader& operator=(const ZipReader&) = delete;

			bool contains(const std::string& name)
			{
				return mz_zip_reader_locate_file(&m_zip, name.c_str(), nullptr, 0) >= 0;
			}

			// Whether the file has an entry of exactly that name, in that case: one of the entries a save wrote, which
			// another entry of the same name in another case mustn't stand in for (#871).
			bool containsExactly(const std::string& name)
			{
				return mz_zip_reader_locate_file(&m_zip, name.c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE) >= 0;
			}

			std::string text(const std::string& name)
			{
				size_t size = 0;
				void* data = mz_zip_reader_extract_to_heap(&m_zip, locate(name), &size, 0);
				if (data == nullptr)
					throw DawProjectError("can't read " + name + " in " + m_path);
				std::string text(static_cast<const char*>(data), size);
				mz_free(data);
				return text;
			}

			// Whether an entry is in the folder.
			bool containsFolder(const std::string& folder)
			{
				for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&m_zip); ++i)
				{
					mz_zip_archive_file_stat stat{};
					if (mz_zip_reader_file_stat(&m_zip, i, &stat) != MZ_FALSE &&
						std::string_view(std::data(stat.m_filename)).substr(0, folder.size() + 1) == folder + "/")
						return true;
				}
				return false;
			}

			// Whether target has the entry's content already: its size and CRC-32. Extracting over such a file would
			// fail or cut it short under a reader that plays it, as when the same track preset loads again (#1503).
			bool holds(const std::string& name, const std::string& target)
			{
				mz_zip_archive_file_stat stat{};
				std::error_code error;
				const std::filesystem::path path = std::filesystem::u8path(target);
				if (mz_zip_reader_file_stat(&m_zip, locate(name), &stat) == MZ_FALSE ||
					std::filesystem::file_size(path, error) != stat.m_uncomp_size || error)
					return false;
				// Read before the file, so that a change while it is read gives it another time for the next load.
				const std::filesystem::file_time_type written = std::filesystem::last_write_time(path, error);
				if (error)
					return false;
				if (const std::optional<mz_ulong> known = knownCrc(target, stat.m_uncomp_size, written))
					return *known == stat.m_crc32;
				const detail::File file = detail::openFile(target, "rb");
				if (!file)
					return false;
				mz_ulong crc = MZ_CRC32_INIT;
				std::vector<unsigned char> buffer(size_t{1} << 16);
				size_t read = 0;
				while ((read = std::fread(buffer.data(), 1, buffer.size(), file.get())) > 0)
					crc = mz_crc32(crc, buffer.data(), read);
				if (std::ferror(file.get()) != 0)
					return false;
				rememberCrc(target, stat.m_uncomp_size, written, crc);
				return crc == stat.m_crc32;
			}

			std::vector<char> bytes(const std::string& name)
			{
				size_t size = 0;
				void* data = mz_zip_reader_extract_to_heap(&m_zip, locate(name), &size, 0);
				if (data == nullptr)
					throw DawProjectError("can't read " + name + " in " + m_path);
				std::vector<char> content(static_cast<const char*>(data), static_cast<const char*>(data) + size);
				mz_free(data);
				return content;
			}

			void extract(const std::string& name, const std::string& target)
			{
				const mz_uint index = locate(name);
				{
					const detail::File file = detail::openFile(target, "wb");
					if (!file)
						throw DawProjectError("can't create " + target + ": " + detail::lastError());
					if (mz_zip_reader_extract_to_cfile(&m_zip, index, file.get(), 0) == MZ_FALSE ||
						std::fflush(file.get()) != 0)
						throw DawProjectError("can't extract " + name + " from " + m_path);
				}
				// Closed, so that the write time is the one the next load sees.
				mz_zip_archive_file_stat stat{};
				std::error_code error;
				const std::filesystem::file_time_type written =
					std::filesystem::last_write_time(std::filesystem::u8path(target), error);
				if (mz_zip_reader_file_stat(&m_zip, index, &stat) != MZ_FALSE && !error)
					rememberCrc(target, stat.m_uncomp_size, written, stat.m_crc32);
			}

		private:
			// The entry of that name: the one in the same case if there is one, so that of entries that differ only in
			// case each is found by its own name, as a build before #871 saved media files (audio/Kick.wav and
			// audio/kick.wav); else one in another case, as other applications may refer to their entries.
			mz_uint locate(const std::string& name)
			{
				int index = mz_zip_reader_locate_file(&m_zip, name.c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
				if (index < 0)
					index = mz_zip_reader_locate_file(&m_zip, name.c_str(), nullptr, 0);
				if (index < 0)
					throw DawProjectError(m_path + " has no " + name);
				return static_cast<mz_uint>(index);
			}

			std::string m_path;
			detail::File m_file;
			mz_zip_archive m_zip{};
			bool m_open = false;
		};

		// The entry's content: the header, then the interleaved samples as they are.
		std::vector<char> previewBytes(const DawProjectPreview& preview)
		{
			const auto frames =
				static_cast<std::uint64_t>(preview.samples.size() / static_cast<size_t>(preview.channels));
			std::vector<char> bytes(g_previewHeaderSize + (preview.samples.size() * sizeof(float)));
			std::memcpy(bytes.data(), g_previewMagic, sizeof g_previewMagic);
			size_t offset = sizeof g_previewMagic;
			const auto put = [&bytes, &offset](const void* data, size_t size)
			{
				std::memcpy(bytes.data() + offset, data, size);
				offset += size;
			};
			put(&g_previewVersion, sizeof g_previewVersion);
			const auto channels = static_cast<std::uint32_t>(preview.channels);
			put(&channels, sizeof channels);
			const auto rate = static_cast<std::uint32_t>(std::lround(preview.sampleRate));
			put(&rate, sizeof rate);
			put(&frames, sizeof frames);
			std::memcpy(bytes.data() + offset, preview.samples.data(), preview.samples.size() * sizeof(float));
			return bytes;
		}

		// None if the entry's header is missing, another version or inconsistent with its size.
		std::optional<DawProjectPreview> previewFromBytes(const std::vector<char>& bytes)
		{
			if (bytes.size() < g_previewHeaderSize || std::memcmp(bytes.data(), g_previewMagic, 4) != 0)
				return std::nullopt;
			size_t offset = 4;
			const auto get = [&bytes, &offset](void* data, size_t size) -> bool
			{
				if (offset + size > bytes.size())
					return false;
				std::memcpy(data, bytes.data() + offset, size);
				offset += size;
				return true;
			};
			std::uint32_t version = 0;
			std::uint32_t channels = 0;
			std::uint32_t rate = 0;
			std::uint64_t frames = 0;
			if (!get(&version, sizeof version) || version != g_previewVersion || !get(&channels, sizeof channels) ||
				!get(&rate, sizeof rate) || !get(&frames, sizeof frames) || channels == 0 || channels > 8 ||
				rate == 0 || frames > (SIZE_MAX / sizeof(float)) / channels)
				return std::nullopt;
			const std::uint64_t expected = frames * channels;
			if (bytes.size() - offset != expected * sizeof(float))
				return std::nullopt;
			DawProjectPreview preview;
			preview.channels = static_cast<int>(channels);
			preview.sampleRate = static_cast<double>(rate);
			preview.samples.resize(static_cast<size_t>(expected));
			std::memcpy(preview.samples.data(), bytes.data() + offset, preview.samples.size() * sizeof(float));
			return preview;
		}

		double toBeats(time::Ticks ticks)
		{
			return static_cast<double>(ticks) / static_cast<double>(time::g_ticksPerQuarter);
		}

		time::Ticks fromBeats(double beats)
		{
			return std::llround(beats * static_cast<double>(time::g_ticksPerQuarter));
		}

		// The points of a piecewise linear map without those on the line through the points around them.
		std::vector<dsp::WarpPoint> withoutStraightPoints(const std::vector<dsp::WarpPoint>& points)
		{
			if (points.size() <= 2)
				return points;
			std::vector<dsp::WarpPoint> kept{points.front()};
			for (size_t i = 1; i + 1 < points.size(); ++i)
			{
				const dsp::WarpPoint& a = kept.back();
				const dsp::WarpPoint& b = points[i];
				const dsp::WarpPoint& c = points[i + 1];
				const double cross =
					((b.source - a.source) * (c.target - a.target)) - ((b.target - a.target) * (c.source - a.source));
				if (std::abs(cross) > 1e-4 * std::abs((c.source - a.source) * (c.target - a.target)))
					kept.push_back(b);
			}
			kept.push_back(points.back());
			return kept;
		}

		// The tempo and the time signatures in DAWproject's terms: the first tempo and signature in the transport, the
		// changes as the arrangement's tempo and time signature automation. project.xml has them, and so does a tempo
		// track file (#160).
		void writeTransport(pugi::xml_node root, const time::TempoMap& tempoMap, const time::SignatureMap& signatures)
		{
			pugi::xml_node transport = root.append_child("Transport");
			pugi::xml_node tempo = transport.append_child("Tempo");
			tempo.append_attribute("unit") = "bpm";
			tempo.append_attribute("value") = tempoMap.points().front().bpm;
			tempo.append_attribute("id") = "tempo";
			pugi::xml_node signature = transport.append_child("TimeSignature");
			const time::TimeSignature first = signatures.changes().front().signature;
			signature.append_attribute("numerator") = first.numerator;
			signature.append_attribute("denominator") = first.denominator;
			signature.append_attribute("id") = "signature";
		}

		void writeTempoAutomation(pugi::xml_node arrangement, const time::TempoMap& tempo)
		{
			const std::vector<time::TempoPoint>& points = tempo.points();
			if (points.size() < 2)
				return;
			pugi::xml_node automation = arrangement.append_child("TempoAutomation");
			automation.append_attribute("id") = "tempoAutomation";
			automation.append_attribute("unit") = "bpm";
			automation.append_child("Target").append_attribute("parameter") = "tempo";
			for (size_t i = 0; i < points.size(); ++i)
			{
				pugi::xml_node point = automation.append_child("RealPoint");
				point.append_attribute("time") = toBeats(points[i].position);
				point.append_attribute("value") = points[i].bpm;
				// DAWproject describes the curve from a point to the next one; GNUbase marks ramps on the next.
				const bool ramp = i + 1 < points.size() && points[i + 1].ramp;
				point.append_attribute("interpolation") = ramp ? "linear" : "hold";
			}
		}

		void writeSignatureAutomation(pugi::xml_node arrangement, const time::SignatureMap& signatures)
		{
			const std::vector<time::SignatureChange> changes = signatures.changes();
			if (changes.size() < 2)
				return;
			pugi::xml_node automation = arrangement.append_child("TimeSignatureAutomation");
			automation.append_attribute("id") = "signatureAutomation";
			automation.append_child("Target").append_attribute("parameter") = "signature";
			for (const time::SignatureChange& change : changes)
			{
				pugi::xml_node point = automation.append_child("TimeSignaturePoint");
				point.append_attribute("time") = toBeats(signatures.barStart(change.bar));
				point.append_attribute("numerator") = change.signature.numerator;
				point.append_attribute("denominator") = change.signature.denominator;
			}
		}

		// What writeTransport and the automation wrote, from the element above Transport and Arrangement.
		TempoTrackFile readTempoAndSignatures(const pugi::xml_node& root)
		{
			const pugi::xml_node transport = root.child("Transport");
			const double bpm = transport.child("Tempo").attribute("value").as_double(120.0);
			std::vector<time::TempoPoint> tempo{{0, bpm, false}};
			bool ramp = false;
			for (const pugi::xml_node point : root.child("Arrangement").child("TempoAutomation").children("RealPoint"))
			{
				const time::Ticks position = fromBeats(point.attribute("time").as_double());
				const double value = point.attribute("value").as_double(bpm);
				if (position <= 0)
					tempo.front().bpm = value;
				else
					tempo.push_back({position, value, ramp});
				ramp = std::string(point.attribute("interpolation").as_string("hold")) == "linear";
			}
			std::optional<time::TempoMap> tempoMap;
			try
			{
				tempoMap.emplace(tempo);
			}
			catch (const std::invalid_argument& error)
			{
				throw DawProjectError(std::string("the file's tempo or time signature is invalid: ") + error.what());
			}
			// The signature commands refuse bars past the longest possible project (#729), and so does a file: at the
			// lowest sample rate, as a tempo track file has none.
			const time::Ticks longest =
				tempoMap->toTicks(static_cast<double>(time::g_maxPosition) / g_lowestSampleRate);
			const char* const pastLongest =
				"the file's time signature is invalid: a bar is past the longest possible project";
			const pugi::xml_node signature = transport.child("TimeSignature");
			time::TimeSignature first{
				signature.attribute("numerator").as_int(4), signature.attribute("denominator").as_int(4)};
			std::vector<time::SignatureChange> changes{{0, first}};
			// Points are at beats; a signature changes at a bar, counted with the signature before it.
			double changeBeat = 0.0;
			for (const pugi::xml_node point :
				root.child("Arrangement").child("TimeSignatureAutomation").children("TimeSignaturePoint"))
			{
				const double beat = point.attribute("time").as_double();
				const time::TimeSignature next{
					point.attribute("numerator").as_int(4), point.attribute("denominator").as_int(4)};
				if (beat <= 0.0)
				{
					changes.front().signature = next;
					continue;
				}
				// Before its bar could overflow.
				if (!(beat * time::g_ticksPerQuarter <= static_cast<double>(longest)))
					throw DawProjectError(pastLongest);
				const time::TimeSignature previous = changes.back().signature;
				const double barBeats = previous.numerator * 4.0 / previous.denominator;
				if (!(barBeats > 0.0))
					throw DawProjectError("the file's time signature is invalid");
				const int64_t bar = changes.back().bar + std::llround((beat - changeBeat) / barBeats);
				if (bar > changes.back().bar)
				{
					changes.push_back({bar, next});
					changeBeat = beat;
				}
			}
			// The signature commands take numerators up to 99, and so does a file (#771); each bar starts within the
			// longest project, as signature.cpp counts them.
			time::Ticks start = 0;
			for (size_t i = 0; i < changes.size(); ++i)
			{
				if (changes[i].signature.numerator > 99)
					throw DawProjectError("the file's time signature is invalid: its numerator is above 99");
				if (i == 0)
					continue;
				const time::TimeSignature& previous = changes[i - 1].signature;
				const time::Ticks barLength = previous.denominator > 0
					? time::g_ticksPerQuarter * 4 * previous.numerator / previous.denominator
					: 0;
				if (barLength <= 0)
					throw DawProjectError("the file's time signature is invalid");
				if (changes[i].bar - changes[i - 1].bar > (longest - start) / barLength)
					throw DawProjectError(pastLongest);
				start += (changes[i].bar - changes[i - 1].bar) * barLength;
			}
			try
			{
				return {*tempoMap, time::SignatureMap(changes)};
			}
			catch (const std::invalid_argument& error)
			{
				throw DawProjectError(std::string("the file's tempo or time signature is invalid: ") + error.what());
			}
		}

		std::string xmlId(const char* prefix, ObjectId id)
		{
			return prefix + std::to_string(id);
		}

		// How project.xml refers to a media file it doesn't contain: relative to the project file if the media file
		// is in the project file's folder, so that the folder can move to another place or machine; otherwise where
		// it is.
		std::string referencePath(const std::string& media, const std::filesystem::path& fileFolder)
		{
			std::error_code error;
			const std::filesystem::path file = std::filesystem::absolute(pathOf(media), error).lexically_normal();
			if (error)
				return media;
			const std::filesystem::path relative = file.lexically_relative(fileFolder);
			if (relative.empty() || *relative.begin() == std::filesystem::path(".."))
				return media;
			return relative.generic_u8string();
		}

		// Writing project.xml.
		class Exporter
		{
		public:
			Exporter(const Project& project, bool embed, const std::filesystem::path& fileFolder)
				: m_project(project), m_embed(embed)
			{
				// Embedded files keep their names, made unique where two would collide. A file that isn't there to
				// embed is referred to by its absolute path, as a freeze file is (saveDawProject), so that a project or
				// a track preset with a missing file can still be saved (#1567). One that the file system can't say is
				// there, such as in a folder without permission, is embedded, and reading it fails the save (#1614).
				std::set<std::string> taken;
				const std::set<ObjectId> superseded = project.supersededMedia();
				for (const auto& [id, media] : project.media)
				{
					if (superseded.count(id) != 0)
						continue; // only undo brings it back: the file leaves it out (#2831)
					std::error_code error;
					if (embed && !std::filesystem::exists(pathOf(media.path), error) && !error)
					{
						const std::filesystem::path absolute = std::filesystem::absolute(pathOf(media.path), error);
						m_mediaPaths[id] = error ? media.path : absolute.lexically_normal().u8string();
						m_referenced.insert(id);
						continue;
					}
					if (!embed)
					{
						m_mediaPaths[id] = referencePath(media.path, fileFolder);
						continue;
					}
					// Unique in any case, as other applications may look the file's entries up in any case (#871).
					const std::string file = pathOf(media.path).filename().u8string();
					std::string name = "audio/" + file;
					for (int copy = 1; !taken.insert(foldedName(pathOf(name))).second; ++copy)
						name =
							"audio/" + std::to_string(id) + (copy > 1 ? "-" + std::to_string(copy) : "") + "-" + file;
					m_mediaPaths[id] = name;
				}
			}

			const std::map<ObjectId, std::string>& mediaPaths() const { return m_mediaPaths; }

			// The plugin states, by their path in the container: what the State elements of project.xml refer to
			// (#72). Always embedded, as DAWproject requires.
			const std::map<std::string, std::shared_ptr<const std::vector<uint8_t>>>& stateFiles() const
			{
				return m_stateFiles;
			}

			// Whether the file goes into the file, rather than being referred to where it is.
			bool embedded(ObjectId media) const { return m_embed && m_referenced.count(media) == 0; }

			// The paths of the media files that were to be embedded but are referred to, as they are missing.
			std::vector<std::string> missing() const
			{
				std::vector<std::string> paths;
				paths.reserve(m_referenced.size());
				for (const ObjectId id : m_referenced)
					paths.push_back(m_project.media.at(id).path);
				return paths;
			}

			std::string projectXml()
			{
				pugi::xml_document document;
				pugi::xml_node declaration = document.append_child(pugi::node_declaration);
				declaration.append_attribute("version") = "1.0";
				declaration.append_attribute("encoding") = "UTF-8";
				declaration.append_attribute("standalone") = "yes";
				pugi::xml_node root = document.append_child("Project");
				root.append_attribute("version") = "1.0";
				pugi::xml_node application = root.append_child("Application");
				application.append_attribute("name") = "GNUbase";
				application.append_attribute("version") = version();

				writeTransport(root, m_project.tempo, m_project.signatures);

				pugi::xml_node structure = root.append_child("Structure");
				for (const ObjectId id : m_project.tracks)
					writeTrack(structure, m_project.trackById.at(id));
				// The main mix first: other applications take the first master channel as their main output.
				std::vector<const Bus*> masters;
				for (const Bus& bus : m_project.busses)
					if (bus.direction == BusDirection::Output && bus.parent == 0)
						masters.insert(bus.mainMix ? masters.begin() : masters.end(), &bus);
				for (const Bus* bus : masters)
				{
					pugi::xml_node track = structure.append_child("Track");
					track.append_attribute("id") = xmlId("ot", bus->id).c_str();
					track.append_attribute("name") = bus->name.c_str();
					track.append_attribute("contentType") = "audio";
					track.append_attribute("loaded") = true;
					pugi::xml_node channel = track.append_child("Channel");
					channel.append_attribute("id") = xmlId("o", bus->id).c_str();
					channel.append_attribute("role") = "master";
					channel.append_attribute("audioChannels") = channelCount(bus->format);
					writeSlots(channel, {}, bus->slots);
				}

				pugi::xml_node arrangement = root.append_child("Arrangement");
				arrangement.append_attribute("id") = "arrangement";
				pugi::xml_node lanes = arrangement.append_child("Lanes");
				lanes.append_attribute("id") = "lanes";
				lanes.append_attribute("timeUnit") = "beats";
				for (const ObjectId id : m_project.trackOrder())
					writeLanes(lanes, m_project.trackById.at(id));
				writeMarkers(arrangement);
				writeTempoAutomation(arrangement, m_project.tempo);
				writeSignatureAutomation(arrangement, m_project.signatures);

				std::ostringstream xml;
				document.save(xml, "  ", pugi::format_default, pugi::encoding_utf8);
				return xml.str();
			}

		private:
			static const char* contentType(TrackType type)
			{
				switch (type)
				{
				case TrackType::Instrument:
				case TrackType::RackInstrument:
				case TrackType::Midi:
					return "notes";
				case TrackType::Folder:
					return "tracks";
				case TrackType::Vca:
					return "automation";
				default:
					return "audio";
				}
			}

			static const char* role(TrackType type)
			{
				if (type == TrackType::Group || type == TrackType::Folder)
					return "submix";
				if (type == TrackType::Vca)
					return "vca";
				return type == TrackType::Effect ? "effect" : "regular";
			}

			// A channel's destination: another channel, or an output bus's master channel; a child bus's parent's,
			// since DAWproject has no child busses.
			std::string destination(ObjectId output) const
			{
				const auto bus = std::find_if(m_project.busses.begin(), m_project.busses.end(),
					[output](const Bus& candidate) { return candidate.id == output; });
				if (bus == m_project.busses.end())
					return xmlId("c", output);
				if (m_project.channels.count(bus->parent) != 0)
					return xmlId("c", bus->parent);
				return xmlId("o", bus->parent != 0 ? bus->parent : bus->id);
			}

			// Whether project.xml can name a destination: DAWproject routes to channels only, so a route to a plugin's
			// side-chain input (#74) is in GNUbase's entry alone.
			bool hasDestination(ObjectId destination) const
			{
				return destination != 0 && !isSideChainDestination(m_project, destination);
			}

			void writeTrack(pugi::xml_node parent, const Track& track)
			{
				// Markers go into the arrangement, the tempo into the transport and the tempo automation, the
				// signatures into the time signature automation; ruler, tempo and signature tracks only into
				// GNUbase's entry.
				if (track.type == TrackType::Marker || track.type == TrackType::Ruler ||
					track.type == TrackType::Tempo || track.type == TrackType::Signature ||
					track.type == TrackType::Arranger || track.type == TrackType::Transpose ||
					track.type == TrackType::Chord || track.type == TrackType::Video)
					return;
				pugi::xml_node node = parent.append_child("Track");
				node.append_attribute("id") = xmlId("t", track.id).c_str();
				node.append_attribute("name") = track.name.c_str();
				if (!track.color.empty())
					node.append_attribute("color") = track.color.c_str();
				node.append_attribute("contentType") = contentType(track.type);
				node.append_attribute("loaded") = track.enabled; // a disabled track isn't loaded
				if (track.channel != 0)
				{
					const Channel& channel = m_project.channels.at(track.channel);
					pugi::xml_node element = node.append_child("Channel");
					element.append_attribute("id") = xmlId("c", channel.id).c_str();
					element.append_attribute("role") = role(track.type);
					element.append_attribute("audioChannels") = channelCount(channel.format);
					// A MIDI track's output is an instrument, which DAWproject's audio routing can't describe.
					if (channel.format != ChannelFormat::None && hasDestination(channel.output))
						element.append_attribute("destination") = destination(channel.output).c_str();
					if (channel.solo)
						element.append_attribute("solo") = true;
					if (!channel.notes.empty())
						element.append_attribute("comment") = channel.notes.c_str();
					pugi::xml_node mute = element.append_child("Mute");
					mute.append_attribute("id") = xmlId("cm", channel.id).c_str();
					mute.append_attribute("name") = "Mute";
					mute.append_attribute("value") = channel.mute;
					if (track.type == TrackType::Vca)
						writeVolume(element, channel);
					if (channel.format != ChannelFormat::None && track.type != TrackType::Midi)
					{
						pugi::xml_node pan = element.append_child("Pan");
						pan.append_attribute("id") = xmlId("cp", channel.id).c_str();
						pan.append_attribute("name") = "Pan";
						pan.append_attribute("unit") = "normalized";
						pan.append_attribute("min") = 0.0;
						pan.append_attribute("max") = 1.0;
						pan.append_attribute("value") = panToNormalized(channel.pan);
						writeVolume(element, channel);
						writeSends(element, channel);
						writeDevices(element, channel);
					}
				}
				for (const ObjectId child : track.children)
					writeTrack(node, m_project.trackById.at(child));
			}

			// The fader, as a linear gain.
			void writeVolume(pugi::xml_node channelNode, const Channel& channel) const
			{
				pugi::xml_node volume = channelNode.append_child("Volume");
				volume.append_attribute("id") = xmlId("cv", channel.id).c_str();
				volume.append_attribute("name") = "Volume";
				volume.append_attribute("unit") = "linear";
				volume.append_attribute("min") = 0.0;
				volume.append_attribute("max") = volumeToGain(m_project.maxVolume);
				volume.append_attribute("value") = volumeToGain(channel.volume);
			}

			// The sends with a destination, with their level as a linear gain. Their numbers are in GNUbase's entry.
			void writeSends(pugi::xml_node channelNode, const Channel& channel) const
			{
				pugi::xml_node sends;
				for (size_t s = 0; s < channel.sends.size(); ++s)
				{
					const Send& send = channel.sends[s];
					if (!hasDestination(send.destination))
						continue;
					if (!sends)
						sends = channelNode.append_child("Sends");
					const std::string id = xmlId("cs", channel.id) + "_" + std::to_string(s + 1);
					pugi::xml_node node = sends.append_child("Send");
					node.append_attribute("id") = id.c_str();
					node.append_attribute("destination") = destination(send.destination).c_str();
					node.append_attribute("type") = send.preFader ? "pre" : "post";
					pugi::xml_node volume = node.append_child("Volume");
					volume.append_attribute("id") = (id + "v").c_str();
					volume.append_attribute("name") = "Send Level";
					volume.append_attribute("unit") = "linear";
					volume.append_attribute("min") = 0.0;
					volume.append_attribute("max") = volumeToGain(m_project.maxVolume);
					volume.append_attribute("value") = volumeToGain(send.level);
					pugi::xml_node pan = node.append_child("Pan");
					pan.append_attribute("id") = (id + "p").c_str();
					pan.append_attribute("name") = "Send Pan";
					pan.append_attribute("unit") = "normalized";
					pan.append_attribute("min") = 0.0;
					pan.append_attribute("max") = 1.0;
					const double position = send.linkPan ? channel.pan : send.pan;
					pan.append_attribute("value") = panToNormalized(send.linkPan && channel.panBypass ? 0.0 : position);
					pugi::xml_node enable = node.append_child("Enable");
					enable.append_attribute("id") = (id + "e").c_str();
					enable.append_attribute("name") = "Send On";
					enable.append_attribute("value") = send.on;
				}
			}

			// A channel's slots as DAWproject devices: a built-in device for a built-in processor and a plugin element
			// of its format for another, with the values set on the built-in's parameters and the plugin's state as a
			// file in the container (#72). A plugin whose format the element types don't cover stays in GNUbase's
			// entry.
			void writeDevices(pugi::xml_node channelNode, const Channel& channel)
			{
				pugi::xml_node devices;
				// A hosted plugin instrument (#73) is a device with the instrument role, its state a file in plugins/.
				if (!channel.instrument.empty() && processors::findBuiltin(channel.instrument) == nullptr &&
					isPluginId(channel.instrument))
				{
					if (const char* element = deviceElement(channel.instrument))
					{
						devices = channelNode.prepend_child("Devices");
						pugi::xml_node device = devices.append_child(element);
						const std::string_view format = pluginFormat(channel.instrument);
						const std::string deviceId =
							format.empty() ? channel.instrument : channel.instrument.substr(format.size() + 1);
						device.append_attribute("id") = xmlId("di", channel.id).c_str();
						device.append_attribute("name") = channel.instrument.c_str();
						device.append_attribute("deviceID") = deviceId.c_str();
						const auto name = m_project.instrumentNames.find(channel.instrument);
						device.append_attribute("deviceName") =
							(name != m_project.instrumentNames.end() ? name->second : channel.instrument).c_str();
						device.append_attribute("deviceRole") = "instrument";
						device.append_attribute("loaded") = channel.instrumentActive;
						pugi::xml_node enabled = device.append_child("Enabled");
						enabled.append_attribute("id") = (xmlId("di", channel.id) + "e").c_str();
						enabled.append_attribute("name") = "On/Off";
						enabled.append_attribute("value") = true;
						if (channel.instrumentState && !channel.instrumentState->empty())
						{
							const std::string path = "plugins/" + std::to_string(channel.id) +
								stateExtension(format, *channel.instrumentState);
							device.append_child("State").append_attribute("path") = path.c_str();
							m_stateFiles[path] = channel.instrumentState;
						}
					}
				}
				writeSlots(channelNode, devices, channel.slots);
			}

			// The insert slots of a channel or an output bus, into devices or else a new Devices element.
			void writeSlots(pugi::xml_node channelNode, pugi::xml_node devices, const std::vector<ObjectId>& slots)
			{
				for (const ObjectId id : slots)
				{
					const Slot& slot = m_project.slots.at(id);
					const char* element = deviceElement(slot.plugin);
					if (element == nullptr)
						continue;
					if (devices.empty())
						devices = channelNode.prepend_child("Devices"); // the first of a Channel's elements
					pugi::xml_node device = devices.append_child(element);
					const std::string_view format = pluginFormat(slot.plugin);
					// A format's deviceID is the plugin's id in its format, without the format prefix; a built-in
					// device keeps the whole id.
					const bool builtin = builtinPlugin(slot.plugin) != nullptr;
					const std::string deviceId =
						builtin || format.empty() ? slot.plugin : slot.plugin.substr(format.size() + 1);
					const std::string name = slot.name.empty() ? slot.plugin : slot.name;
					device.append_attribute("id") = xmlId("d", slot.id).c_str();
					device.append_attribute("name") = name.c_str();
					device.append_attribute("deviceID") = deviceId.c_str();
					device.append_attribute("deviceName") = name.c_str();
					device.append_attribute("deviceRole") = "audioFX";
					device.append_attribute("loaded") = slot.active;
					if (const processors::BuiltinInfo* info = builtinPlugin(slot.plugin))
					{
						pugi::xml_node parameters = device.append_child("Parameters");
						for (const auto& [parameter, value] : slot.parameters)
						{
							const processors::ParameterInfo* found = processors::findParameter(*info, parameter);
							if (found == nullptr)
								continue;
							pugi::xml_node real = parameters.append_child("RealParameter");
							real.append_attribute("id") =
								(xmlId("d", slot.id) + "p" + std::to_string(parameter)).c_str();
							real.append_attribute("name") = found->name.c_str();
							real.append_attribute("parameterID") = parameter;
							real.append_attribute("unit") = dawprojectUnit(found->unit);
							real.append_attribute("min") = found->minimum;
							real.append_attribute("max") = found->maximum;
							real.append_attribute("value") = value;
						}
					}
					pugi::xml_node enabled = device.append_child("Enabled");
					enabled.append_attribute("id") = (xmlId("d", slot.id) + "e").c_str();
					enabled.append_attribute("name") = "On/Off";
					enabled.append_attribute("value") = !slot.bypass;
					if (slot.state && !slot.state->empty())
					{
						const std::string path =
							"plugins/" + std::to_string(slot.id) + stateExtension(format, *slot.state);
						device.append_child("State").append_attribute("path") = path.c_str();
						m_stateFiles[path] = slot.state;
					}
				}
			}

			// A position or length in the lane's time unit: beats on musical tracks, seconds on linear ones.
			double laneTime(const Track& track, int64_t value) const
			{
				return track.timeBase == time::TimeBase::Musical ? toBeats(value)
																 : static_cast<double>(value) / m_project.sampleRate;
			}

			void writeLanes(pugi::xml_node lanes, const Track& track)
			{
				const bool events = track.type == TrackType::Audio || track.type == TrackType::Instrument ||
					track.type == TrackType::Midi;
				std::vector<const AutomationLane*> automation;
				for (const auto& [id, lane] : m_project.automation)
					if (lane.track == track.id && exportable(lane.target) &&
						(!isSendAutomation(lane.target.type) ||
							hasDestination(
								m_project.channels.at(track.channel).sends[lane.target.number - 1].destination)))
						automation.push_back(&lane);
				if (!events && automation.empty())
					return;
				pugi::xml_node trackLanes = lanes.append_child("Lanes");
				trackLanes.append_attribute("id") = xmlId("l", track.id).c_str();
				trackLanes.append_attribute("track") = xmlId("t", track.id).c_str();
				trackLanes.append_attribute("timeUnit") =
					track.timeBase == time::TimeBase::Musical ? "beats" : "seconds";
				if (events)
				{
					pugi::xml_node clips = trackLanes.append_child("Clips");
					clips.append_attribute("id") = xmlId("cl", track.id).c_str();
					for (const auto& [id, event] : m_project.audioEvents)
						if (event.track == track.id && event.part == 0)
							writeAudioClip(clips, track, event);
					for (const auto& [id, part] : m_project.audioParts)
						if (part.track == track.id)
							writeAudioPart(clips, track, part);
					for (const auto& [id, part] : m_project.midiParts)
						if (part.track == track.id)
							writeMidiClip(clips, track, part);
				}
				for (const AutomationLane* lane : automation)
					writeAutomation(trackLanes, track, *lane);
			}

			// A lane's points in the lane's time unit and the parameter's unit; curves as straight pieces. Mute, the
			// channel's BoolParameter, has BoolPoints.
			void writeAutomation(pugi::xml_node trackLanes, const Track& track, const AutomationLane& lane) const
			{
				const AutomationTarget& target = lane.target;
				const bool mute =
					target.type == AutomationTargetType::Mute || target.type == AutomationTargetType::SendOn;
				pugi::xml_node points = trackLanes.append_child("Points");
				points.append_attribute("id") = xmlId("al", lane.id).c_str();
				const char* unit = "normalized";
				if (target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel)
					unit = "linear";
				if (!mute)
					points.append_attribute("unit") = unit;
				pugi::xml_node element = points.append_child("Target");
				const ObjectId channel = track.channel;
				switch (target.type)
				{
				case AutomationTargetType::SendOn:
					element.append_attribute("parameter") =
						(xmlId("cs", channel) + "_" + std::to_string(target.number) + "e").c_str();
					break;
				case AutomationTargetType::SendLevel:
					element.append_attribute("parameter") =
						(xmlId("cs", channel) + "_" + std::to_string(target.number) + "v").c_str();
					break;
				case AutomationTargetType::Volume:
					element.append_attribute("parameter") = xmlId("cv", channel).c_str();
					break;
				case AutomationTargetType::Pan:
					element.append_attribute("parameter") = xmlId("cp", channel).c_str();
					break;
				case AutomationTargetType::Mute:
					element.append_attribute("parameter") = xmlId("cm", channel).c_str();
					break;
				case AutomationTargetType::Controller:
					element.append_attribute("expression") = "channelController";
					element.append_attribute("channel") = target.channel;
					element.append_attribute("controller") = target.number;
					break;
				case AutomationTargetType::PitchBend:
					element.append_attribute("expression") = "pitchBend";
					element.append_attribute("channel") = target.channel;
					break;
				case AutomationTargetType::ChannelPressure:
					element.append_attribute("expression") = "channelPressure";
					element.append_attribute("channel") = target.channel;
					break;
				case AutomationTargetType::PolyPressure:
					element.append_attribute("expression") = "polyPressure";
					element.append_attribute("channel") = target.channel;
					element.append_attribute("key") = target.number;
					break;
				case AutomationTargetType::Instrument:
				case AutomationTargetType::Plugin:
				case AutomationTargetType::Strip:
				case AutomationTargetType::PanLeft:
				case AutomationTargetType::PanRight:
				case AutomationTargetType::SendPreFader:
				case AutomationTargetType::DirectRoute:
				case AutomationTargetType::MidiEffect:
				case AutomationTargetType::CueSendLevel:
					break;
				}
				const auto value = [&target](double v)
				{
					if (target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel)
						return volumeToGain(v);
					return target.type == AutomationTargetType::Pan ? panToNormalized(v) : v;
				};
				// Values in DAWproject's units, which curves bend in like playback does (volume as gain).
				const auto write = [&](int64_t position, double v, bool hold)
				{
					if (mute)
					{
						pugi::xml_node point = points.append_child("BoolPoint");
						point.append_attribute("time") = laneTime(track, position);
						point.append_attribute("value") = v >= 0.5;
						return;
					}
					pugi::xml_node point = points.append_child("RealPoint");
					point.append_attribute("time") = laneTime(track, position); // in the track's time base
					point.append_attribute("value") = v;
					point.append_attribute("interpolation") = hold ? "hold" : "linear";
				};
				// With its trim curve, if it keeps one apart (#122): the curve as it plays.
				const std::vector<AutomationPoint> sorted = playedCurve(m_project, lane);
				for (size_t i = 0; i < sorted.size(); ++i)
				{
					const AutomationPoint& point = sorted[i];
					const int64_t at = point.position.value;
					write(at, value(point.value), point.shape == AutomationShape::Step);
					if (point.shape != AutomationShape::Curve || i + 1 == sorted.size())
						continue;
					// The curve's own shape, in straight pieces between the two points.
					const AutomationPoint& next = sorted[i + 1];
					const int64_t nextAt = next.position.value;
					const std::vector<RenderAutomationPoint> curve{{at, value(point.value), point.shape, point.curve},
						{nextAt, value(next.value), next.shape, next.curve}};
					for (int piece = 1; piece < g_curvePieces; ++piece)
					{
						const int64_t pieceAt = at + ((nextAt - at) * piece / g_curvePieces);
						if (pieceAt > at && pieceAt < nextAt)
							write(pieceAt, automationValue(curve, pieceAt), false);
					}
				}
			}

			// An audio part as a clip whose content is its events' clips, which count from its start in the lane's unit
			// and play only within it.
			void writeAudioPart(pugi::xml_node clips, const Track& track, const AudioPart& part)
			{
				pugi::xml_node element = clips.append_child("Clip");
				element.append_attribute("time") = laneTime(track, part.position.value);
				element.append_attribute("duration") = laneTime(track, part.length);
				element.append_attribute("playStart") = 0.0;
				element.append_attribute("contentTimeUnit") =
					track.timeBase == time::TimeBase::Musical ? "beats" : "seconds";
				if (part.mute)
					element.append_attribute("enable") = false;
				element.append_attribute("name") = part.name.c_str();
				if (!part.color.empty())
					element.append_attribute("color") = part.color.c_str();
				pugi::xml_node content = element.append_child("Clips");
				content.append_attribute("id") = xmlId("pc", part.id).c_str();
				for (const auto& [id, event] : m_project.audioEvents)
					if (event.part == part.id)
						writeAudioClip(content, track, event, laneTime(track, part.position.value));
			}

			// An audio event's clip; origin is where the clips it is among start on the lane.
			void writeAudioClip(pugi::xml_node clips, const Track& track, const AudioEvent& event, double origin = 0.0)
			{
				const Clip& clip = m_project.clips.at(event.clip);
				const MediaFile& media = m_project.media.at(clip.media);
				const bool warp = warped(clip);
				double seconds = static_cast<double>(event.length) / media.sampleRate;
				if (warp)
				{
					const EventSpan span = eventSpan(m_project, event);
					seconds = static_cast<double>(span.end - span.start) / m_project.sampleRate;
				}
				double duration = seconds;
				if (track.timeBase == time::TimeBase::Musical)
				{
					const double start = m_project.tempo.toSeconds(event.position.value);
					duration = toBeats(m_project.tempo.toTicks(start + seconds) - event.position.value);
				}
				pugi::xml_node element = clips.append_child("Clip");
				element.append_attribute("time") = laneTime(track, event.position.value) - origin;
				element.append_attribute("duration") = duration;
				// A warped event's content is its Warps, which count from its start.
				element.append_attribute("playStart") =
					warp ? 0.0 : static_cast<double>(event.offset) / media.sampleRate;
				element.append_attribute("contentTimeUnit") = warp && clip.warp.musical ? "beats" : "seconds";
				if (event.mute)
					element.append_attribute("enable") = false;
				// Fades and crossfades as fade times; their shapes are GNUbase-only.
				const double fadeIn = fadeInSeconds(event);
				const double fadeOut = fadeOutSeconds(event);
				if (fadeIn > 0.0 || fadeOut > 0.0)
				{
					element.append_attribute("fadeTimeUnit") = "seconds";
					element.append_attribute("fadeInTime") = fadeIn;
					element.append_attribute("fadeOutTime") = fadeOut;
				}
				element.append_attribute("name") = (event.name.empty() ? clip.name : event.name).c_str();
				if (!event.color.empty())
					element.append_attribute("color") = event.color.c_str();
				pugi::xml_node content = element;
				if (warp)
				{
					content = element.append_child("Warps");
					content.append_attribute("timeUnit") = clip.warp.musical ? "beats" : "seconds";
					content.append_attribute("contentTimeUnit") = "seconds";
				}
				pugi::xml_node audio = content.append_child("Audio");
				audio.append_attribute("id") = xmlId("a", event.id).c_str();
				audio.append_attribute("channels") = media.channels;
				audio.append_attribute("sampleRate") = std::llround(media.sampleRate);
				audio.append_attribute("duration") = static_cast<double>(media.length) / media.sampleRate;
				pugi::xml_node file = audio.append_child("File");
				file.append_attribute("path") = m_mediaPaths.at(media.id).c_str();
				if (!embedded(media.id))
					file.append_attribute("external") = true;
				if (warp)
					writeWarps(content, event, clip.warp.musical, media.sampleRate);
			}

			// Where the warp puts a warped event's audio: the seconds of the file (contentTime) that play at each time
			// from its start, in beats in musical mode, which then follow the tempo, else in seconds. The points of its
			// warp map where it bends.
			void writeWarps(pugi::xml_node warps, const AudioEvent& event, bool musical, double rate) const
			{
				const double start =
					static_cast<double>(time::toSamples(event.position, m_project.tempo, m_project.sampleRate)) /
					m_project.sampleRate;
				const time::Ticks startTicks = m_project.tempo.toTicks(start);
				std::vector<dsp::WarpPoint> points; // source: the file's seconds, target: the time from the start
				for (const dsp::WarpPoint& point : warpMap(m_project, event))
				{
					const double after = point.target / rate;
					points.push_back({point.source / rate,
						musical ? toBeats(m_project.tempo.toTicks(start + after) - startTicks) : after});
				}
				for (const dsp::WarpPoint& point : withoutStraightPoints(points))
				{
					pugi::xml_node warp = warps.append_child("Warp");
					warp.append_attribute("time") = point.target;
					warp.append_attribute("contentTime") = point.source;
				}
			}

			// An event's start and end in seconds, where its clip's warp has it end, and its clip's sample rate.
			struct Seconds
			{
				double start = 0.0;
				double end = 0.0;
				double rate = 48000.0;
			};

			Seconds seconds(const AudioEvent& event) const
			{
				Seconds result;
				result.rate = m_project.media.at(m_project.clips.at(event.clip).media).sampleRate;
				const EventSpan span = eventSpan(m_project, event);
				result.start = static_cast<double>(span.start) / m_project.sampleRate;
				result.end = static_cast<double>(span.end) / m_project.sampleRate;
				return result;
			}

			// A crossfade's length, or the whole overlap: never longer than the overlap, as it plays.
			static double crossfadeSeconds(time::Samples length, double rate, const Seconds& out, const Seconds& in)
			{
				const double overlap = std::max(0.0, out.end - in.start);
				return length > 0 ? std::min(static_cast<double>(length) / rate, overlap) : overlap;
			}

			double fadeInSeconds(const AudioEvent& event) const
			{
				// Only a crossfade that plays; one that rests leaves the event's own fade.
				const Seconds in = seconds(event);
				if (crossfadeApplies(m_project, event))
					return crossfadeSeconds(
						event.crossfade.length, in.rate, seconds(m_project.audioEvents.at(event.crossfade.from)), in);
				return static_cast<double>(std::min(event.fadeIn.length, fadeRoom(m_project, event))) /
					in.rate; // as it plays
			}

			double fadeOutSeconds(const AudioEvent& event) const
			{
				const Seconds out = seconds(event);
				for (const auto& [id, to] : m_project.audioEvents)
					if (to.crossfade.from == event.id && crossfadeApplies(m_project, to))
						return crossfadeSeconds(to.crossfade.outLength, out.rate, out, seconds(to));
				return static_cast<double>(std::min(event.fadeOut.length, fadeRoom(m_project, event))) / out.rate;
			}

			void writeMidiClip(pugi::xml_node clips, const Track& track, const MidiPart& part)
			{
				pugi::xml_node element = clips.append_child("Clip");
				element.append_attribute("time") = laneTime(track, part.position.value);
				element.append_attribute("duration") = laneTime(track, part.length);
				element.append_attribute("playStart") = 0.0;
				element.append_attribute("contentTimeUnit") = "beats";
				if (part.mute)
					element.append_attribute("enable") = false;
				element.append_attribute("name") = part.name.c_str();
				if (!part.color.empty())
					element.append_attribute("color") = part.color.c_str();
				// Notes alone, or a lane each for the notes and every controller. What is hidden before the part's
				// start isn't exported: only GNUbase's entry keeps it (#2958).
				pugi::xml_node content = element;
				if (!part.controllers.empty())
				{
					content = element.append_child("Lanes");
					content.append_attribute("id") = xmlId("pl", part.id).c_str();
				}
				pugi::xml_node notes = content.append_child("Notes");
				notes.append_attribute("id") = xmlId("n", part.id).c_str();
				for (const auto& [id, note] : part.notes)
				{
					pugi::xml_node noteNode = notes.append_child("Note");
					noteNode.append_attribute("time") = toBeats(note.position);
					noteNode.append_attribute("duration") = toBeats(note.length);
					noteNode.append_attribute("channel") = note.channel;
					noteNode.append_attribute("key") = note.pitch;
					noteNode.append_attribute("vel") = note.velocity / g_maxVelocity;
					noteNode.append_attribute("rel") = note.releaseVelocity / g_maxVelocity;
					writeNoteExpressions(noteNode, note, xmlId("x", part.id) + "-" + std::to_string(id));
				}
				// A lane of points per expression, channel and controller or key. Program changes with banks and SysEx
				// have no DAWproject expression; the extension entry keeps them.
				std::map<std::tuple<int, int, int>, std::vector<const Controller*>> byLane;
				for (const auto& [id, controller] : part.controllers)
					if (expressionOf(controller.type) != nullptr)
						byLane[{static_cast<int>(controller.type), controller.channel,
								   usesNumber(controller.type) ? controller.number : 0}]
							.push_back(&controller);
				for (const auto& [lane, controllers] : byLane)
				{
					const auto [typeIndex, channel, number] = lane;
					const auto type = static_cast<ControllerType>(typeIndex);
					pugi::xml_node points = content.append_child("Points");
					points.append_attribute("id") = (xmlId("p", part.id) + "-" + std::to_string(typeIndex) + "-" +
						std::to_string(channel) + "-" + std::to_string(number))
														.c_str();
					points.append_attribute("unit") = "normalized";
					pugi::xml_node target = points.append_child("Target");
					target.append_attribute("expression") = expressionOf(type);
					target.append_attribute("channel") = channel;
					if (type == ControllerType::Control)
						target.append_attribute("controller") = number;
					else if (type == ControllerType::PolyPressure)
						target.append_attribute("key") = number;
					for (const Controller* controller : controllers)
					{
						pugi::xml_node point = points.append_child("RealPoint");
						point.append_attribute("time") = toBeats(controller->position);
						point.append_attribute("value") = controller->value / g_maxControllerValue;
					}
				}
			}

			// DAWproject has one list of markers in the arrangement, without ranges: it gets the markers of every
			// marker track in timeline order, cycle markers at their start. Marker tracks, cycle marker ends and the
			// numbers are in GNUbase's entry.
			void writeMarkers(pugi::xml_node arrangement) const
			{
				if (m_project.markers.empty())
					return;
				std::vector<std::pair<time::Ticks, const Marker*>> sorted;
				sorted.reserve(m_project.markers.size());
				for (const auto& [id, marker] : m_project.markers)
					sorted.emplace_back(time::toTicks(marker.position, m_project.tempo, m_project.sampleRate), &marker);
				std::stable_sort(
					sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
				pugi::xml_node markers = arrangement.append_child("Markers");
				markers.append_attribute("id") = "markers";
				for (const auto& [ticks, entry] : sorted)
				{
					const Marker& marker = *entry;
					pugi::xml_node element = markers.append_child("Marker");
					element.append_attribute("time") = toBeats(ticks);
					element.append_attribute("name") = marker.name.c_str();
					if (!marker.color.empty())
						element.append_attribute("color") = marker.color.c_str();
				}
			}

			const Project& m_project;
			std::map<ObjectId, std::string> m_mediaPaths; // the path project.xml uses for each media file
			std::set<ObjectId> m_referenced;              // the media files that aren't there to embed
			// The plugin states, by their path in the container (#72).
			std::map<std::string, std::shared_ptr<const std::vector<uint8_t>>> m_stateFiles;
			bool m_embed;
		};

		// Reading project.xml.
		class Importer
		{
		public:
			Importer(ZipReader& zip, std::filesystem::path fileFolder, std::filesystem::path mediaFolder)
				: m_zip(zip), m_fileFolder(std::move(fileFolder)), m_mediaFolder(std::move(mediaFolder))
			{
			}

			Project load(const pugi::xml_node& root)
			{
				readTransport(root);
				for (const pugi::xml_node track : root.child("Structure").children("Track"))
					readTrack(track, 0);
				resolveDestinations();
				const pugi::xml_node arrangement = root.child("Arrangement");
				for (const pugi::xml_node lanes : arrangement.children("Lanes"))
					readLanes(lanes, {});
				readMarkers(arrangement.child("Markers"));
				shareWarpedClips();
				joinCrossfades();
				return std::move(m_project);
			}

			// DAWproject has no crossfades: applications write them as a fade out and a fade in where two events
			// overlap. So where an event starts inside the one before it on its track and ends after it, and both
			// fade at the ends that meet, the two fades become a crossfade between them, as long as the fades and
			// at most over the whole overlap. Left as fades, the event in front would fade in from silence while the
			// one behind it is cut off at full volume.
			void joinCrossfades()
			{
				using Placed = std::pair<EventSpan, AudioEvent*>;
				std::map<ObjectId, std::vector<Placed>> tracks;
				for (auto& [id, event] : m_project.audioEvents)
					if (!event.mute)
						tracks[event.track].emplace_back(eventSpan(m_project, event), &event);
				std::set<ObjectId> fadingOut; // an event fades out into one event only
				for (auto& [track, events] : tracks)
				{
					std::stable_sort(events.begin(), events.end(),
						[](const Placed& a, const Placed& b) { return a.first.start < b.first.start; });
					for (size_t i = 0; i < events.size(); ++i)
					{
						const EventSpan& b = events[i].first;
						AudioEvent& in = *events[i].second;
						for (size_t j = i; j-- > 0 && in.fadeIn.length > 0;)
						{
							const EventSpan& a = events[j].first;
							AudioEvent& out = *events[j].second;
							const bool consecutive = a.start < b.start && b.start < a.end && a.end <= b.end;
							if (!consecutive || out.fadeOut.length <= 0 || fadingOut.count(out.id) != 0)
								continue;
							// A fade over the whole overlap, give or take a frame of rounding, is the whole overlap.
							const time::Samples overlap = a.end - b.start;
							const auto length = [overlap](time::Samples fade, double ratio)
							{
								const auto most =
									static_cast<time::Samples>(std::floor(static_cast<double>(overlap) / ratio));
								return fade + 1 >= most ? 0 : fade;
							};
							in.crossfade.from = out.id;
							in.crossfade.length = length(in.fadeIn.length, b.ratio);
							in.crossfade.outLength = length(out.fadeOut.length, a.ratio);
							in.fadeIn.length = 0;
							out.fadeOut.length = 0;
							fadingOut.insert(out.id);
						}
					}
				}
			}

			// Whether the ramps in the notes' expression had more steps than are read.
			bool leftOutRampSteps() const { return std::max(m_rampPoints, m_hiddenRampPoints) > g_maxRampPoints; }

			// Where a media file named in project.xml is now: extracted, or where it was referenced.
			std::string resolvedPath(const std::string& xmlPath, bool external)
			{
				const auto found = m_resolved.find(xmlPath);
				if (found != m_resolved.end())
					return found->second;
				std::filesystem::path target;
				if (external)
				{
					target = pathOf(xmlPath);
					if (target.is_relative())
						target = (m_fileFolder / target).lexically_normal();
				}
				else
				{
					// Only plain relative paths inside the file: nothing may be extracted outside the media folder. A
					// path with a root directory is none, with or without a drive: on Windows "/Users/x" is not
					// absolute and has no root name, and a folder with it appended is that path on the folder's drive.
					const std::filesystem::path inside = pathOf(xmlPath).lexically_normal();
					if (inside.empty() || inside.has_root_path() || *inside.begin() == std::filesystem::path(".."))
						throw DawProjectError("unsafe media path in the file: " + xmlPath);
					if (m_mediaFolder.empty()) // not extracted: the entry's name in the file
						return m_resolved[xmlPath] = inside.u8string();
					// And whatever a name is made of, what it leads to is in the media folder, or nothing is looked at
					// or written there.
					const std::filesystem::path wanted = m_mediaFolder / inside;
					if (!isInside(wanted.u8string(), m_mediaFolder))
						throw DawProjectError("unsafe media path in the file: " + xmlPath);
					target = freeTarget(wanted, xmlPath);
					std::error_code error;
					std::filesystem::create_directories(target.parent_path(), error);
					if (!std::filesystem::exists(target, error))
						m_zip.extract(xmlPath, target.u8string());
					if (const auto identity = files::fileIdentity(target))
						m_extracted.insert(*identity);
				}
				return m_resolved[xmlPath] = target.u8string();
			}

		private:
			// Where an entry goes: not onto a file another entry of this load was extracted to, nor onto a file that is
			// there with other content, which a project may play, as when a track preset is saved again with another
			// file of the same name (#1567); a file with the entry's content already is used as it is. Entries whose
			// names differ only in the case of a non-ASCII letter are two entries in the file, but the file systems
			// of Windows and macOS read them as one name, so the later one would extract over the earlier: it goes to
			// a numbered name of its own there, as the save numbers entries of one name. The file system says which
			// paths are one file, so this only renames where the names really clash.
			std::filesystem::path freeTarget(const std::filesystem::path& target, const std::string& entry)
			{
				const auto free = [&](const std::filesystem::path& candidate)
				{
					std::error_code error;
					return !extractedTo(candidate) &&
						(!std::filesystem::exists(candidate, error) || m_zip.holds(entry, candidate.u8string()));
				};
				if (free(target))
					return target;
				for (int copy = 2;; ++copy)
				{
					const std::filesystem::path candidate =
						target.parent_path() / pathOf(std::to_string(copy) + "-" + target.filename().u8string());
					if (free(candidate))
						return candidate;
				}
			}

			// Whether target is a file one of this load's extractions wrote: one lookup of its identity in the set of
			// the identities extracted so far, rather than a comparison with each of them (files::fileIdentity).
			bool extractedTo(const std::filesystem::path& target) const
			{
				const auto identity = files::fileIdentity(target);
				return identity.has_value() && m_extracted.count(*identity) != 0;
			}

			struct Context
			{
				ObjectId track = 0;
				bool seconds = false; // the time unit is seconds rather than beats
				double origin = 0.0;  // where the content's time 0 is on the lane
				bool enabled = true;  // false inside a disabled (muted) clip
				ObjectId part = 0;    // the audio part that the clip's audio goes into, or 0
				double fadeIn = 0.0;  // seconds, of the innermost clip with fades
				double fadeOut = 0.0;
				std::string color; // of the innermost clip with a color, or empty
			};

			time::Ticks toTicks(double time, bool seconds) const
			{
				return std::max<time::Ticks>(0, seconds ? m_project.tempo.toTicks(time) : fromBeats(time));
			}

			void readTransport(const pugi::xml_node& root)
			{
				TempoTrackFile read = readTempoAndSignatures(root);
				// Tempo changes play from the tempo track; fixed tempo mode keeps the first tempo.
				m_project.tempoTrackActive = read.tempo.points().size() > 1;
				m_project.otherTempo =
					m_project.tempoTrackActive ? time::TempoMap(read.tempo.points().front().bpm) : read.tempo;
				m_project.tempo = std::move(read.tempo);
				m_project.signatures = std::move(read.signatures);
			}

			Bus& mainOutput()
			{
				return *std::find_if(m_project.busses.begin(), m_project.busses.end(),
					[](const Bus& bus) { return bus.direction == BusDirection::Output; });
			}

			void readTrack(const pugi::xml_node& node, ObjectId parent)
			{
				const pugi::xml_node channelNode = node.child("Channel");
				const std::string role = channelNode.attribute("role").as_string("regular");
				const std::string content = node.attribute("contentType").as_string("");
				const bool hasChildren = static_cast<bool>(node.child("Track"));
				const int audioChannels = channelNode.attribute("audioChannels").as_int(2);
				if (role == "master" && !hasChildren)
				{
					// The first master channel becomes the main output, any other one another output bus.
					Bus bus = m_firstMaster
						? mainOutput()
						: Bus{m_project.newId(), "", BusDirection::Output, ChannelFormat::Stereo, {}, 0, {}, false};
					bus.name = node.attribute("name").as_string("Stereo Out");
					bus.format = importedFormat(audioChannels);
					readSlots(channelNode.child("Devices"), bus.id, bus.slots);
					if (m_firstMaster)
						mainOutput() = bus;
					else
						m_project.busses.push_back(bus);
					m_firstMaster = false;
					m_channels[channelNode.attribute("id").as_string()] = bus.id;
					return;
				}

				TrackType type = TrackType::Audio;
				if (hasChildren || content == "tracks")
					type = TrackType::Folder;
				else if (role == "effect")
					type = TrackType::Effect;
				else if (role == "vca")
					type = TrackType::Vca;
				else if (role == "submix")
					type = TrackType::Group;
				else if (content.find("notes") != std::string::npos)
					type = !channelNode.empty() && audioChannels > 0 ? TrackType::Instrument : TrackType::Midi;

				Track track;
				track.id = m_project.newId();
				track.type = type;
				track.name = node.attribute("name").as_string(trackTypeName(type));
				const std::string color = node.attribute("color").as_string("");
				track.color = isColor(color) ? color : std::string();
				track.parent = parent;
				track.enabled = !canDisable(type) || node.attribute("loaded").as_bool(true);
				if (type != TrackType::Folder || !channelNode.empty())
				{
					Channel channel;
					channel.id = m_project.newId();
					channel.track = track.id;
					const bool audio = type != TrackType::Midi && type != TrackType::Vca;
					channel.format = audio ? importedFormat(audioChannels) : ChannelFormat::None;
					if (audio)
						channel.output = mainOutput().id;
					if (type == TrackType::Audio)
						for (const Bus& bus : m_project.busses)
							if (bus.direction == BusDirection::Input)
							{
								channel.input = bus.id;
								break;
							}
					// A VCA channel has a fader, but no pan, sends or routing.
					const bool vca = type == TrackType::Vca;
					if (type != TrackType::Midi)
					{
						const pugi::xml_node volume = channelNode.child("Volume");
						const pugi::xml_node pan = vca ? pugi::xml_node() : channelNode.child("Pan");
						if (!volume.empty())
						{
							const double value = finiteNumber(volume.attribute("value"), 1.0);
							channel.volume = std::string(volume.attribute("unit").as_string("linear")) == "decibel"
								? std::clamp(value, g_minChannelVolume, m_project.maxVolume)
								: gainToVolume(value, m_project.maxVolume);
							m_parameters[volume.attribute("id").as_string()] = {track.id, AutomationTargetType::Volume};
						}
						if (!pan.empty())
						{
							channel.pan = normalizedToPan(finiteNumber(pan.attribute("value"), 0.5));
							m_parameters[pan.attribute("id").as_string()] = {track.id, AutomationTargetType::Pan};
						}
					}
					const pugi::xml_node mute = channelNode.child("Mute");
					channel.mute = mute.attribute("value").as_bool(false);
					if (const pugi::xml_attribute id = mute.attribute("id"); !id.empty() && !vca)
						m_parameters[id.as_string()] = {track.id, AutomationTargetType::Mute};
					channel.solo = channelNode.attribute("solo").as_bool(false);
					channel.notes = channelNode.attribute("comment").as_string();
					if (audio)
						readDevices(channelNode.child("Devices"), channel, type);
					track.channel = channel.id;
					m_project.channels[channel.id] = channel;
					m_channels[channelNode.attribute("id").as_string()] = channel.id;
					if (const pugi::xml_attribute destination = channelNode.attribute("destination");
						!destination.empty() && !vca)
						m_destinations.emplace_back(channel.id, destination.as_string());
					if (type != TrackType::Midi && !vca)
						readSends(channelNode.child("Sends"), m_project.channels.at(channel.id));
				}
				(parent == 0 ? m_project.tracks : m_project.trackById.at(parent).children).push_back(track.id);
				m_project.trackById[track.id] = track;
				m_tracks[node.attribute("id").as_string()] = track.id;
				for (const pugi::xml_node child : node.children("Track"))
					readTrack(child, track.id);
			}

			// The state file a State element refers to: the entry in the container, or an external file in the
			// project's folder. Either way only a plain relative path inside it is read, so that a project can't copy
			// a file from elsewhere into its next save. A missing or unsafe one leaves the plugin with no state; the
			// slot stays, so saving the project again keeps what the file had (#72).
			std::shared_ptr<const std::vector<uint8_t>> readState(pugi::xml_node device)
			{
				const pugi::xml_node state = device.child("State");
				if (!state)
					return nullptr;
				const std::filesystem::path inside = pathOf(state.attribute("path").as_string("")).lexically_normal();
				if (inside.empty() || inside.has_root_path() || *inside.begin() == std::filesystem::path(".."))
					return nullptr;
				std::vector<uint8_t> bytes;
				if (state.attribute("external").as_bool(false))
				{
					const std::filesystem::path file = m_fileFolder / inside;
					std::error_code error;
					if (!std::filesystem::is_regular_file(file, error) || error)
						return nullptr;
					try
					{
						const std::vector<char> read = readBytes(file.u8string());
						bytes.assign(read.begin(), read.end());
					}
					catch (const DawProjectError&)
					{
						return nullptr;
					}
				}
				else
				{
					const std::string name = inside.generic_u8string();
					if (!m_zip.contains(name))
						return nullptr;
					const std::string data = m_zip.text(name);
					bytes.assign(data.begin(), data.end());
				}
				if (bytes.empty())
					return nullptr;
				return std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
			}

			// A channel's devices: its hosted instrument and its slots.
			void readDevices(pugi::xml_node devices, Channel& channel, TrackType type)
			{
				// A hosted plugin instrument (#73): its id and state file, which other applications keep in the
				// channel's Devices with the instrument role. Only a track that plays instruments takes it; elsewhere
				// it is ignored, like any instrument of another format.
				for (const pugi::xml_node device : devices.children())
				{
					const std::string deviceId = device.attribute("deviceID").as_string("");
					if (deviceId.empty() || !hostsInstrument(type) || !channel.instrument.empty() ||
						std::string_view(device.attribute("deviceRole").as_string("")) != "instrument")
						continue;
					const std::string_view element = device.name();
					const char* prefix = element == "BuiltinDevice" ? nullptr : pluginPrefix(element);
					if (prefix == nullptr)
						continue;
					channel.instrument = std::string(prefix) + deviceId;
					if (const std::string name = device.attribute("deviceName").as_string(""); !name.empty())
						m_project.instrumentNames[channel.instrument] = name;
					if (const std::shared_ptr<const std::vector<uint8_t>> state = readState(device))
						channel.instrumentState = state;
				}
				readSlots(devices, channel.id, channel.slots);
			}

			// The effects of a channel or a master channel into the slots of the channel or bus owner: built-in ones,
			// which another application may have kept, with their
			// parameters as far as the plugin has them and within their ranges, and plugins of other formats with
			// their state. A plugin this build doesn't have stays too, so that saving the project again keeps its
			// state (#72).
			void readSlots(pugi::xml_node devices, ObjectId owner, std::vector<ObjectId>& slots)
			{
				for (const pugi::xml_node device : devices.children())
				{
					const std::string_view element = device.name();
					const std::string deviceId = device.attribute("deviceID").as_string("");
					if (deviceId.empty() || slots.size() >= g_maxSlots)
						continue;
					// A channel's Devices of an instrument or a note effect of another application aren't slots.
					const std::string_view role = device.attribute("deviceRole").as_string("");
					if (role == "instrument" || role == "noteFX")
						continue;
					Slot slot;
					const processors::BuiltinInfo* info = nullptr;
					if (element == "BuiltinDevice")
					{
						info = builtinPlugin(deviceId);
						if (info == nullptr)
							continue;
						slot.plugin = deviceId;
					}
					else
					{
						const char* prefix = pluginPrefix(element);
						if (prefix == nullptr)
							continue;
						slot.plugin = std::string(prefix) + deviceId;
					}
					slot.id = m_project.newId();
					slot.channel = owner;
					slot.name = info != nullptr ? info->name : device.attribute("deviceName").as_string("");
					if (slot.name.empty())
						slot.name = slot.plugin;
					slot.active = device.attribute("loaded").as_bool(true);
					slot.bypass = !device.child("Enabled").attribute("value").as_bool(true);
					if (info != nullptr)
						for (const pugi::xml_node parameter : device.child("Parameters").children("RealParameter"))
						{
							const processors::ParameterInfo* found = processors::findParameter(
								*info, parameter.attribute("parameterID").as_uint(UINT32_MAX));
							if (found == nullptr)
								continue;
							double value = std::clamp(finiteNumber(parameter.attribute("value"), found->defaultValue),
								found->minimum, found->maximum);
							if (found->stepped)
								value = std::round(value);
							slot.parameters[found->id] = value;
						}
					if (const std::shared_ptr<const std::vector<uint8_t>> state = readState(device))
						slot.state = state;
					slots.push_back(slot.id);
					m_project.slots[slot.id] = std::move(slot);
				}
			}

			// The first sixteen sends, whose destinations are found once every channel is there.
			void readSends(pugi::xml_node sends, Channel& channel)
			{
				size_t index = 0;
				for (const pugi::xml_node node : sends.children("Send"))
				{
					if (index == g_maxSends)
						break;
					Send& send = channel.sends[index];
					send.preFader = std::string(node.attribute("type").as_string("post")) == "pre";
					send.on = node.child("Enable").attribute("value").as_bool(true);
					send.pan = normalizedToPan(finiteNumber(node.child("Pan").attribute("value"), 0.5));
					send.linkPan = false;
					const pugi::xml_node volume = node.child("Volume");
					if (const pugi::xml_attribute id = volume.attribute("id"))
						m_sendParameters[id.as_string()] = {
							channel.track, {AutomationTargetType::SendLevel, 0, static_cast<uint8_t>(index + 1), 0, 0}};
					if (const pugi::xml_attribute id = node.child("Enable").attribute("id"))
						m_sendParameters[id.as_string()] = {
							channel.track, {AutomationTargetType::SendOn, 0, static_cast<uint8_t>(index + 1), 0, 0}};
					const double value = finiteNumber(volume.attribute("value"), 1.0);
					send.level = std::string(volume.attribute("unit").as_string("linear")) == "decibel"
						? std::clamp(value, g_minChannelVolume, m_project.maxVolume)
						: gainToVolume(value, m_project.maxVolume);
					m_sendDestinations.push_back({channel.id, index++, node.attribute("destination").as_string()});
				}
			}

			// Outputs to busses and group channels; other destinations stay on the main output.
			void resolveDestinations()
			{
				// Sends to group and effect channels that don't close a loop; others lose their destination.
				for (const auto& [channelId, index, destination] : m_sendDestinations)
				{
					const auto target = m_channels.find(destination);
					if (target != m_channels.end() && isSendDestination(m_project, target->second))
						m_project.channels.at(channelId).sends[index].destination = target->second;
				}
				for (const auto& [channelId, destination] : m_destinations)
				{
					const auto target = m_channels.find(destination);
					if (target == m_channels.end() || target->second == channelId)
						continue;
					const bool bus = std::any_of(m_project.busses.begin(), m_project.busses.end(),
						[&target](const Bus& b) { return b.id == target->second; });
					if (bus || isSendDestination(m_project, target->second)) // a group or an effect channel
						m_project.channels.at(channelId).output = target->second;
				}
				// A group routed into a group must not close a loop; such outputs fall back to the main output.
				for (auto& [id, channel] : m_project.channels)
				{
					std::set<ObjectId> seen{id};
					for (ObjectId next = channel.output; m_project.channels.count(next) != 0;
						next = m_project.channels.at(next).output)
						if (!seen.insert(next).second)
						{
							channel.output = mainOutput().id;
							break;
						}
				}
				for (auto& [id, channel] : m_project.channels)
					for (Send& send : channel.sends)
					{
						const ObjectId destination = std::exchange(send.destination, 0);
						if (destination != 0 && !routingLoops(m_project, id, destination))
							send.destination = destination;
					}
			}

			void readLanes(const pugi::xml_node& lanes, Context context)
			{
				if (const pugi::xml_attribute unit = lanes.attribute("timeUnit"))
					context.seconds = std::string(unit.as_string()) == "seconds";
				if (const pugi::xml_attribute track = lanes.attribute("track"))
				{
					const auto found = m_tracks.find(track.as_string());
					context.track = found != m_tracks.end() ? found->second : 0;
				}
				for (const pugi::xml_node child : lanes.children())
				{
					const std::string name = child.name();
					if (name == "Lanes")
						readLanes(child, context);
					else if (name == "Clips")
						for (const pugi::xml_node clip : child.children("Clip"))
							readClip(clip, context);
					else if (name == "Points")
						readAutomation(child, context);
				}
			}

			// A lane of automation points on a track: the fader's volume or pan, mute, or a MIDI controller.
			void readAutomation(const pugi::xml_node& points, const Context& context)
			{
				const pugi::xml_node target = points.child("Target");
				AutomationTarget automated;
				ObjectId track = context.track;
				if (const pugi::xml_attribute parameter = target.attribute("parameter"))
				{
					const auto found = m_parameters.find(parameter.as_string());
					if (found != m_parameters.end())
					{
						track = found->second.first;
						automated.type = found->second.second;
					}
					else if (const auto send = m_sendParameters.find(parameter.as_string());
						send != m_sendParameters.end())
					{
						track = send->second.first;
						automated = send->second.second;
					}
					else
					{
						return;
					}
				}
				else
				{
					ControllerType type = ControllerType::Control;
					if (!controllerTypeOf(target.attribute("expression").as_string(""), type) || track == 0)
						return;
					const TrackType trackType = m_project.trackById.at(track).type;
					if (trackType != TrackType::Midi && trackType != TrackType::Instrument)
						return;
					automated.type = AutomationTargetType::ChannelPressure;
					if (type == ControllerType::Control)
						automated.type = AutomationTargetType::Controller;
					else if (type == ControllerType::PitchBend)
						automated.type = AutomationTargetType::PitchBend;
					else if (type == ControllerType::PolyPressure)
						automated.type = AutomationTargetType::PolyPressure;
					automated.channel = static_cast<uint8_t>(std::clamp(target.attribute("channel").as_int(0), 0, 15));
					if (automated.type == AutomationTargetType::Controller)
						automated.number =
							static_cast<uint8_t>(std::clamp(target.attribute("controller").as_int(0), 0, 127));
					if (automated.type == AutomationTargetType::PolyPressure)
						automated.number = static_cast<uint8_t>(std::clamp(target.attribute("key").as_int(0), 0, 127));
				}
				AutomationLane* lane = nullptr;
				for (auto& [id, existing] : m_project.automation)
					if (existing.track == track && existing.target == automated)
						lane = &existing;
				if (lane == nullptr)
				{
					AutomationLane added;
					added.id = m_project.newId();
					added.track = track;
					added.target = automated;
					lane = &(m_project.automation[added.id] = added);
				}
				const std::string unit = points.attribute("unit").as_string("");
				// Mute's BoolPoints are steps to off or on.
				for (const pugi::xml_node element : points.children("BoolPoint"))
				{
					const double at = element.attribute("time").as_double(0.0);
					if ((automated.type != AutomationTargetType::Mute &&
							automated.type != AutomationTargetType::SendOn) ||
						!std::isfinite(at))
						continue;
					AutomationPoint point;
					point.id = m_project.newId();
					point.position = {time::TimeBase::Musical, toTicks(at, context.seconds)};
					point.value = element.attribute("value").as_bool(false) ? 1.0 : 0.0;
					point.shape = AutomationShape::Step;
					lane->points[point.id] = point;
				}
				for (const pugi::xml_node element : points.children("RealPoint"))
				{
					// Points without a finite time and value are left out: NaN would reach the audio.
					const double at = element.attribute("time").as_double(0.0);
					const double value = element.attribute("value").as_double(0.0);
					if (!std::isfinite(at) || !std::isfinite(value))
						continue;
					AutomationPoint point;
					point.id = m_project.newId();
					point.position = {time::TimeBase::Musical, toTicks(at, context.seconds)};
					switch (automated.type)
					{
					case AutomationTargetType::Volume:
					case AutomationTargetType::SendLevel:
						point.value = unit == "decibel" ? std::clamp(value, g_minChannelVolume, m_project.maxVolume)
														: gainToVolume(value, m_project.maxVolume);
						break;
					case AutomationTargetType::Pan:
					case AutomationTargetType::PanLeft:
					case AutomationTargetType::PanRight:
						point.value = normalizedToPan(value);
						break;
					case AutomationTargetType::Instrument:
					case AutomationTargetType::Plugin:
					case AutomationTargetType::Strip:
					case AutomationTargetType::SendOn:
					case AutomationTargetType::SendPreFader:
					case AutomationTargetType::DirectRoute:
					case AutomationTargetType::Mute:
					case AutomationTargetType::Controller:
					case AutomationTargetType::PitchBend:
					case AutomationTargetType::ChannelPressure:
					case AutomationTargetType::PolyPressure:
					case AutomationTargetType::MidiEffect:
					case AutomationTargetType::CueSendLevel:
						point.value = std::clamp(value, 0.0, 1.0);
						break;
					}
					point.shape = std::string(element.attribute("interpolation").as_string("linear")) == "hold"
						? AutomationShape::Step
						: AutomationShape::Linear;
					if (automated.type == AutomationTargetType::Mute || automated.type == AutomationTargetType::SendOn)
					{
						point.shape = AutomationShape::Step;
						point.value = std::round(point.value);
					}
					lane->points[point.id] = point;
				}
			}

			void readClip(const pugi::xml_node& clip, const Context& context)
			{
				if (context.track == 0)
					return;
				const double start = context.origin + clip.attribute("time").as_double();
				const double duration = clip.attribute("duration").as_double();
				const double playStart = clip.attribute("playStart").as_double(0.0);
				Context content = context;
				content.fadeIn = 0.0; // a clip inside another one has only its own fades
				content.fadeOut = 0.0;
				if (const pugi::xml_attribute unit = clip.attribute("contentTimeUnit"))
					content.seconds = std::string(unit.as_string()) == "seconds";
				content.origin = content.seconds == context.seconds ? start - playStart : 0.0;
				content.enabled = context.enabled && clip.attribute("enable").as_bool(true);
				if (const std::string color = clip.attribute("color").as_string(""); isColor(color))
					content.color = color;
				if (!clip.attribute("fadeInTime").empty() || !clip.attribute("fadeOutTime").empty())
					readFades(clip, context, start, duration, content);
				const TrackType type = m_project.trackById.at(context.track).type;
				// On an audio track, a clip of clips is an audio part (#471), which mutes rather than its events.
				if (type == TrackType::Audio && context.part == 0 && !clip.child("Clips").empty())
				{
					AudioPart part;
					part.id = m_project.newId();
					part.track = context.track;
					part.name = clip.attribute("name").as_string("");
					if (part.name.empty())
						part.name = m_project.trackById.at(context.track).name;
					const time::Ticks position = toTicks(start, context.seconds);
					part.position = {time::TimeBase::Musical, position};
					part.length = std::max<time::Ticks>(1, toTicks(start + duration, context.seconds) - position);
					part.mute = !clip.attribute("enable").as_bool(true);
					part.color = content.color;
					m_project.audioParts[part.id] = part;
					content.part = part.id;
					content.enabled = context.enabled;
					content.color = context.color; // the part's color is its own, not its events'
				}
				MidiPart* part = nullptr;
				const auto partFor = [&]() -> MidiPart&
				{
					if (part == nullptr)
					{
						part = &addPart(context, start, duration, clip.attribute("name").as_string(""));
						part->mute = !content.enabled;
						part->color = content.color;
					}
					return *part;
				};
				readContent(clip, context, content, start, duration, playStart, type, partFor);
			}

			template <typename PartFor> void readContent(const pugi::xml_node& node, const Context& lane,
				const Context& content, double start, double duration, double playStart, TrackType type,
				PartFor& partFor)
			{
				const bool notes = type == TrackType::Instrument || type == TrackType::Midi;
				const ClipTiming timing{
					content.seconds, playStart, lane.seconds ? start : secondsBetween(0.0, start, false)};
				for (const pugi::xml_node child : node.children())
				{
					const std::string name = child.name();
					if (name == "Notes" && notes)
					{
						readNotes(child, partFor(), timing);
					}
					else if (name == "Points" && notes)
					{
						readPoints(child, partFor(), timing);
					}
					else if (name == "Lanes")
					{
						readContent(child, lane, content, start, duration, playStart, type, partFor);
					}
					else if (name == "Clips")
					{
						for (const pugi::xml_node clip : child.children("Clip"))
							readClip(clip, content);
					}
					else if ((name == "Audio" || name == "Warps") && type == TrackType::Audio)
					{
						const pugi::xml_node audio = name == "Audio" ? child : child.child("Audio");
						const double offset = content.seconds ? playStart : secondsBetween(0.0, playStart, false);
						AudioEvent* event = addAudioEvent(lane, start, duration, offset, audio, content);
						if (event != nullptr && name == "Warps")
							readWarps(child, *event, {lane.seconds, content.seconds, start, duration, playStart});
						// The clip's name, where it isn't the pool clip's, is the event's own (#1313).
						if (const std::string named = node.attribute("name").as_string(""); event != nullptr &&
							std::string(node.name()) == "Clip" && named != m_project.clips.at(event->clip).name)
							event->name = named;
						if (event != nullptr)
							fitFades(*event);
					}
				}
			}

			double secondsBetween(double from, double to, bool seconds) const
			{
				if (seconds)
					return to - from;
				return m_project.tempo.toSeconds(fromBeats(to)) - m_project.tempo.toSeconds(fromBeats(from));
			}

			MidiPart& addPart(const Context& lane, double start, double duration, const std::string& name)
			{
				MidiPart part;
				part.id = m_project.newId();
				part.track = lane.track;
				part.name = name.empty() ? m_project.trackById.at(lane.track).name : name;
				const time::Ticks position = toTicks(start, lane.seconds);
				part.position = {time::TimeBase::Musical, position};
				part.length = std::max<time::Ticks>(1, toTicks(start + duration, lane.seconds) - position);
				return m_project.midiParts[part.id] = std::move(part);
			}

			// Where content of a clip lies: notes and points count from the clip's playStart, in the content's unit.
			struct ClipTiming
			{
				bool seconds = false;
				double playStart = 0.0;
				double startSeconds = 0.0; // the clip's start on the timeline
			};

			// None for a time that isn't finite: such notes and points are left out.
			std::optional<time::Ticks> partTicks(const MidiPart& part, const ClipTiming& timing, double time) const
			{
				double ticks = (time - timing.playStart) * static_cast<double>(time::g_ticksPerQuarter);
				if (timing.seconds)
					ticks = m_project.tempo.toTicksExact(timing.startSeconds + time - timing.playStart) -
						static_cast<double>(part.position.value);
				if (!std::isfinite(ticks))
					return std::nullopt;
				return std::llround(std::clamp(ticks, -g_farthestTicks, g_farthestTicks));
			}

			// Whether a note or point starts before its clip's playStart: it doesn't play, and the part hides it
			// (#2958). Up to a thousandth of a beat before is the file's rounding, and starts with the part.
			static bool startsBefore(time::Ticks& position)
			{
				if (position < -time::g_ticksPerQuarter / 1000)
					return true;
				position = std::max<time::Ticks>(position, 0);
				return false;
			}

			void readNotes(const pugi::xml_node& notes, MidiPart& part, const ClipTiming& timing)
			{
				for (const pugi::xml_node element : notes.children("Note"))
				{
					const auto position = partTicks(part, timing, element.attribute("time").as_double());
					if (!position)
						continue;
					Note note;
					note.id = m_project.newId();
					note.position = *position;
					const double start =
						static_cast<double>(part.position.value) + static_cast<double>(note.position); // in ticks
					note.length = std::max<time::Ticks>(1,
						ticksAfter(m_project.tempo, start, element.attribute("duration").as_double(), timing.seconds));
					note.pitch = static_cast<uint8_t>(std::clamp(element.attribute("key").as_int(60), 0, 127));
					note.channel = static_cast<uint8_t>(std::clamp(element.attribute("channel").as_int(0), 0, 15));
					const double velocity = std::clamp(element.attribute("vel").as_double(0.8), 0.0, 1.0);
					note.velocity = static_cast<uint16_t>(std::lround(velocity * g_maxVelocity));
					const double release = std::clamp(
						element.attribute("rel").as_double(g_defaultReleaseVelocity / g_maxVelocity), 0.0, 1.0);
					note.releaseVelocity = static_cast<uint16_t>(std::lround(release * g_maxVelocity));
					const bool hidden = startsBefore(note.position);
					note.expressions = readNoteExpressions(element, note, m_project.tempo, start, timing.seconds,
						hidden ? m_hiddenRampPoints : m_rampPoints);
					(hidden ? part.hiddenNotes : part.notes)[note.id] = note;
				}
			}

			void readPoints(const pugi::xml_node& points, MidiPart& part, const ClipTiming& timing)
			{
				const pugi::xml_node target = points.child("Target");
				const std::string expression = target.attribute("expression").as_string("");
				ControllerType type = ControllerType::Control;
				if (!controllerTypeOf(expression, type))
					return;
				const int number = std::clamp(
					target.attribute(type == ControllerType::PolyPressure ? "key" : "controller").as_int(0), 0, 127);
				const int channel = std::clamp(target.attribute("channel").as_int(0), 0, 15);
				for (const pugi::xml_node point : points.children("RealPoint"))
				{
					const auto position = partTicks(part, timing, point.attribute("time").as_double());
					if (!position)
						continue;
					Controller controller;
					controller.id = m_project.newId();
					controller.type = type;
					controller.position = *position;
					controller.number = static_cast<uint8_t>(usesNumber(type) ? number : 0);
					controller.channel = static_cast<uint8_t>(channel);
					const double value = std::clamp(point.attribute("value").as_double(0.0), 0.0, 1.0);
					controller.value = static_cast<uint32_t>(std::llround(value * g_maxControllerValue));
					(startsBefore(controller.position) ? part.hiddenControllers : part.controllers)[controller.id] =
						controller;
				}
			}

			ObjectId clipFor(const pugi::xml_node& audio)
			{
				const pugi::xml_node file = audio.child("File");
				const std::string xmlPath = file.attribute("path").as_string("");
				if (xmlPath.empty())
					return 0;
				const auto found = m_clips.find(xmlPath);
				if (found != m_clips.end())
					return found->second;

				MediaFile media;
				media.id = m_project.newId();
				const bool external = file.attribute("external").as_bool(false);
				media.path = resolvedPath(xmlPath, external);
				// An embedded file that isn't extracted isn't read: its path is the entry's name in the file.
				std::optional<AudioFileInfo> info;
				if (external || !m_mediaFolder.empty())
				{
					try
					{
						info = AudioFileReader::open(media.path)->info();
					}
					catch (const AudioFileError&)
					{
						info.reset(); // a missing or unreadable file
					}
				}
				if (info)
				{
					media.sampleRate = info->sampleRate;
					media.channels = info->channels;
					media.length = info->frames;
				}
				else // what project.xml says about it
				{
					media.sampleRate = audio.attribute("sampleRate").as_double(48000.0);
					media.channels = audio.attribute("channels").as_int(2);
					media.length = std::llround(audio.attribute("duration").as_double() * media.sampleRate);
				}
				media.channels = std::clamp(media.channels, 1, g_maxAudioChannels);
				m_project.media[media.id] = media;
				Clip clip;
				clip.id = m_project.newId();
				clip.name = pathOf(xmlPath).stem().u8string();
				clip.media = media.id;
				m_project.clips[clip.id] = clip;
				return m_clips[xmlPath] = clip.id;
			}

			// Fade times in seconds. In beats they count from the clip's start and end.
			void readFades(
				const pugi::xml_node& clip, const Context& lane, double start, double duration, Context& content) const
			{
				const pugi::xml_attribute unit = clip.attribute("fadeTimeUnit");
				const bool beats = !unit.empty() ? std::string(unit.as_string()) == "beats" : !lane.seconds;
				const double fadeIn = std::max(0.0, clip.attribute("fadeInTime").as_double());
				const double fadeOut = std::max(0.0, clip.attribute("fadeOutTime").as_double());
				if (!beats)
				{
					content.fadeIn = fadeIn;
					content.fadeOut = fadeOut;
					return;
				}
				const double first = lane.seconds ? toBeats(m_project.tempo.toTicks(start)) : start;
				const double last =
					lane.seconds ? toBeats(m_project.tempo.toTicks(start + duration)) : start + duration;
				content.fadeIn = secondsBetween(first, first + fadeIn, false);
				content.fadeOut = secondsBetween(last - fadeOut, last, false);
			}

			AudioEvent* addAudioEvent(const Context& lane, double start, double duration, double offset,
				const pugi::xml_node& audio, const Context& content)
			{
				const bool mute = !content.enabled;
				const ObjectId clipId = clipFor(audio);
				if (clipId == 0)
					return nullptr;
				const MediaFile& media = m_project.media.at(m_project.clips.at(clipId).media);
				AudioEvent event;
				event.id = m_project.newId();
				event.track = lane.track;
				event.clip = clipId;
				event.mute = mute;
				event.color = content.color;
				event.part = content.part;

				event.position = {time::TimeBase::Musical, toTicks(start, lane.seconds)};
				event.offset = std::clamp<time::Samples>(
					std::llround(offset * media.sampleRate), 0, std::max<time::Samples>(0, media.length - 1));
				const double seconds = secondsBetween(start, start + duration, lane.seconds);
				const time::Samples played = std::llround(seconds * media.sampleRate);
				event.length = std::min<time::Samples>(played, media.length - event.offset);
				// Linear fades, within what the clip plays for: fitFades shortens them to the event's room.
				event.fadeIn.length = std::clamp<time::Samples>(
					std::llround(content.fadeIn * media.sampleRate), 0, std::max<time::Samples>(0, played));
				event.fadeOut.length = std::clamp<time::Samples>(std::llround(content.fadeOut * media.sampleRate), 0,
					std::max<time::Samples>(0, played - event.fadeIn.length));
				if (event.length <= 0)
					return nullptr;
				return &(m_project.audioEvents[event.id] = event);
			}

			// Shortens an event's fades to fit if they don't: into its length, or on a warped event what it plays
			// for, where they play (fadeRoom, #1183).
			void fitFades(AudioEvent& event) const
			{
				const time::Samples room = fadeRoom(m_project, event);
				event.fadeIn.length = std::min(event.fadeIn.length, room);
				event.fadeOut.length = std::min(event.fadeOut.length, room - event.fadeIn.length);
			}

			// Where a clip with Warps lies: its lane's and its content's units, its start and duration in the lane's
			// unit and its playStart in the content's.
			struct WarpsClip
			{
				bool laneSeconds = false; // the lane counts in seconds
				bool contentSeconds = false;
				double start = 0.0;
				double duration = 0.0;
				double playStart = 0.0;
			};

			// A Warps element's points (time in its timeUnit from the content's start, contentTime in seconds of the
			// audio) as the warp of a clip of the event's own: in beats musical mode, whose definition puts the beats
			// where the points do, in seconds a stretch and free warp markers (secondsFromWarps). Points that GNUbase's
			// warp can't play, such as sections beyond the real-time range, leave the event unwarped.
			void readWarps(const pugi::xml_node& warps, AudioEvent& event, const WarpsClip& where)
			{
				if (std::string(warps.attribute("contentTimeUnit").as_string("seconds")) != "seconds")
					return;
				const pugi::xml_attribute unit = warps.attribute("timeUnit");
				const bool beats = unit.empty() ? !where.contentSeconds : std::string(unit.as_string()) == "beats";
				std::vector<dsp::WarpPoint> points; // source: the audio's seconds, target: the content's time
				for (const pugi::xml_node warp : warps.children("Warp"))
					points.push_back({warp.attribute("contentTime").as_double(), warp.attribute("time").as_double()});
				std::sort(points.begin(), points.end(),
					[](const dsp::WarpPoint& a, const dsp::WarpPoint& b) { return a.target < b.target; });
				if (points.size() < 2)
					return;
				for (size_t i = 1; i < points.size(); ++i)
					if (points[i].source <= points[i - 1].source || points[i].target <= points[i - 1].target ||
						!std::isfinite(points[i].source) || !std::isfinite(points[i].target))
						return;
				Clip clip = m_project.clips.at(event.clip);
				const MediaFile& media = m_project.media.at(clip.media);
				const double rate = media.sampleRate;
				const auto frameAt = [&points, rate](double time) { return dsp::warpSource(points, time) * rate; };
				double end = where.playStart + where.duration;
				if (!beats)
					end =
						where.playStart + secondsBetween(where.start, where.start + where.duration, where.laneSeconds);
				else if (where.laneSeconds)
					end = where.playStart + toBeats(m_project.tempo.toTicks(where.start + where.duration)) -
						toBeats(m_project.tempo.toTicks(where.start));
				// Untrusted values: within the audio before they are rounded (#1184).
				const double first = frameAt(where.playStart);
				const double last = frameAt(end);
				const auto frames = static_cast<double>(media.length);
				if (!std::isfinite(first) || !std::isfinite(last) || first < 0.0 || first >= frames || last <= first)
					return;
				const auto offset = std::llround(first);
				const time::Samples length =
					std::min<time::Samples>(std::llround(std::min(last, frames)) - offset, media.length - offset);
				if (offset >= media.length || length <= 0)
					return;
				const ObjectId shared = clip.id;
				clip.id = m_project.newId();
				clip.warp = {};
				if (beats &&
					!beatsFromWarps(
						clip.warp, frameAt, points.front().target, dsp::warpTarget(points, 0.0), rate, media.length))
					return;
				if (!beats && !secondsFromWarps(clip.warp, points, rate, media.length))
					return;
				event.offset = offset;
				event.length = length;
				if (!warped(clip)) // the points play the audio as it is
					return;
				m_project.clips[clip.id] = clip;
				m_warpedCopies[shared].push_back(clip.id);
				event.clip = clip.id;
			}

			// readWarps gives each warped event a copy of its file's clip: events whose copies warp alike share one,
			// and a file's clip that no event plays any more takes the warp of the first copy (#1183).
			void shareWarpedClips()
			{
				for (const auto& [shared, copies] : m_warpedCopies)
				{
					const ObjectId file = shared;
					const bool played = std::any_of(m_project.audioEvents.begin(), m_project.audioEvents.end(),
						[file](const auto& entry) { return entry.second.clip == file; });
					std::map<ObjectId, ObjectId> into; // a copy that goes, and the clip its events play instead
					std::vector<ObjectId> kept;
					for (const ObjectId copy : copies)
					{
						const ClipWarp& warp = m_project.clips.at(copy).warp;
						const auto same = std::find_if(kept.begin(), kept.end(),
							[this, &warp](ObjectId each) { return m_project.clips.at(each).warp == warp; });
						if (same != kept.end())
						{
							into[copy] = *same;
						}
						else if (!played && kept.empty())
						{
							m_project.clips.at(file).warp = warp;
							into[copy] = file;
							kept.push_back(file);
						}
						else
						{
							kept.push_back(copy);
						}
					}
					for (auto& entry : m_project.audioEvents)
						if (const auto found = into.find(entry.second.clip); found != into.end())
							entry.second.clip = found->second;
					for (const auto& entry : into)
						m_project.clips.erase(entry.first);
				}
			}

			// Points in seconds as a warp: on a straight line a stretch alone (#2975), else free warp markers, which
			// keep the audio of the first point and the clip's ends where they are. Where the ends don't stay, as when
			// the audio up to the clip's end is stretched, or the markers would leave the real-time range, the markers
			// come with the stretch from the first point to the last. false if neither plays within the range.
			static bool secondsFromWarps(
				ClipWarp& warp, const std::vector<dsp::WarpPoint>& points, double rate, time::Samples length)
			{
				const auto frames = static_cast<double>(length);
				// Only what lies within the audio.
				const double from = std::max(points.front().source, 0.0);
				const double to = std::min(points.back().source, frames / rate);
				if (to <= from)
					return false;
				std::vector<dsp::WarpPoint> inside{{from, dsp::warpTarget(points, from)}};
				for (const dsp::WarpPoint& point : points)
					if (point.source > from && point.source < to)
						inside.push_back(point);
				inside.push_back({to, dsp::warpTarget(points, to)});
				inside = withoutStraightPoints(inside);
				const double start = inside.front().target;
				// Rounded, so that events stretched alike get the same one from times that aren't quite.
				const double overall = std::round((inside.back().target - start) / (to - from) * 1e9) / 1e9;
				if (overall < dsp::g_minRealtimeRatio || overall > dsp::g_maxRealtimeRatio)
					return false;
				if (inside.size() == 2)
				{
					warp.stretch = overall;
					return true;
				}
				for (const double stretch : {1.0, overall})
				{
					warp.stretch = stretch;
					warp.markers.clear();
					bool fits = true;
					for (const dsp::WarpPoint& point : inside)
					{
						const double position = point.source * rate;
						const double target = (from + ((point.target - start) / stretch)) * rate;
						if (position < 0.5 || position > frames - 0.5) // the clip's ends stay put
							fits = fits && std::abs(target - position) <= 1.0;
						else if (target > 0.0 && target < frames)
							warp.markers.push_back({std::llround(position), std::llround(target)});
						else
							fits = false;
					}
					if (!fits)
						continue;
					try
					{
						checkMarkers(warp, length, {});
						return true;
					}
					catch (const CommandError&)
					{
						continue;
					}
				}
				return false;
			}

			// Musical mode with a definition whose beat 0 is the content's first whole beat within the audio, its tempo
			// that of that beat and edited beats where the content's tempo bends. false if a beat's tempo is out of
			// range, which also bounds the beats of a file's untrusted Warps. zero is the time where the audio starts.
			template <typename FrameAt> static bool beatsFromWarps(
				ClipWarp& warp, const FrameAt& frameAt, double from, double zero, double rate, time::Samples length)
			{
				double first = std::max(std::floor(from), std::ceil(zero));
				if (frameAt(first) < 0.0) // rounding
					first += 1.0;
				const double framesPerBeat = frameAt(first + 1.0) - frameAt(first);
				if (!(framesPerBeat > 0.0))
					return false;
				warp.musical = true;
				warp.tempo = rate * 60.0 / framesPerBeat;
				warp.gridStart = std::llround(frameAt(first));
				if (warp.tempo < time::g_minBpm || warp.tempo > time::g_maxBpm || warp.gridStart >= length)
					return false;
				std::vector<dsp::WarpPoint> grid; // source: the beat, target: the frame
				for (int64_t beat = 0; frameAt(first + static_cast<double>(beat)) < static_cast<double>(length); ++beat)
				{
					const double frame = frameAt(first + static_cast<double>(beat));
					if (const double tempo = beat == 0 ? warp.tempo : rate * 60.0 / (frame - grid.back().target);
						tempo < time::g_minBpm || tempo > time::g_maxBpm)
						return false;
					grid.push_back({static_cast<double>(beat), frame});
				}
				grid.push_back({grid.back().source + 1.0, grid.back().target + framesPerBeat});
				for (const dsp::WarpPoint& point : withoutStraightPoints(grid))
					if (point.source > 0.0 && point.source < grid.back().source)
						warp.beats.push_back({std::llround(point.source), std::llround(point.target)});
				return true;
			}

			// The arrangement's markers become position markers on a marker track at the top, numbered in timeline
			// order.
			void readMarkers(const pugi::xml_node& markers)
			{
				if (!markers.child("Marker"))
					return;
				Track track;
				track.id = m_project.newId();
				track.type = TrackType::Marker;
				track.name = "Markers";
				m_project.trackById[track.id] = track;
				m_project.tracks.insert(m_project.tracks.begin(), track.id);
				m_project.activeMarkerTrack = track.id;

				const bool seconds = std::string(markers.attribute("timeUnit").as_string("beats")) == "seconds";
				std::vector<Marker> read;
				for (const pugi::xml_node element : markers.children("Marker"))
				{
					Marker marker;
					marker.id = m_project.newId();
					marker.track = track.id;
					marker.position = {
						time::TimeBase::Musical, toTicks(element.attribute("time").as_double(), seconds)};
					marker.end = marker.position;
					marker.name = element.attribute("name").as_string("");
					const std::string color = element.attribute("color").as_string("");
					marker.color = isColor(color) ? color : std::string();
					read.push_back(marker);
				}
				std::stable_sort(read.begin(), read.end(),
					[](const Marker& a, const Marker& b) { return a.position.value < b.position.value; });
				int number = 0;
				for (Marker& marker : read)
				{
					marker.number = ++number;
					m_project.markers[marker.id] = marker;
				}
			}

			ZipReader& m_zip;
			std::filesystem::path m_fileFolder;
			std::filesystem::path m_mediaFolder;
			Project m_project = newProject();
			bool m_firstMaster = true;
			std::map<std::string, ObjectId> m_tracks;   // project.xml track id -> track
			std::map<std::string, ObjectId> m_channels; // project.xml channel id -> channel or bus
			std::vector<std::pair<ObjectId, std::string>> m_destinations;
			struct SendDestination
			{
				ObjectId channel = 0;
				size_t index = 0;
				std::string destination;
			};
			std::vector<SendDestination> m_sendDestinations;
			std::map<std::string, ObjectId> m_clips;                  // media path in project.xml -> clip
			std::map<ObjectId, std::vector<ObjectId>> m_warpedCopies; // a file's clip -> the copies readWarps made
			// project.xml parameter id -> the track whose channel has it, and which one it is
			std::map<std::string, std::pair<ObjectId, AutomationTargetType>> m_parameters;
			std::map<std::string, std::pair<ObjectId, AutomationTarget>> m_sendParameters;
			std::map<std::string, std::string> m_resolved; // media path in project.xml -> path on disk
			std::set<files::FileIdentity> m_extracted;     // the files this load extracted, for freeTarget
			size_t m_rampPoints = 0;                       // readNoteExpressions' count
			size_t m_hiddenRampPoints = 0;                 // and that of hidden notes, which take none from the others
		};
	}

	std::vector<std::string> saveDawProject(
		const Project& project, const std::string& path, const DawProjectSaveOptions& options)
	{
		const std::filesystem::path fileFolder =
			std::filesystem::absolute(pathOf(path)).parent_path().lexically_normal();
		// Other applications don't know layers: the layers' tracks hold copies of the source's parts in project.xml.
		std::optional<Project> layered;
		if (!project.layered.empty())
			layered = withLayerParts(project);
		Exporter exporter(layered ? *layered : project, options.embedMedia, fileFolder);
		const std::string xml = exporter.projectXml();
		Json document = toJson(project);
		document["nextId"] = project.nextId;
		document["snap"] = toJson(project.snap, true); // with a newer build's grid types
		document["nudge"] = toJson(project.nudge);
		if (project.transport)
			document["transport"] = toJson(*project.transport);
		if (!project.instrumentNames.empty())
			document["instrumentNames"] = project.instrumentNames;
		Json media = Json::object();
		for (const auto& [id, mediaPath] : exporter.mediaPaths())
			media[std::to_string(id)] = mediaPath;
		// The project lists the same media files as the file has paths for.
		Json& listed = document["media"];
		for (auto item = listed.begin(); item != listed.end();)
			item =
				exporter.mediaPaths().count(item->at("id").get<ObjectId>()) != 0 ? std::next(item) : listed.erase(item);
		// Frozen tracks' freeze files go with the media files: into the file, or else referred to relative to the file
		// if they are in its folder, so that they move with it. Files from before "frozen" have only the paths in the
		// project. One that isn't there to embed is referred to by its absolute path: a relative one could name an
		// embedded file, as the file's entries are looked up in any case. Such files are missing as media files are,
		// and one that the file system can't say is there is embedded, so that reading it fails the save (#1736).
		Json frozen = Json::object();
		std::set<std::string> missingFreezes;
		// Each file goes in once, under a name that no other one has, also in another case: they are extracted into
		// one folder. Where the file system folds a letter's case that this folding doesn't (a non-ASCII one on
		// Windows and macOS), the extraction keeps the entries apart (Importer::freeTarget).
		std::map<std::string, std::string> embeddedFiles; // freeze file or picture -> entry in the file
		std::set<std::string> taken;                      // the entries in lowercase
		const auto embed = [&embeddedFiles, &taken](const std::string& file, const std::string& folder)
		{
			auto found = embeddedFiles.find(file);
			if (found == embeddedFiles.end())
			{
				const std::string name = pathOf(file).filename().u8string();
				std::string entry = folder + "/" + name;
				for (int copy = 2; !taken.insert(foldedName(pathOf(entry))).second; ++copy)
				{
					entry = folder;
					entry += "/" + std::to_string(copy) + "-" + name;
				}
				found = embeddedFiles.emplace(file, entry).first;
			}
			return found->second;
		};
		for (const auto& [id, track] : project.trackById)
		{
			if (!track.frozen)
				continue;
			std::string stored = referencePath(track.frozen->path, fileFolder);
			std::error_code error;
			if (options.embedMedia && !std::filesystem::exists(pathOf(track.frozen->path), error) && !error)
			{
				const std::filesystem::path absolute = std::filesystem::absolute(pathOf(track.frozen->path), error);
				stored = error ? track.frozen->path : absolute.lexically_normal().u8string();
				missingFreezes.insert(track.frozen->path);
			}
			else if (options.embedMedia)
			{
				stored = embed(track.frozen->path, "freeze");
			}
			frozen[std::to_string(id)] = stored;
		}
		// Track pictures likewise, so that a project keeps them when it moves (the reference keeps them with the
		// project too, in its folder Track Pictures). A missing one is referred to where it was, as nothing plays it,
		// and not listed as missing; while embedding, by its absolute path, as a relative one could name an embedded
		// file, as with freeze files above.
		Json pictures = Json::object();
		for (const auto& [id, track] : project.trackById)
		{
			if (track.picture.empty())
				continue;
			std::error_code error;
			std::string stored = referencePath(track.picture, fileFolder);
			if (options.embedMedia && std::filesystem::is_regular_file(pathOf(track.picture), error))
			{
				stored = embed(track.picture, "pictures");
			}
			else if (options.embedMedia)
			{
				const std::filesystem::path absolute = std::filesystem::absolute(pathOf(track.picture), error);
				stored = error ? track.picture : absolute.lexically_normal().u8string();
			}
			pictures[std::to_string(id)] = stored;
		}
		Json extension = {{"format", g_extensionFormat}, {"application", std::string("GNUbase ") + version()},
			{"projectXml", checksum(xml)}, {"media", media}, {"frozen", frozen}, {"pictures", pictures},
			{"project", document}};
		if (!options.templateCategory.empty())
			extension["templateCategory"] = options.templateCategory;

		pugi::xml_document metadata;
		pugi::xml_node metadataRoot = metadata.append_child("MetaData");
		metadataRoot.append_child("Title").text() = project.name.c_str();
		if (!options.comment.empty())
			metadataRoot.append_child("Comment").text() = options.comment.c_str();
		std::ostringstream metadataXml;
		metadata.save(metadataXml, "  ", pugi::format_default, pugi::encoding_utf8);

		// Written next to the file and then moved over it, so a failed save leaves the old file as it was.
		const std::string temporary = path + ".saving";
		try
		{
			ZipWriter zip(temporary);
			zip.add("project.xml", xml);
			zip.add("metadata.xml", metadataXml.str());
			zip.add(g_extensionEntry, extension.dump(1, '\t'));
			if (options.preview && options.preview->channels > 0 && !options.preview->samples.empty() &&
				options.preview->samples.size() % static_cast<size_t>(options.preview->channels) == 0)
			{
				const std::vector<char> preview = previewBytes(*options.preview);
				zip.add(g_previewEntry, preview.data(), preview.size(), true);
			}
			for (const auto& [entry, state] : exporter.stateFiles())
				zip.add(entry, state->data(), state->size(), false);
			if (options.embedMedia)
				for (const auto& [id, mediaPath] : exporter.mediaPaths())
				{
					if (!exporter.embedded(id))
						continue;
					const std::vector<char> bytes = readBytes(project.media.at(id).path);
					zip.add(mediaPath, bytes.data(), bytes.size(), false);
				}
			for (const auto& [file, entry] : embeddedFiles)
			{
				const std::vector<char> bytes = readBytes(file);
				zip.add(entry, bytes.data(), bytes.size(), false);
			}
			zip.finish();
			moveOver(temporary, path);
		}
		catch (...)
		{
			// The writer is closed by now; a full disk or a media file that can't be read leaves nothing behind.
			std::error_code ignored;
			std::filesystem::remove(pathOf(temporary), ignored);
			throw;
		}
		std::vector<std::string> missing = exporter.missing();
		missing.insert(missing.end(), missingFreezes.begin(), missingFreezes.end());
		return missing;
	}

	DawProjectInfo readDawProjectInfo(const std::string& path)
	{
		ZipReader zip(path);
		DawProjectInfo info;
		if (zip.contains("metadata.xml"))
		{
			const std::string xml = zip.text("metadata.xml");
			pugi::xml_document metadata;
			if (metadata.load_buffer(xml.data(), xml.size()))
				info.comment = metadata.child("MetaData").child("Comment").text().as_string();
		}
		if (zip.contains(g_extensionEntry))
		{
			const Json extension = Json::parse(zip.text(g_extensionEntry), nullptr, false);
			if (extension.is_object() && extension.contains("templateCategory") &&
				extension.at("templateCategory").is_string())
				info.templateCategory = extension.at("templateCategory").get<std::string>();
		}
		return info;
	}

	std::optional<DawProjectPreview> readDawProjectPreview(const std::string& path)
	{
		ZipReader zip(path);
		if (!zip.contains(g_previewEntry))
			return std::nullopt;
		return previewFromBytes(zip.bytes(g_previewEntry));
	}

	bool dawProjectHasPreview(const std::string& path)
	{
		ZipReader zip(path);
		return zip.contains(g_previewEntry);
	}

	bool dawProjectEmbedsMedia(const std::string& path)
	{
		ZipReader zip(path);
		return zip.containsFolder("audio") || zip.containsFolder("freeze") || zip.containsFolder("pictures");
	}

	Project loadDawProject(const std::string& path, const std::string& mediaFolder, bool extractMedia,
		std::vector<std::string>* warnings, bool* unread)
	{
		ZipReader zip(path);
		const std::string xml = zip.text("project.xml");
		pugi::xml_document document;
		const pugi::xml_parse_result parsed = document.load_buffer(xml.data(), xml.size());
		if (!parsed)
			throw DawProjectError("can't read project.xml in " + path + ": " + parsed.description());
		const pugi::xml_node root = document.child("Project");
		if (!root)
			throw DawProjectError(path + " has no DAWproject project");

		Importer importer(zip, std::filesystem::absolute(pathOf(path)).parent_path(),
			extractMedia ? pathOf(mediaFolder) : std::filesystem::path());
		Project fromXml = importer.load(root);
		cutAtLongest(fromXml);
		const auto warn = [&](const std::string& warning)
		{
			logging::warning("{}: {}", path, warning);
			if (warnings != nullptr)
				warnings->push_back(warning);
		};
		const auto warnOfRamps = [&]
		{
			if (importer.leftOutRampSteps())
				warn("The ramps in the notes' expression have more than " + std::to_string(g_maxRampPoints) +
					" steps. The rest was left out, and the values hold up to the ramps' ends there.");
		};
		if (!zip.contains(g_extensionEntry))
		{
			warnOfRamps();
			return fromXml;
		}
		const size_t warned = warnings != nullptr ? warnings->size() : 0;
		// project.xml still describes the project, without what only GNUbase's data has.
		const auto fallBack = [&](const std::string& reason)
		{
			if (warnings != nullptr)
				warnings->resize(warned); // repairs of the data that isn't used
			warn(reason + " The project was opened from its project.xml, without what only GNUbase's data has.");
			warnOfRamps();
			if (unread != nullptr)
				*unread = true;
			return std::move(fromXml);
		};
		try
		{
			Json extension = Json::parse(zip.text(g_extensionEntry));
			if (const Json format = extension.value("format", Json(0)); format != g_extensionFormat)
				return fallBack("GNUbase's data in the file has the format " + format.dump() +
					", which this version doesn't know.");
			if (extension.value("projectXml", "") != checksum(xml))
				return fallBack("Another application changed the file since GNUbase saved it.");
			Json& native = extension.at("project");
			const double sampleRate = native.at("sampleRate").get<double>();
			const double repairedRate = std::clamp(sampleRate, g_lowestSampleRate, g_highestSampleRate);
			native["sampleRate"] = repairedRate;
			Project project = projectFromJson(extension.at("project"), warnings);
			if (repairedRate != sampleRate && std::isfinite(sampleRate) && sampleRate > 0.0)
			{
				project.sampleRate = sampleRate;
				changeSampleRate(project, repairedRate);
			}
			const Json& media = extension.at("media");
			for (auto& [id, file] : project.media)
			{
				const auto stored = media.find(std::to_string(id));
				if (stored != media.end())
					file.path = importer.resolvedPath(
						stored->get<std::string>(), !zip.containsExactly(stored->get<std::string>()));
			}
			const Json frozen = extension.value("frozen", Json::object());
			for (auto& [id, track] : project.trackById)
			{
				if (!track.frozen)
					continue;
				if (const auto stored = frozen.find(std::to_string(id)); stored != frozen.end())
					track.frozen->path = importer.resolvedPath(
						stored->get<std::string>(), !zip.containsExactly(stored->get<std::string>()));
			}
			const Json pictures = extension.value("pictures", Json::object()); // none in files from before
			for (auto& [id, track] : project.trackById)
				if (const auto stored = pictures.find(std::to_string(id)); stored != pictures.end())
					track.picture = importer.resolvedPath(
						stored->get<std::string>(), !zip.containsExactly(stored->get<std::string>()));
			// The buttons a freeze locks are off (track.freeze), also when a file from before says they are on.
			for (auto& entry : project.channels)
				if (lockedByFreeze(project, entry.second))
					entry.second.monitor = entry.second.recordEnable = false;
			// A clip in musical mode without a tempo, which only a file edited elsewhere holds, would take the
			// project's at its first event whenever it plays, so its length in beats would change with the tempo,
			// such as by a MIDI file import (#1288). It keeps the tempo it has now.
			for (auto& entry : project.clips)
				if (entry.second.warp.musical && entry.second.warp.tempo <= 0.0)
					entry.second.warp.tempo = definitionTempo(project, entry.second);
			if (warnings != nullptr && repairedRate != sampleRate)
				warnings->push_back("The project's sample rate was clamped from " + Json(sampleRate).dump() + " to " +
					Json(repairedRate).dump() + " Hz; GNUbase-only data was kept. " +
					(sampleRate > 0.0
							? "Linear positions keep their time within the project bounds."
							: "The old rate has no meaningful time scale; sample counts were left unchanged."));
			return project;
		}
		catch (const std::overflow_error&)
		{
			// An unsupported id range must fail the load, rather than silently lose native data through the XML
			// fallback.
			throw;
		}
		catch (const std::exception& error)
		{
			return fallBack(std::string("GNUbase's data in the file can't be read: ") + error.what() + ".");
		}
	}

	void saveTempoTrack(const TempoTrackFile& file, const std::string& path)
	{
		pugi::xml_document document;
		pugi::xml_node declaration = document.append_child(pugi::node_declaration);
		declaration.append_attribute("version") = "1.0";
		declaration.append_attribute("encoding") = "UTF-8";
		pugi::xml_node root = document.append_child("TempoTrack");
		root.append_attribute("version") = "1.0";
		pugi::xml_node application = root.append_child("Application");
		application.append_attribute("name") = "GNUbase";
		application.append_attribute("version") = version();
		writeTransport(root, file.tempo, file.signatures);
		const pugi::xml_node arrangement = root.append_child("Arrangement");
		writeTempoAutomation(arrangement, file.tempo);
		writeSignatureAutomation(arrangement, file.signatures);
		std::ostringstream xml;
		document.save(xml, "  ", pugi::format_default, pugi::encoding_utf8);
		const std::string text = xml.str();
		// Written next to the file and then moved over it, as saveDawProject does, so a failed export leaves the
		// earlier file as it was (#771).
		const std::string temporary = path + ".saving";
		detail::File out = detail::openFile(temporary, "wb");
		if (!out)
			throw DawProjectError("can't write " + path + ": " + detail::lastError());
		try
		{
			if (std::fwrite(text.data(), 1, text.size(), out.get()) != text.size() || !detail::closeFile(out))
				throw DawProjectError("can't write " + path + ": " + detail::lastError());
			moveOver(temporary, path);
		}
		catch (...)
		{
			out.reset(); // Windows doesn't remove an open file
			std::error_code ignored;
			std::filesystem::remove(pathOf(temporary), ignored);
			throw;
		}
	}

	TempoTrackFile loadTempoTrack(const std::string& path)
	{
		const std::vector<char> bytes = readBytes(path);
		pugi::xml_document document;
		const pugi::xml_parse_result parsed = document.load_buffer(bytes.data(), bytes.size());
		if (!parsed)
			throw DawProjectError("can't read " + path + ": " + parsed.description());
		const pugi::xml_node root = document.child("TempoTrack");
		if (!root)
			throw DawProjectError(path + " has no tempo track");
		return readTempoAndSignatures(root);
	}
}
