#include "writer_characters.h"

#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XIndexAccess.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/style/XStyle.hpp>
#include <com/sun/star/style/XStyleFamiliesSupplier.hpp>
#include <com/sun/star/text/XEndnotesSupplier.hpp>
#include <com/sun/star/text/XFootnotesSupplier.hpp>
#include <com/sun/star/text/XText.hpp>
#include <com/sun/star/text/XTextFrame.hpp>
#include <com/sun/star/text/XTextFramesSupplier.hpp>
#include <com/sun/star/text/XTextTable.hpp>

namespace grlibre {

namespace {

namespace uno = css::uno;
using uno::Reference;
using uno::UNO_QUERY;

bool is_whitespace(uint32_t c) {
  return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0
      || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028
      || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

class Counter {
 public:
  explicit Counter(const ParagraphText& paragraph_text)
      : paragraph_text_(paragraph_text) {}

  void add_text(const Reference<css::text::XText>& text) {
    const Reference<css::container::XEnumerationAccess> access(text, UNO_QUERY);
    if (!access.is()) return;
    const Reference<css::container::XEnumeration> elements = access->createEnumeration();
    while (elements->hasMoreElements()) {
      const uno::Any element = elements->nextElement();
      const Reference<css::text::XTextTable> table(element, UNO_QUERY);
      if (table.is()) {
        add_table(table);
        continue;
      }
      const Reference<css::container::XEnumerationAccess> paragraph(element, UNO_QUERY);
      if (paragraph.is()) add_characters(paragraph_text_(paragraph), &counts_);
    }
  }

  // Footnotes, endnotes, and text frames: a collection of texts.
  void add_notes(const Reference<css::container::XIndexAccess>& notes) {
    if (!notes.is()) return;
    for (sal_Int32 i = 0; i < notes->getCount(); i++) {
      add_text(Reference<css::text::XText>(notes->getByIndex(i), UNO_QUERY));
    }
  }

  void add_frames(const Reference<css::container::XIndexAccess>& frames) {
    if (!frames.is()) return;
    for (sal_Int32 i = 0; i < frames->getCount(); i++) {
      const Reference<css::text::XTextFrame> frame(frames->getByIndex(i), UNO_QUERY);
      if (frame.is()) add_text(frame->getText());
    }
  }

  void add_headers_and_footers(const Reference<css::container::XIndexAccess>& styles) {
    if (!styles.is()) return;
    for (sal_Int32 i = 0; i < styles->getCount(); i++) {
      const Reference<css::style::XStyle> style(styles->getByIndex(i), UNO_QUERY);
      const Reference<css::beans::XPropertySet> props(style, UNO_QUERY);
      if (!style.is() || !props.is() || !style->isInUse()) continue;
      add_block(props, "HeaderIsOn", "HeaderText");
      add_block(props, "FooterIsOn", "FooterText");
    }
  }

  const CharacterCounts& counts() const { return counts_; }

 private:
  void add_table(const Reference<css::text::XTextTable>& table) {
    for (const rtl::OUString& name : table->getCellNames()) {
      add_text(Reference<css::text::XText>(table->getCellByName(name), UNO_QUERY));
    }
  }

  void add_block(const Reference<css::beans::XPropertySet>& props,
                 const rtl::OUString& enabled_name, const rtl::OUString& text_name) {
    bool enabled = false;
    props->getPropertyValue(enabled_name) >>= enabled;
    if (!enabled) return;
    Reference<css::text::XText> text;
    props->getPropertyValue(text_name) >>= text;
    add_text(text);
  }

  const ParagraphText& paragraph_text_;
  CharacterCounts counts_;
};

Reference<css::container::XIndexAccess> page_styles(
    const Reference<css::text::XTextDocument>& document) {
  const Reference<css::style::XStyleFamiliesSupplier> supplier(document, UNO_QUERY);
  if (!supplier.is()) return {};
  const Reference<css::container::XNameAccess> families = supplier->getStyleFamilies();
  if (!families.is() || !families->hasByName("PageStyles")) return {};
  return Reference<css::container::XIndexAccess>(families->getByName("PageStyles"),
                                                 UNO_QUERY);
}

}  // namespace

void add_characters(std::string_view utf8, CharacterCounts* counts) {
  for (size_t i = 0; i < utf8.size();) {
    const auto lead = static_cast<unsigned char>(utf8[i]);
    const size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    uint32_t code = length == 1 ? lead : lead & (0x7Fu >> length);
    for (size_t k = 1; k < length && i + k < utf8.size(); k++) {
      code = (code << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3Fu);
    }
    counts->all++;
    if (!is_whitespace(code)) counts->non_whitespace++;
    i += length;
  }
}

CharacterCounts count_writer_characters(
    const Reference<css::text::XTextDocument>& document,
    const ParagraphText& paragraph_text) {
  Counter counter(paragraph_text);
  counter.add_text(document->getText());
  const Reference<css::text::XFootnotesSupplier> footnotes(document, UNO_QUERY);
  if (footnotes.is()) counter.add_notes(footnotes->getFootnotes());
  const Reference<css::text::XEndnotesSupplier> endnotes(document, UNO_QUERY);
  if (endnotes.is()) counter.add_notes(endnotes->getEndnotes());
  const Reference<css::text::XTextFramesSupplier> frames(document, UNO_QUERY);
  if (frames.is()) {
    counter.add_frames(Reference<css::container::XIndexAccess>(
        frames->getTextFrames(), UNO_QUERY));
  }
  counter.add_headers_and_footers(page_styles(document));
  return counter.counts();
}

}  // namespace grlibre
