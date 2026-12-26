// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/au/auformat.h"

#include "platform/log.h"
#include "pluginhost/au/auplugin.h"
#include "pluginhost/au/cfutil.h"

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		// A four-character code as Info.plist has it, or nothing.
		std::optional<OSType> codeOf(CFDictionaryRef component, CFStringRef key)
		{
			const std::string text = au::textOf(CFDictionaryGetValue(component, key));
			if (text.size() != 4)
				return std::nullopt;
			OSType code = 0;
			for (const char c : text)
				code = (code << 8) | static_cast<unsigned char>(c);
			return code;
		}

		// A code as text, or as eight hexadecimal digits if it has characters that can't be shown.
		std::string textOfCode(OSType code)
		{
			std::string text;
			for (int shift = 24; shift >= 0; shift -= 8)
				text.push_back(static_cast<char>((code >> shift) & 0xFF));
			if (std::all_of(text.begin(), text.end(), [](char c) { return c >= ' ' && c <= '~'; }))
				return text;
			char digits[9] = {};
			std::snprintf(digits, sizeof(digits), "%08x", static_cast<unsigned>(code));
			return digits;
		}

		// What a unit is, in CLAP's feature names; null for the types that are no plugins: mixers, converters, output
		// devices, panners and offline effects.
		const char* featureOf(OSType type, OSType manufacturer)
		{
			switch (type)
			{
			case kAudioUnitType_MusicDevice:
				return "instrument";
			case kAudioUnitType_Generator:
				// The system's play files and buffers that only a program can give them.
				return manufacturer == kAudioUnitManufacturer_Apple ? nullptr : "instrument";
			case kAudioUnitType_Effect:
			case kAudioUnitType_MusicEffect:
				return "audio-effect";
			case kAudioUnitType_MIDIProcessor:
				return "note-effect";
			default:
				return nullptr;
			}
		}

		std::string versionText(uint32_t version)
		{
			return std::to_string(version >> 16) + "." + std::to_string((version >> 8) & 0xFF) + "." +
				std::to_string(version & 0xFF);
		}

		// Makes a factory function's unit known, for this process only: this file's unit, whatever is installed under
		// the same codes. The system takes each only once, so a file that is loaded again gets the component it had.
		AudioComponent registerUnit(
			const AudioComponentDescription& description, const std::string& name, UInt32 version, void* factory)
		{
			static std::map<std::tuple<OSType, OSType, OSType, void*>, AudioComponent> known;
			AudioComponent& component = known[{
				description.componentType, description.componentSubType, description.componentManufacturer, factory}];
			if (component == nullptr)
				component = AudioComponentRegister(&description, au::toCf(name).get(), version,
					reinterpret_cast<AudioComponentFactoryFunction>(factory));
			return component;
		}

		class AuFactory final : public plugin::Factory
		{
		public:
			explicit AuFactory(const std::string& path)
			{
				const au::Cf<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(
					nullptr, reinterpret_cast<const UInt8*>(path.data()), static_cast<CFIndex>(path.size()), true));
				au::Cf<CFBundleRef> bundle(url ? CFBundleCreate(nullptr, url.get()) : nullptr);
				if (!bundle)
					throw std::runtime_error("no bundle: " + path);
				const auto* const list = static_cast<CFArrayRef>(
					CFBundleGetValueForInfoDictionaryKey(bundle.get(), CFSTR("AudioComponents")));
				if (list == nullptr || CFGetTypeID(list) != CFArrayGetTypeID())
					return; // another kind of component, such as the system's script languages: no plugins
				for (CFIndex i = 0; i < CFArrayGetCount(list); ++i)
				{
					const auto* const component = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
					if (CFGetTypeID(component) == CFDictionaryGetTypeID())
						add(bundle.get(), component, path);
				}
				// The registered components and their objects are in the library, which stays loaded: never released.
				static_cast<void>(bundle.release());
			}

			size_t count() const override { return m_descriptors.size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }

			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override
			{
				for (size_t i = 0; i < m_descriptors.size(); ++i)
					if (m_descriptors[i].id == id)
						return std::make_unique<au::AuPlugin>(m_components[i], m_descriptors[i], host);
				return nullptr;
			}

		private:
			void add(CFBundleRef bundle, CFDictionaryRef component, const std::string& path)
			{
				const std::optional<OSType> type = codeOf(component, CFSTR("type"));
				const std::optional<OSType> subtype = codeOf(component, CFSTR("subtype"));
				const std::optional<OSType> manufacturer = codeOf(component, CFSTR("manufacturer"));
				if (!type || !subtype || !manufacturer)
					return;
				const char* const feature = featureOf(*type, *manufacturer);
				if (feature == nullptr)
					return;
				if (CFErrorRef failure = nullptr; CFBundleLoadExecutableAndReturnError(bundle, &failure) == FALSE)
				{
					const au::Cf<CFErrorRef> error(failure);
					throw std::runtime_error("cannot load " + path + ": " +
						(error ? au::takeText(CFErrorCopyDescription(error.get())) : std::string("unknown error")));
				}
				const std::string name = au::textOf(CFDictionaryGetValue(component, CFSTR("name")));
				const auto* const function =
					static_cast<CFStringRef>(CFDictionaryGetValue(component, CFSTR("factoryFunction")));
				void* const factory =
					au::textOf(function).empty() ? nullptr : CFBundleGetFunctionPointerForName(bundle, function);
				if (factory == nullptr)
				{
					logging::warning("The Audio Unit {} in {} has no factory function", name, path);
					return;
				}
				int32_t version = 0;
				if (const auto* const number =
						static_cast<CFNumberRef>(CFDictionaryGetValue(component, CFSTR("version")));
					number != nullptr && CFGetTypeID(number) == CFNumberGetTypeID())
					CFNumberGetValue(number, kCFNumberSInt32Type, &version);

				const AudioComponentDescription description{*type, *subtype, *manufacturer, 0, 0};
				const AudioComponent registered =
					registerUnit(description, name, static_cast<UInt32>(version), factory);
				if (registered == nullptr)
				{
					logging::warning("The Audio Unit {} in {} can't be registered", name, path);
					return;
				}
				plugin::Descriptor descriptor;
				descriptor.format = "au";
				descriptor.formatId = textOfCode(*type) + "/" + textOfCode(*subtype) + "/" + textOfCode(*manufacturer);
				descriptor.id = "au:" + descriptor.formatId;
				// "Vendor: Name" by convention.
				const size_t colon = name.find(": ");
				descriptor.name = colon == std::string::npos ? name : name.substr(colon + 2);
				descriptor.vendor = colon == std::string::npos ? textOfCode(*manufacturer) : name.substr(0, colon);
				descriptor.version = versionText(static_cast<uint32_t>(version));
				descriptor.features = {feature};
				m_components.push_back(registered);
				m_descriptors.push_back(std::move(descriptor));
			}

			std::vector<AudioComponent> m_components; // of m_descriptors
			std::vector<plugin::Descriptor> m_descriptors;
		};

		class AuFormat final : public Format
		{
		public:
			std::string_view name() const override { return "au"; }

			bool handles(std::string_view path) const override
			{
				constexpr std::string_view extension = ".component";
				return path.size() > extension.size() &&
					std::equal(extension.begin(), extension.end(), path.end() - extension.size(), [](char a, char b)
						{ return a == static_cast<char>(std::tolower(static_cast<unsigned char>(b))); });
			}

			std::unique_ptr<plugin::Factory> load(const std::string& path) override
			{
				return std::make_unique<AuFactory>(path);
			}
		};
	}

	std::unique_ptr<Format> makeAuFormat()
	{
		return std::make_unique<AuFormat>();
	}
}
