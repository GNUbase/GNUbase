// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::ui
{
	class RmlUi;
	class StringTable;

	// Localizes documents as they load, before onload: data-i18n replaces an element's contents with plain text,
	// data-i18n-title supplies its tooltip, and the body's data-i18n-document-title supplies the document's title.
	// The table must outlive RmlUi. Select pseudo mode before loading documents. See docs/features/localization.md.
	void registerLocalization(RmlUi& rmlui, const StringTable& strings);
}
