#include "text_portions.h"

#include <com/sun/star/beans/PropertyValue.hpp>
#include <com/sun/star/container/XEnumeration.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/container/XNamed.hpp>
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
#include "redaction_text.h"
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

std::optional<bool> checkbox_state(const rtl::OUString& type, const Reference<css::beans::XPropertySet>& props) {
  if (type != "ContentControl") return std::nullopt;
  Reference<css::beans::XPropertySet> control;
  props->getPropertyValue(type) >>= control;
  bool checkbox = false;
  bool checked = false;
  if (!control.is() || !(control->getPropertyValue("Checkbox") >>= checkbox) || !checkbox) return std::nullopt;
  control->getPropertyValue("Checked") >>= checked;
  return checked;
}

std::optional<bool> checkbox_state(const Reference<css::container::XEnumerationAccess>& paragraph) {
  const Reference<css::beans::XPropertySet> props(paragraph, UNO_QUERY);
  if (!props.is() || !props->getPropertySetInfo()->hasPropertyByName("ParaInteropGrabBag")) return std::nullopt;
  const auto entry = [](const css::uno::Any& list, const char* name) {
    css::uno::Sequence<css::beans::PropertyValue> values;
    list >>= values;
    for (const css::beans::PropertyValue& value : values) {
      if (value.Name.equalsAscii(name)) return value.Value;
    }
    return css::uno::Any();
  };
  const css::uno::Any control = entry(props->getPropertyValue("ParaInteropGrabBag"), "SdtPr");
  const css::uno::Any checkbox = entry(control, "ooxml:CT_SdtPr_checkbox");
  if (!checkbox.hasValue()) return std::nullopt;
  rtl::OUString checked;
  entry(checkbox, "ooxml:CT_SdtCheckbox_checked") >>= checked;
  return checked == "1" || checked == "true" || checked == "on";
}

std::string mark_text(const rtl::OUString& type, const Reference<css::text::XTextRange>& range,
                      const Reference<css::beans::XPropertySet>& props) {
  const std::string own = utf8(range->getString());
  if (!own.empty() || (type != "Footnote" && type != "LineBreak")) return own;
  if (type == "LineBreak") return "\n";
  Reference<css::text::XFootnote> note;
  props->getPropertyValue("Footnote") >>= note;
  return note.is() ? utf8(note->getAnchor()->getString()) : own;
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
      const std::string own = mark_text(type, range, props);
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
  if (!field.is()) return {};
  const std::string code = text_field_code(field);
  if (code == "Chapter") return {.number = true};
  if (code != "GetReference") return {};
  const Reference<css::beans::XPropertySet> props(field, css::uno::UNO_QUERY_THROW);
  sal_Int16 shown = part::TEXT;
  sal_Int16 source = css::text::ReferenceFieldSource::REFERENCE_MARK;
  props->getPropertyValue("ReferenceFieldPart") >>= shown;
  props->getPropertyValue("ReferenceFieldSource") >>= source;
  if (shown == part::PAGE || shown == part::PAGE_DESC || shown == part::UP_DOWN) return {};
  if (shown == part::NUMBER || shown == part::NUMBER_NO_CONTEXT || shown == part::NUMBER_FULL_CONTEXT) {
    return {.number = true};
  }
  const bool bookmark = source == css::text::ReferenceFieldSource::BOOKMARK;
  return {.text = true, .bookmark = bookmark ? text_field_target(field) : std::string()};
}

