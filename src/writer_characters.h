#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <com/sun/star/container/XEnumerationAccess.hpp>
#include <com/sun/star/text/XTextDocument.hpp>
#include <com/sun/star/uno/Reference.hxx>

namespace grlibre {

// A text's length in Unicode code points, with and without its white space
// (the Unicode White_Space characters).
struct CharacterCounts {
  int64_t all = 0;
  int64_t non_whitespace = 0;
};

// Adds the code points of valid UTF-8 text.
void add_characters(std::string_view utf8, CharacterCounts* counts);

// The text of one paragraph as extraction emits it.
using ParagraphText = std::function<std::string(
    const css::uno::Reference<css::container::XEnumerationAccess>&)>;

// Counts the characters of a text document from its extracted text: the body,
// its tables (nested ones included), footnotes and endnotes, text frames, and
// the header and footer of each page style in use, once per style. Field
// results count as extraction prints them. Paragraph breaks, list labels,
// comments, and the text of drawing shapes do not count.
//
// The office core's own CharacterCount is not used: repeated conversions of
// the same bytes can report different values for it while the extracted text
// is identical (#25).
//
// Throws css::uno::Exception when the document stops answering, so a partial
// count is never returned.
CharacterCounts count_writer_characters(
    const css::uno::Reference<css::text::XTextDocument>& document,
    const ParagraphText& paragraph_text);

}  // namespace grlibre
