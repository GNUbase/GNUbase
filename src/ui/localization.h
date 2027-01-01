// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/stringtable.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace Rml // NOLINT(readability-identifier-naming): RmlUi's namespace
{
	class Element;
}

namespace gnubase::ui
{
	class RmlUi;

	// Localizes documents as they load, before onload: data-i18n replaces an element's contents with plain text,
	// data-i18n-title supplies its tooltip, and the body's data-i18n-document-title supplies the document's title.
	// data-i18n-label supplies a section's label attribute, data-i18n-help the help attribute that the help panel
	// shows. The table must outlive RmlUi. Select pseudo mode before loading documents. See
	// docs/features/localization.md.
	void registerLocalization(RmlUi& rmlui, const StringTable& strings);

	// Localizes the elements below root as the plugin does a document's, for RML that C++ inserts after the document
	// loaded, such as the transport controls (resources/ui/transport.rml).
	void localize(Rml::Element& root, const StringTable& strings);

	// The message id as RML for a dialog's text: the message encoded, and each argument, user data such as a file or
	// template name, encoded in a span marked data-i18n-user, which the pseudo-localization audit leaves as it is.
	std::string localizedRml(const StringTable& strings, std::string_view id, const StringTable::Arguments& arguments);
	// The same for a plural message, choosing its form by count.
	std::string localizedRml(
		const StringTable& strings, std::string_view id, uint64_t count, const StringTable::Arguments& arguments);
}