namespace {

// Overlapping bookmarks repeat each other's text. Past this many bytes of it
// the rest is not collected.
constexpr size_t kMaxBookmarkedBytes = 50'000'000;

// Where a bookmark starts in the text read so far.
struct BookmarkStart {
  size_t shown = 0;
  size_t stored = 0;
  size_t fields = 0;
};

// One pass over a text that holds bookmarks: what it says up to here, how many
// fields it has had that a redaction can change, and the bookmarks that are open.
struct BookmarkPass {
  const std::set<rtl::OUString>& names;
  const std::set<char32_t>& characters;
  std::map<std::string, BookmarkedText>& texts;
  size_t& bytes;
  std::string shown;
  std::string stored;
  size_t fields = 0;
  std::map<rtl::OUString, BookmarkStart> open;
};

void pass_bookmark(const Reference<css::beans::XPropertySet>& portion, BookmarkPass& pass) {
  Reference<css::container::XNamed> bookmark;
  portion->getPropertyValue("Bookmark") >>= bookmark;
  if (!bookmark.is()) return;
  const rtl::OUString name = bookmark->getName();
  if (!pass.names.contains(name)) return;
  bool starts = false;
  bool collapsed = false;
  portion->getPropertyValue("IsStart") >>= starts;
  portion->getPropertyValue("IsCollapsed") >>= collapsed;
  if (starts) pass.open[name] = {pass.shown.size(), pass.stored.size(), pass.fields};
  if (starts && !collapsed) return;
  const auto start = pass.open.find(name);
  if (start == pass.open.end()) return;
  const BookmarkStart from = start->second;
  pass.open.erase(start);
  const size_t length = pass.shown.size() - from.shown + pass.stored.size() - from.stored;
  if (from.fields != pass.fields || length > kMaxBookmarkedBytes - pass.bytes) return;
  pass.bytes += length;
  pass.texts.insert_or_assign(utf8(name), BookmarkedText{pass.shown.substr(from.shown), pass.stored.substr(from.stored)});
}

void pass_portions(const Reference<css::container::XEnumerationAccess>& paragraph, int depth,
                   BookmarkPass& pass) {
  const Reference<css::container::XEnumeration> portions = paragraph->createEnumeration();
  while (portions->hasMoreElements()) {
    const css::uno::Any element = portions->nextElement();
    const Reference<css::text::XTextRange> range(element, UNO_QUERY);
    const Reference<css::beans::XPropertySet> props(element, UNO_QUERY);
    if (!range.is() || !props.is()) continue;
    rtl::OUString type;
    props->getPropertyValue("TextPortionType") >>= type;
    std::string own;
    if (type == "Bookmark") {
      pass_bookmark(props, pass);
    } else if (type == "Text") {
      own = utf8(range->getString());
    } else if (type == "TextField") {
      const Reference<css::text::XTextField> field = portion_field(props);
      own = field_result(range, field, field.is() ? text_field_code(field) : std::string());
      // What a field shows can be rewritten later, and then in what repeats it.
      const bool can_change = std::ranges::any_of(
          code_points(oustring(own)), [&pass](char32_t c) { return pass.characters.contains(c); });
      if (can_change || repeated_text(field).text) pass.fields++;
    } else if (nests_portions(type)) {
      const auto inner = nested_portions(type, props);
      // What stands deeper is not read, and may be a cross-reference.
      if (depth >= kMaxPortionNesting) pass.fields++;
      if (inner.is() && depth < kMaxPortionNesting) pass_portions(inner, depth + 1, pass);
    }
    pass.stored += own;
    pass.shown += in_its_font(own, props);
  }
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
    const Reference<css::uno::XInterface>& document, const std::vector<std::u32string>& pieces,
    const std::vector<std::u32string>& stored_pieces) {
  std::map<std::string, BookmarkedText> texts;
  auto plain = [](const std::u32string& piece) {
    return std::ranges::all_of(piece, [](char32_t c) { return c < 0x80; });
  };
  if (std::ranges::all_of(pieces, plain) && std::ranges::all_of(stored_pieces, plain)) return texts;
  const std::set<rtl::OUString> names = repeated_bookmarks(document);
  const Reference<css::text::XBookmarksSupplier> supplier(document, UNO_QUERY);
  if (names.empty() || !supplier.is()) return texts;
  const Reference<css::container::XNameAccess> bookmarks = supplier->getBookmarks();
  // Each text that holds one of them is read once: the body, a cell, a frame.
  std::map<css::uno::XInterface*, Reference<css::uno::XInterface>> holders;
  for (const rtl::OUString& name : names) {
    if (!bookmarks->hasByName(name)) continue;
    const Reference<css::text::XTextContent> bookmark(bookmarks->getByName(name), css::uno::UNO_QUERY_THROW);
    const Reference<css::uno::XInterface> holder(bookmark->getAnchor()->getText(), UNO_QUERY);
    if (holder.is()) holders.emplace(holder.get(), holder);
  }
  // The characters of the text to hide.
  std::set<char32_t> characters;
  for (const auto* list : {&pieces, &stored_pieces}) {
    for (const std::u32string& piece : *list) characters.insert(piece.begin(), piece.end());
  }
  size_t bytes = 0;
  for (const auto& entry : holders) {
    const Reference<css::container::XEnumerationAccess> text(entry.second, UNO_QUERY);
    if (!text.is()) continue;
    BookmarkPass pass{.names = names, .characters = characters, .texts = texts, .bytes = bytes, .shown = {}, .stored = {}, .fields = 0, .open = {}};
    const Reference<css::container::XEnumeration> paragraphs = text->createEnumeration();
    while (paragraphs->hasMoreElements()) {
      const Reference<css::container::XEnumerationAccess> paragraph(paragraphs->nextElement(), UNO_QUERY);
      if (paragraph.is()) pass_portions(paragraph, 0, pass);
    }
  }
  return texts;
}

}  // namespace grlibre
