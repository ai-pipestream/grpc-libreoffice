#include "text_portions.h"

#include <com/sun/star/container/XEnumeration.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/table/XCell.hpp>
#include <com/sun/star/text/FilenameDisplayFormat.hpp>
#include <com/sun/star/text/ReferenceFieldPart.hpp>
#include <com/sun/star/text/ReferenceFieldSource.hpp>
#include <com/sun/star/text/XBookmarksSupplier.hpp>
#include <com/sun/star/text/XFootnote.hpp>
#include <com/sun/star/text/XTextContent.hpp>
#include <com/sun/star/text/XTextCursor.hpp>
#include <com/sun/star/text/XTextFieldsSupplier.hpp>
#include <com/sun/star/text/XTextTable.hpp>

#include <algorithm>
#include <set>

#include "symbol_font.h"
#include "uno_extract.h"
#include "uno_text.h"

namespace grlibre {

using css::uno::Reference;
using css::uno::UNO_QUERY;

namespace {

std::string& source_name_storage() {
  static std::string name;
  return name;
}

}  // namespace

void set_source_name(const std::string& name) { source_name_storage() = name; }

std::string file_name_field_text(const Reference<css::beans::XPropertySet>& field) {
  sal_Int16 format = css::text::FilenameDisplayFormat::FULL;
  try {
    if (field.is()) field->getPropertyValue("FileFormat") >>= format;
  } catch (const css::uno::Exception&) {
    // Expected probe result: the default full form applies.
  }
  const std::string& name = source_name_storage();
  switch (format) {
    case css::text::FilenameDisplayFormat::PATH:
      return std::string();
    case css::text::FilenameDisplayFormat::NAME: {
      const size_t dot = name.rfind('.');
      return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
    }
    default:
      return name;
  }
}

std::string text_field_code(const Reference<css::text::XTextField>& field) {
  Reference<css::lang::XServiceInfo> info(field, UNO_QUERY);
  if (!info.is()) return std::string();
  static const std::string kPrefix = "com.sun.star.text.textfield.";
  std::string best;
  for (const rtl::OUString& name : info->getSupportedServiceNames()) {
    std::string service = utf8(name);
    if (!service.starts_with(kPrefix)) continue;
    std::string code = service.substr(kPrefix.size());
    if (code.size() > best.size()) best = code;
  }
  return best;
}

std::string text_field_target(const Reference<css::text::XTextField>& field) {
  Reference<css::beans::XPropertySet> props(field, UNO_QUERY);
  if (!props.is()) return std::string();
  try {
    rtl::OUString source;
    props->getPropertyValue("SourceName") >>= source;
    return utf8(source);
  } catch (const css::beans::UnknownPropertyException&) {
    // Expected probe result: only reference fields point at a name.
  } catch (const css::uno::Exception&) {
    // A field that refuses the read simply has no target to report.
  }
  return std::string();
}

std::string field_result(const Reference<css::text::XTextRange>& range,
                         const Reference<css::text::XTextField>& field,
                         const std::string& code) {
  if (code == "FileName") {
    return file_name_field_text(
        Reference<css::beans::XPropertySet>(field, UNO_QUERY));
  }
  std::string resolved = utf8(range->getString());
  if (resolved.empty() && field.is()) resolved = utf8(field->getPresentation(false));
  return resolved;
}

std::string in_its_font(const std::string& text,
                        const Reference<css::beans::XPropertySet>& props) {
  // Most text has no character the font would show as another one, and
  // needs no look at its font.
  std::string shown = symbol_text(text);
  if (shown == text || !props.is()) return text;
  rtl::OUString font;
  props->getPropertyValue("CharFontName") >>= font;
  return is_symbol_font(utf8(font)) ? shown : text;
}

Reference<css::text::XTextField> portion_field(
    const Reference<css::beans::XPropertySet>& props) {
  Reference<css::text::XTextField> field;
  try {
    props->getPropertyValue("TextField") >>= field;
  } catch (const css::beans::UnknownPropertyException&) {
    // Expected probe result: a field portion may not expose its field.
  }
  return field;
}

bool nests_portions(const rtl::OUString& type) {
  return type == "ContentControl" || type == "InContentMetadata";
}

Reference<css::container::XEnumerationAccess> nested_portions(
    const rtl::OUString& type, const Reference<css::beans::XPropertySet>& props) {
  Reference<css::uno::XInterface> nested;
  props->getPropertyValue(type) >>= nested;
  return Reference<css::container::XEnumerationAccess>(nested, UNO_QUERY);
}

namespace {

// The text of the portions, depth portions deep in their paragraph: as its
// fonts show it, or as the document stores it.
std::string text_of_portions(
    const Reference<css::container::XEnumerationAccess>& paragraph, bool shown, int depth) {
  std::string text;
  const Reference<css::container::XEnumeration> portions = paragraph->createEnumeration();
  while (portions->hasMoreElements()) {
    const css::uno::Any element = portions->nextElement();
    const Reference<css::text::XTextRange> range(element, UNO_QUERY);
    const Reference<css::beans::XPropertySet> props(element, UNO_QUERY);
    if (!range.is() || !props.is()) continue;
    rtl::OUString type;
    props->getPropertyValue("TextPortionType") >>= type;
    std::string own;
    if (type == "Text") {
      own = utf8(range->getString());
    } else if (type == "TextField") {
      const Reference<css::text::XTextField> field = portion_field(props);
      own = field_result(range, field, field.is() ? text_field_code(field) : std::string());
    } else if (nests_portions(type) && depth < kMaxPortionNesting) {
      const auto inner = nested_portions(type, props);
      if (inner.is()) text += text_of_portions(inner, shown, depth + 1);
    }
    text += shown ? in_its_font(own, props) : own;
  }
  return text;
}

}  // namespace

namespace {

// Replaces what the portions print in text, from position at on. The office
// core lists the portions in the order of the text, so each is looked for
// after the one before it.
void show_portions(const Reference<css::container::XEnumerationAccess>& paragraph, int depth,
                   std::string* text, size_t* at) {
  const Reference<css::container::XEnumeration> portions = paragraph->createEnumeration();
  while (portions->hasMoreElements()) {
    const css::uno::Any element = portions->nextElement();
    const Reference<css::text::XTextRange> range(element, UNO_QUERY);
    const Reference<css::beans::XPropertySet> props(element, UNO_QUERY);
    if (!range.is() || !props.is()) continue;
    rtl::OUString type;
    props->getPropertyValue("TextPortionType") >>= type;
    if (type == "Text" || type == "TextField") {
      const std::string own = utf8(range->getString());
      const size_t found = text->find(own, *at);
      if (own.empty() || found == std::string::npos) continue;
      const std::string shown = in_its_font(own, props);
      text->replace(found, own.size(), shown);
      *at = found + shown.size();
    } else if (nests_portions(type) && depth < kMaxPortionNesting) {
      const auto inner = nested_portions(type, props);
      if (inner.is()) show_portions(inner, depth + 1, text, at);
    } else {
      // The label of a footnote is part of the text around it too.
      std::string own = utf8(range->getString());
      if (own.empty() && type == "Footnote") {
        Reference<css::text::XFootnote> note;
        props->getPropertyValue("Footnote") >>= note;
        if (note.is()) own = utf8(note->getAnchor()->getString());
      }
      const size_t found = text->find(own, *at);
      if (found != std::string::npos && !own.empty()) *at = found + own.size();
    }
  }
}

// The same for every paragraph, and for the tables between them, whose text is
// part of the text around them.
void show_paragraphs(const Reference<css::container::XEnumerationAccess>& paragraphs, int depth,
                     std::string* text, size_t* at) {
  const Reference<css::container::XEnumeration> each = paragraphs->createEnumeration();
  while (each->hasMoreElements()) {
    const css::uno::Any element = each->nextElement();
    const Reference<css::text::XTextTable> table(element, UNO_QUERY);
    if (table.is() && depth < kMaxPortionNesting) {
      for (const rtl::OUString& name : table->getCellNames()) {
        const Reference<css::container::XEnumerationAccess> cell(table->getCellByName(name),
                                                                 UNO_QUERY);
        if (cell.is()) show_paragraphs(cell, depth + 1, text, at);
      }
      continue;
    }
    const Reference<css::container::XEnumerationAccess> paragraph(element, UNO_QUERY);
    if (paragraph.is()) show_portions(paragraph, 0, text, at);
  }
}

}  // namespace

std::string shown_text(const Reference<css::text::XTextRange>& text) {
  return shown_text(utf8(text->getString()),
                    Reference<css::container::XEnumerationAccess>(text, UNO_QUERY));
}

std::string shown_text(std::string stored,
                       const Reference<css::container::XEnumerationAccess>& paragraphs) {
  if (!paragraphs.is() || symbol_text(stored) == stored) return stored;
  size_t at = 0;
  show_paragraphs(paragraphs, 0, &stored, &at);
  return stored;
}

std::string shown_annotation(const Reference<css::text::XSimpleText>& annotation) {
  const std::string stored = utf8(annotation->getString());
  if (symbol_text(stored) == stored) return stored;
  const Reference<css::text::XTextCursor> cursor = annotation->createTextCursor();
  return shown_text(stored, Reference<css::container::XEnumerationAccess>(
                                cursor.is() ? cursor->getText() : nullptr, UNO_QUERY));
}

std::string shown_comment(const Reference<css::beans::XPropertySet>& props) {
  rtl::OUString content;
  props->getPropertyValue("Content") >>= content;
  Reference<css::container::XEnumerationAccess> paragraphs;
  props->getPropertyValue("TextRange") >>= paragraphs;
  return shown_text(utf8(content), paragraphs);
}

std::string plain_paragraph_text(
    const Reference<css::container::XEnumerationAccess>& paragraph) {
  return text_of_portions(paragraph, true, 0);
}

std::string stored_paragraph_text(
    const Reference<css::container::XEnumerationAccess>& paragraph) {
  return text_of_portions(paragraph, false, 0);
}

RepeatedText repeated_text(const Reference<css::text::XTextField>& field) {
  namespace part = css::text::ReferenceFieldPart;
  if (!field.is() || text_field_code(field) != "GetReference") return {};
  const Reference<css::beans::XPropertySet> props(field, css::uno::UNO_QUERY_THROW);
  sal_Int16 shown = part::TEXT;
  sal_Int16 source = css::text::ReferenceFieldSource::REFERENCE_MARK;
  props->getPropertyValue("ReferenceFieldPart") >>= shown;
  props->getPropertyValue("ReferenceFieldSource") >>= source;
  for (const sal_Int16 number : {part::PAGE, part::PAGE_DESC, part::UP_DOWN, part::NUMBER,
                                 part::NUMBER_NO_CONTEXT, part::NUMBER_FULL_CONTEXT}) {
    if (shown == number) return {};
  }
  const bool bookmark = source == css::text::ReferenceFieldSource::BOOKMARK;
  return {true, bookmark ? text_field_target(field) : std::string()};
}

namespace {

// More text than this is not read for the cross-references to it: bookmarks
// can overlap, and each is read whole.
constexpr int kMaxBookmarkedParagraphs = 20'000;

bool holds_reference(const Reference<css::container::XEnumerationAccess>& paragraph, int depth) {
  const Reference<css::container::XEnumeration> portions = paragraph->createEnumeration();
  while (portions->hasMoreElements()) {
    const Reference<css::beans::XPropertySet> props(portions->nextElement(), UNO_QUERY);
    if (!props.is()) continue;
    rtl::OUString type;
    props->getPropertyValue("TextPortionType") >>= type;
    if (type == "TextField" && repeated_text(portion_field(props)).text) return true;
    if (!nests_portions(type)) continue;
    if (depth >= kMaxPortionNesting) return true;
    const auto inner = nested_portions(type, props);
    if (inner.is() && holds_reference(inner, depth + 1)) return true;
  }
  return false;
}

// The names of the bookmarks whose text a cross-reference repeats.
std::set<rtl::OUString> repeated_bookmarks(const Reference<css::uno::XInterface>& document) {
  std::set<rtl::OUString> names;
  const Reference<css::text::XTextFieldsSupplier> supplier(document, UNO_QUERY);
  if (!supplier.is()) return names;
  const Reference<css::container::XEnumeration> fields = supplier->getTextFields()->createEnumeration();
  while (fields->hasMoreElements()) {
    const std::string name =
        repeated_text(Reference<css::text::XTextField>(fields->nextElement(), UNO_QUERY)).bookmark;
    if (!name.empty()) names.insert(oustring(name));
  }
  return names;
}

}  // namespace

std::map<std::string, BookmarkedText> bookmarked_texts(
    const Reference<css::uno::XInterface>& document, const std::vector<std::u32string>& pieces) {
  std::map<std::string, BookmarkedText> texts;
  const bool plain = std::ranges::all_of(pieces, [](const std::u32string& piece) {
    return std::ranges::all_of(piece, [](char32_t c) { return c < 0x80; });
  });
  if (plain) return texts;
  const std::set<rtl::OUString> names = repeated_bookmarks(document);
  const Reference<css::text::XBookmarksSupplier> supplier(document, UNO_QUERY);
  if (names.empty() || !supplier.is()) return texts;
  const Reference<css::container::XNameAccess> bookmarks = supplier->getBookmarks();
  int read = 0;
  for (const rtl::OUString& name : names) {
    if (!bookmarks->hasByName(name)) continue;
    const Reference<css::text::XTextContent> bookmark(bookmarks->getByName(name), css::uno::UNO_QUERY_THROW);
    const Reference<css::text::XTextRange> anchor = bookmark->getAnchor();
    // A cursor over the bookmark lists the portions in it, cut at its ends.
    const Reference<css::container::XEnumerationAccess> covered(
        anchor->getText()->createTextCursorByRange(anchor), UNO_QUERY);
    if (!covered.is()) continue;
    BookmarkedText text;
    bool known = true;
    const Reference<css::container::XEnumeration> paragraphs = covered->createEnumeration();
    while (known && paragraphs->hasMoreElements()) {
      if (++read > kMaxBookmarkedParagraphs) return texts;
      const Reference<css::container::XEnumerationAccess> paragraph(paragraphs->nextElement(), UNO_QUERY);
      if (!paragraph.is()) continue;
      known = !holds_reference(paragraph, 0);
      text.shown += plain_paragraph_text(paragraph);
      text.stored += stored_paragraph_text(paragraph);
    }
    if (known) texts.emplace(utf8(name), std::move(text));
  }
  return texts;
}

}  // namespace grlibre
