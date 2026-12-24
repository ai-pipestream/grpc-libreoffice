// What the portions of a text paragraph say: its characters, what its fields
// print, and the text the office core nests in a portion of its own.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XEnumerationAccess.hpp>
#include <com/sun/star/text/XSimpleText.hpp>
#include <com/sun/star/text/XTextField.hpp>
#include <com/sun/star/text/XTextRange.hpp>
#include <com/sun/star/uno/Reference.hxx>

namespace grlibre {

// Content controls nest in each other inside a paragraph, and a walk recurses
// with them. Text past this depth is reported as lost and not read.
constexpr int kMaxPortionNesting = 64;

// The last segment of a text field's programmatic service name, for example
// "PageNumber" for com.sun.star.text.textfield.PageNumber. A field answers
// several service names; the most specific one wins, so a document-info
// field reports "docinfo.Title" rather than the shared base name. Empty when
// the field does not name itself.
std::string text_field_code(const css::uno::Reference<css::text::XTextField>& field);

// What a file-name field prints, for the upload rather than the copy the
// worker loaded: that copy sits at <work dir>/doc.<ext>, a temp path that
// means nothing to a reader and names the service's own filesystem. The
// field's display format still decides between the name with and without
// its extension; a path-only format prints nothing.
std::string file_name_field_text(const css::uno::Reference<css::beans::XPropertySet>& field);

// The name a cross-reference or reference-mark field points at (the
// bookmark, reference mark, or sequence it resolves against); empty for
// every other field.
std::string text_field_target(const css::uno::Reference<css::text::XTextField>& field);

// The text as its font shows it: text set in the Symbol font reads as the
// characters that font draws. props are those of the portion or cell that
// holds the text.
std::string in_its_font(const std::string& text,
                        const css::uno::Reference<css::beans::XPropertySet>& props);

// The whole text of a cell, a comment or a shape, each portion as its font
// shows it.
std::string shown_text(const css::uno::Reference<css::text::XTextRange>& text);

// The same for a text whose stored characters are known already, with the
// paragraphs that hold them.
std::string shown_text(
    std::string stored,
    const css::uno::Reference<css::container::XEnumerationAccess>& paragraphs);
template <typename Text>
std::string shown_text(const css::uno::Reference<Text>& text) {
  return shown_text(css::uno::Reference<css::text::XTextRange>(text.get()));
}

// The text of a sheet's comment. Its paragraphs are those of the text its
// cursor stands in; the comment itself does not list them.
std::string shown_annotation(const css::uno::Reference<css::text::XSimpleText>& annotation);

// The text of a comment in a text document, as its fonts show it; props are
// those of its field.
std::string shown_comment(const css::uno::Reference<css::beans::XPropertySet>& props);

// What one field portion prints: the rendered result, with a file-name field
// naming the upload. Empty for a field that renders nothing. Throws when the
// field refuses its presentation.
std::string field_result(const css::uno::Reference<css::text::XTextRange>& range,
                         const css::uno::Reference<css::text::XTextField>& field,
                         const std::string& code);

// The field behind a field portion; empty when the portion exposes none.
css::uno::Reference<css::text::XTextField> portion_field(
    const css::uno::Reference<css::beans::XPropertySet>& props);

// Whether a portion of this type only holds other portions: a content
// control, or an annotated stretch of text.
bool nests_portions(const rtl::OUString& type);

// Whether the checkbox that a portion is stands checked; nothing for any other
// portion.
std::optional<bool> checkbox_state(const rtl::OUString& type,
                                   const css::uno::Reference<css::beans::XPropertySet>& props);

// The same for a checkbox that Word puts around a whole paragraph or cell. The
// office core keeps that one only as what to write back.
std::optional<bool> checkbox_state(
    const css::uno::Reference<css::container::XEnumerationAccess>& paragraph);

// What a portion that is no text adds to the text around it: the label of a
// note, or a line break that ends beside a picture. Empty for most.
std::string mark_text(const rtl::OUString& type, const css::uno::Reference<css::text::XTextRange>& range,
                      const css::uno::Reference<css::beans::XPropertySet>& props);

// The portions inside such a portion; empty when it does not give them.
css::uno::Reference<css::container::XEnumerationAccess> nested_portions(
    const rtl::OUString& type, const css::uno::Reference<css::beans::XPropertySet>& props);

// A paragraph's text as extraction emits it, without the runs.
std::string plain_paragraph_text(
    const css::uno::Reference<css::container::XEnumerationAccess>& paragraph);

// The same text with the character codes the document stores, whatever its
// font shows for them. Both have the same number of code points.
std::string stored_paragraph_text(
    const css::uno::Reference<css::container::XEnumerationAccess>& paragraph);

// What a cross-reference repeats: a text of the document, in a font of its
// own, or a number or a page, which no text of the document is behind. The
// bookmark is empty when the text is not a bookmark's.
struct RepeatedText {
  bool text = false;
  // The number of a paragraph, which is its list label, or a chapter's.
  bool number = false;
  std::string bookmark{};
};
RepeatedText repeated_text(const css::uno::Reference<css::text::XTextField>& field);

// The text of the bookmarks that the document's cross-references repeat, by
// the bookmark's name, as its fonts show it and as it is stored. A bookmark
// with a cross-reference in it is left out, for what that one shows is not
// known here, and so are those past a length that only very many overlapping
// ones reach. Empty when none of the pieces to be looked for, shown or stored,
// has a character that the Symbol font shows: only those read otherwise in a
// cross-reference.
struct BookmarkedText {
  std::string shown;
  std::string stored;
};
std::map<std::string, BookmarkedText> bookmarked_texts(
    const css::uno::Reference<css::uno::XInterface>& document,
    const std::vector<std::u32string>& pieces,
    const std::vector<std::u32string>& stored_pieces);

}  // namespace grlibre
