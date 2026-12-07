# String tables and localization

The localization foundation (#52, M04) lives in `src/ui/stringtable.h`. It is UI code: the headless engine keeps its
command names, schemas and data independent of the language in which the UI presents them. This first slice adds
English lookup, named arguments, plural selection and pseudo-localized lookup. Migrating existing UI text and exposing
the app's pseudo-localization mode follow in later slices of #52.

- **Catalog.** `resources/strings/en.json` is the English string table, initially containing common dialog actions and
  a counted track selection message. It is a nonempty JSON object, keyed by stable message ids such as `common.save`.
  A value is either a string or an object with exactly two string members, `one` and `other`. No other languages or
  plural rules are included. `ui::StringTable` reads and validates the whole catalog at construction. Missing files,
  malformed JSON, duplicate keys, empty ids and invalid entries are errors that name the catalog; entry validation
  also names the message id.
- **Lookup.** `strings.text("common.save")` returns plain UTF-8 text. Callers must encode it when inserting it into
  RML, as they must with any user text; the table contains text, never markup. A missing id or using `text` for a plural
  entry, or `plural` for a plain entry, throws `std::invalid_argument` rather than silently showing an id or fallback
  text. The table does file I/O at construction and allocates during lookup, so it belongs on the UI thread, never an
  audio thread.
- **Arguments.** Templates use named arguments, for example `Open {name}?`, supplied with
  `strings.text(id, {{"name", projectName}})`. Names start with an ASCII letter or underscore, followed by ASCII
  letters, digits or underscores. Arguments may repeat or change order. Missing and unused arguments are errors.
  Substitution takes one pass: braces, non-ASCII characters and markup characters in an argument remain literal text.
  Braces in templates delimit arguments; a literal brace can be supplied as an argument value. Unmatched braces,
  nesting and empty argument names are invalid. Both plural forms must use the same set of argument names.
- **Plurals.** `strings.plural("selection.tracks", count)` chooses `one` only for a count of one, otherwise `other`,
  including zero. Counts are unsigned 64-bit integers. `{count}` is supplied automatically if the template uses it;
  passing an argument named `count` to `plural` is an error. Further named arguments work as in `text`. Each form is
  a whole message, so callers do not build a plural by concatenating a number, a noun and a suffix.
- **Pseudo-localization.** `strings.setPseudoLocalized(true)` makes subsequent lookups use the existing
  `ui::pseudoLocalize` transform ([fonts.md](fonts.md)): accented letters, brackets and extra length. The transform
  runs on the chosen template before argument substitution, preserving project names, paths and other user data.
  Disabling it restores English lookup without rereading the file. Existing views are not refreshed by this object;
  view refresh and the app's mode selection belong to the UI integration slices. Hard-coded UI text remains
  untransformed, so it can be found as those surfaces migrate.
- **Tests.** `tests/stringtable_tests.cpp` covers English lookup, empty text, repeated and reordered arguments,
  Unicode and markup characters in arguments, single-pass substitution, zero/one/many and the maximum count,
  pseudo-localized plain and plural messages, toggling back to English, missing ids, incorrect lookup kinds, missing
  and unused arguments, reserved counts, catalog validation and the shipped English catalog. The existing
  pseudo-localization and font coverage tests remain in `tests/fonts_tests.cpp`.
