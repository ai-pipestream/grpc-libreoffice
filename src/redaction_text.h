// Text as redaction reads it: in code points, the unit of the annotation text
// space, with the stretches of it that a hidden text covers.
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <rtl/ustring.hxx>

namespace grlibre {

// Every redacted code point becomes one U+2588 FULL BLOCK.
constexpr sal_Unicode kRedactionGlyph = 0x2588;

using CodePoints = std::u32string;
using Intervals = std::vector<std::pair<size_t, size_t>>;

CodePoints code_points(const rtl::OUString& text);
rtl::OUString from_code_points(const CodePoints& text);

// The white space that a hidden text is looked for without, at its ends.
bool redaction_space(char32_t c);

// The same intervals sorted, those that touch or overlap as one.
Intervals merged(Intervals found);

// The intervals of text any piece covers, overlapping occurrences
// included, sorted and merged.
Intervals covered_intervals(const CodePoints& text, const std::vector<CodePoints>& pieces);

// The intervals the pieces cover in a text as it is shown or as it is stored.
Intervals covered_by_either(const CodePoints& shown, const CodePoints& stored,
                            const std::vector<CodePoints>& pieces);

CodePoints masked(CodePoints text, const Intervals& intervals);

// A list format names the numbers it prints ("%1%.%2%"), of the levels down to
// its own. These names are no text: one character stands for each in the first,
// and the second puts them back.
rtl::OUString without_number_names(const rtl::OUString& format, sal_Int32 levels, std::vector<rtl::OUString>* names);
rtl::OUString with_number_names(const rtl::OUString& text, const std::vector<rtl::OUString>& names);

// Where the numbers are in a label of that list format; nothing when the label
// is not of the format, or when it can be read in more than one way.
Intervals numbers_of_label(const CodePoints& label, const rtl::OUString& format, sal_Int32 levels);

// The intervals of a label to hide: those the pieces cover as it is shown or as
// it is stored, except where a piece is part of one of the numbers.
Intervals covered_in_label(const CodePoints& shown, const CodePoints& stored, const Intervals& numbers,
                           const std::vector<CodePoints>& pieces);

}  // namespace grlibre
