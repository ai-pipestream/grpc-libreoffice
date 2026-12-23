// Which texts outside a paragraph's own characters the document shows in the
// Symbol font: list labels, ruby text, form controls and the texts of a chart.
// Their strings hold the codes that the font shows as other characters.
#pragma once

#include <set>

#include <com/sun/star/beans/PropertyValue.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/chart2/XChartDocument.hpp>
#include <com/sun/star/container/XIndexReplace.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/frame/XModel.hpp>
#include <com/sun/star/uno/Reference.hxx>
#include <com/sun/star/uno/Sequence.hxx>

namespace grlibre {

// Whether the font that the property names is the Symbol font. False for an
// object without that property.
bool in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& props,
                    const char* property = "CharFontName");

// Whether a paragraph shows its list label in the Symbol font, as far as the
// paragraph and not the list decides it: the font of its end mark, then that of
// the mark's character style, then the paragraph's own.
bool label_in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& paragraph,
                          const css::uno::Reference<css::container::XNameAccess>& styles);

// Which of a chart's texts are drawn in the Symbol font anywhere: an axis, the
// legend, the data table and the data labels draw the same ones, each in a font
// of its own.
struct ChartSymbolTexts {
  bool series_names = false;
  bool categories = false;
  bool values = false;
  bool trend_lines = false;
};
ChartSymbolTexts chart_symbol_texts(const css::uno::Reference<css::chart2::XChartDocument>& chart);

// The character styles of a document by name; empty for one without styles.
css::uno::Reference<css::container::XNameAccess> character_styles(
    const css::uno::Reference<css::uno::XInterface>& document);

// Whether a character style shows its text in the Symbol font. One that the
// document does not have counts as if it did: its text could be read.
bool style_in_symbol_font(const css::uno::Reference<css::container::XNameAccess>& styles,
                          const rtl::OUString& name);

// Whether one level of a list's rules shows its label in the Symbol font. The
// font of the level's own character style goes before the paragraph's.
bool level_in_symbol_font(const css::uno::Sequence<css::beans::PropertyValue>& level, bool paragraph_in_symbol,
                          const css::uno::Reference<css::container::XNameAccess>& styles);

// Whether a note shows its mark in the Symbol font: in the text, whose portion
// props are, or at the note. Both places have a character style of their own.
bool note_mark_in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& portion,
                              const css::uno::Reference<css::uno::XInterface>& document,
                              const css::uno::Reference<css::container::XNameAccess>& styles);

// Adds the characters of the label of one of the list's levels that the Symbol
// font shows as others: those around the number, and every letter when the
// number, or that of a level further up which the label repeats, is letters.
void add_symbol_label_characters(const css::uno::Reference<css::container::XIndexReplace>& rules,
                                 sal_Int32 level, std::set<char32_t>* characters);

}  // namespace grlibre
