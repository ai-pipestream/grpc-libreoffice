#include "shown_font.h"

#include <optional>

#include <com/sun/star/beans/NamedValue.hpp>
#include <com/sun/star/beans/XPropertyState.hpp>
#include <com/sun/star/chart2/DataPointLabel.hpp>
#include <com/sun/star/chart2/XChartTypeContainer.hpp>
#include <com/sun/star/chart2/XCoordinateSystemContainer.hpp>
#include <com/sun/star/chart2/XDataPointCustomLabelField.hpp>
#include <com/sun/star/chart2/XDataSeriesContainer.hpp>
#include <com/sun/star/chart2/XDiagram.hpp>
#include <com/sun/star/container/XEnumerationAccess.hpp>
#include <com/sun/star/container/XIndexReplace.hpp>
#include <com/sun/star/style/XStyle.hpp>
#include <com/sun/star/style/XStyleFamiliesSupplier.hpp>
#include <com/sun/star/text/ReferenceFieldSource.hpp>
#include <com/sun/star/text/XBookmarksSupplier.hpp>
#include <com/sun/star/text/XEndnotesSupplier.hpp>
#include <com/sun/star/text/XFootnote.hpp>
#include <com/sun/star/text/XFootnotesSupplier.hpp>
#include <com/sun/star/text/XParagraphCursor.hpp>
#include <com/sun/star/text/XReferenceMarksSupplier.hpp>

#include "symbol_font.h"
#include "text_portions.h"
#include "uno_text.h"

namespace grlibre {

using css::uno::Reference;
using css::uno::Sequence;
using css::uno::UNO_QUERY;

namespace {

bool has(const Reference<css::beans::XPropertySet>& props, const rtl::OUString& name) {
  if (!props.is()) return false;
  const Reference<css::beans::XPropertySetInfo> info = props->getPropertySetInfo();
  return info.is() && info->hasPropertyByName(name);
}

bool names_symbol(const css::uno::Any& value) {
  rtl::OUString font;
  return (value >>= font) && is_symbol_font(utf8(font));
}

bool flag(const Reference<css::beans::XPropertySet>& props, const char* property) {
  const rtl::OUString name = rtl::OUString::createFromAscii(property);
  bool value = false;
  return has(props, name) && (props->getPropertyValue(name) >>= value) && value;
}

// What the data labels of a series or of one of its points draw in Symbol.
void add_data_labels(const Reference<css::beans::XPropertySet>& props, ChartSymbolTexts* found) {
  if (!props.is()) return;
  const bool in_symbol = in_symbol_font(props);
  css::chart2::DataPointLabel label;
  if (in_symbol && has(props, "Label") && (props->getPropertyValue("Label") >>= label)) {
    found->series_names |= label.ShowSeriesName;
    found->categories |= label.ShowCategoryName;
    found->values |= label.ShowNumber || label.ShowNumberInPercent;
  }
  // A field of a label can stand for any of them.
  Sequence<Reference<css::chart2::XDataPointCustomLabelField>> fields;
  if (has(props, "CustomLabelFields")) props->getPropertyValue("CustomLabelFields") >>= fields;
  for (const Reference<css::chart2::XDataPointCustomLabelField>& field : fields) {
    if (!in_symbol && !in_symbol_font(Reference<css::beans::XPropertySet>(field, UNO_QUERY))) continue;
    found->series_names = found->categories = found->values = true;
  }
}

void add_series_labels(const Reference<css::chart2::XDataSeries>& series, ChartSymbolTexts* found) {
  const Reference<css::beans::XPropertySet> props(series, UNO_QUERY);
  if (!props.is()) return;
  add_data_labels(props, found);
  Sequence<sal_Int32> points;
  props->getPropertyValue("AttributedDataPoints") >>= points;
  for (const sal_Int32 point : points) add_data_labels(series->getDataPointByIndex(point), found);
}

// The first axis has the categories, or the values of a chart with values on
// both; the second the values, the third, which has depth, the series.
void add_axis_labels(const Reference<css::chart2::XCoordinateSystem>& system, bool values_on_both,
                     ChartSymbolTexts* found) {
  for (sal_Int32 dimension = 0; dimension < system->getDimension(); dimension++) {
    const sal_Int32 last = system->getMaximumAxisIndexByDimension(dimension);
    for (sal_Int32 index = 0; index <= last; index++) {
      const Reference<css::beans::XPropertySet> axis(system->getAxisByDimension(dimension, index), UNO_QUERY);
      if (!flag(axis, "Show") || !flag(axis, "DisplayLabels") || !in_symbol_font(axis)) continue;
      if (dimension == 0) found->categories = true;
      if (dimension == 1 || values_on_both) found->values = true;
      if (dimension == 2) found->series_names = true;
    }
  }
}

// The font that a style or one of its parents sets; nothing when none does.
std::optional<rtl::OUString> font_set_by_style(const Reference<css::container::XNameAccess>& styles,
                                               rtl::OUString name) {
  constexpr int kMaxParents = 100;
  for (int depth = 0; depth < kMaxParents && !name.isEmpty() && styles->hasByName(name); depth++) {
    const css::uno::Any element = styles->getByName(name);
    const Reference<css::beans::XPropertyState> state(element, css::uno::UNO_QUERY_THROW);
    if (state->getPropertyState("CharFontName") == css::beans::PropertyState_DIRECT_VALUE) {
      rtl::OUString font;
      Reference<css::beans::XPropertySet>(element, css::uno::UNO_QUERY_THROW)->getPropertyValue("CharFontName") >>= font;
      return font;
    }
    name = Reference<css::style::XStyle>(element, css::uno::UNO_QUERY_THROW)->getParentStyle();
  }
  return std::nullopt;
}

// The first paragraph in the text, which can be a cursor's.
Reference<css::beans::XPropertySet> first_paragraph(const Reference<css::uno::XInterface>& text) {
  const Reference<css::container::XEnumerationAccess> access(text, UNO_QUERY);
  if (!access.is()) return {};
  const Reference<css::container::XEnumeration> paragraphs = access->createEnumeration();
  if (!paragraphs->hasMoreElements()) return {};
  return Reference<css::beans::XPropertySet>(paragraphs->nextElement(), UNO_QUERY);
}

// What a reference field points at, in the text; empty when it is not there.
Reference<css::text::XTextRange> reference_target(const Reference<css::text::XTextField>& field,
                                                  const Reference<css::uno::XInterface>& document) {
  sal_Int16 source = css::text::ReferenceFieldSource::REFERENCE_MARK;
  Reference<css::beans::XPropertySet>(field, css::uno::UNO_QUERY_THROW)->getPropertyValue("ReferenceFieldSource") >>=
      source;
  Reference<css::container::XNameAccess> targets;
  if (source == css::text::ReferenceFieldSource::BOOKMARK) {
    const Reference<css::text::XBookmarksSupplier> supplier(document, UNO_QUERY);
    if (supplier.is()) targets = supplier->getBookmarks();
  } else if (source == css::text::ReferenceFieldSource::REFERENCE_MARK) {
    const Reference<css::text::XReferenceMarksSupplier> supplier(document, UNO_QUERY);
    if (supplier.is()) targets = supplier->getReferenceMarks();
  }
  const rtl::OUString name = oustring(text_field_target(field));
  if (!targets.is() || !targets->hasByName(name)) return {};
  const Reference<css::text::XTextContent> target(targets->getByName(name), UNO_QUERY);
  return target.is() ? target->getAnchor() : Reference<css::text::XTextRange>();
}

}  // namespace

bool in_symbol_font(const Reference<css::beans::XPropertySet>& props, const char* property) {
  const rtl::OUString name = rtl::OUString::createFromAscii(property);
  return has(props, name) && names_symbol(props->getPropertyValue(name));
}

bool label_in_symbol_font(const Reference<css::beans::XPropertySet>& paragraph) {
  if (in_symbol_font(paragraph)) return true;
  if (!has(paragraph, "ListAutoFormat")) return false;
  Sequence<css::beans::NamedValue> mark;
  paragraph->getPropertyValue("ListAutoFormat") >>= mark;
  for (const css::beans::NamedValue& value : mark) {
    if (value.Name == "CharFontName" && names_symbol(value.Value)) return true;
  }
  return false;
}

ChartSymbolTexts chart_symbol_texts(const Reference<css::chart2::XChartDocument>& chart) {
  ChartSymbolTexts found;
  const Reference<css::chart2::XDiagram> diagram = chart->getFirstDiagram();
  if (!diagram.is()) return found;
  if (in_symbol_font(Reference<css::beans::XPropertySet>(diagram->getDataTable(), UNO_QUERY))) {
    return {.series_names = true, .categories = true, .values = true, .trend_lines = true};
  }
  const Reference<css::beans::XPropertySet> legend(diagram->getLegend(), UNO_QUERY);
  const bool legend_in_symbol = flag(legend, "Show") && in_symbol_font(legend);
  found.series_names = found.trend_lines = legend_in_symbol;
  const Reference<css::chart2::XCoordinateSystemContainer> systems(diagram, UNO_QUERY);
  if (!systems.is()) return found;
  for (const Reference<css::chart2::XCoordinateSystem>& system : systems->getCoordinateSystems()) {
    if (!system.is()) continue;
    bool values_on_both = false;
    const Reference<css::chart2::XChartTypeContainer> types(system, UNO_QUERY);
    if (types.is()) {
      for (const Reference<css::chart2::XChartType>& type : types->getChartTypes()) {
        if (!type.is()) continue;
        const rtl::OUString kind = type->getChartType();
        values_on_both |= kind == "com.sun.star.chart2.ScatterChartType" || kind == "com.sun.star.chart2.BubbleChartType";
        const bool pie = kind == "com.sun.star.chart2.PieChartType";
        const Reference<css::chart2::XDataSeriesContainer> container(type, UNO_QUERY);
        if (!container.is()) continue;
        for (const Reference<css::chart2::XDataSeries>& series : container->getDataSeries()) {
          add_series_labels(series, &found);
          // A legend lists the categories where each has a color of its own.
          const Reference<css::beans::XPropertySet> props(series, UNO_QUERY);
          if (legend_in_symbol && (pie || flag(props, "VaryColorsByPoint"))) found.categories = true;
        }
      }
    }
    add_axis_labels(system, values_on_both, &found);
  }
  return found;
}

Reference<css::container::XNameAccess> character_styles(
    const Reference<css::uno::XInterface>& document) {
  Reference<css::container::XNameAccess> styles;
  const Reference<css::style::XStyleFamiliesSupplier> supplier(document, UNO_QUERY);
  if (!supplier.is()) return styles;
  const Reference<css::container::XNameAccess> families = supplier->getStyleFamilies();
  if (families.is() && families->hasByName("CharacterStyles")) {
    families->getByName("CharacterStyles") >>= styles;
  }
  return styles;
}

bool style_in_symbol_font(const Reference<css::container::XNameAccess>& styles, const rtl::OUString& name) {
  if (name.isEmpty()) return false;
  if (!styles.is() || !styles->hasByName(name)) return true;
  return in_symbol_font(Reference<css::beans::XPropertySet>(styles->getByName(name), UNO_QUERY));
}

bool level_in_symbol_font(const Sequence<css::beans::PropertyValue>& level, bool paragraph_in_symbol,
                          const Reference<css::container::XNameAccess>& styles) {
  rtl::OUString style;
  for (const css::beans::PropertyValue& entry : level) {
    if (entry.Name == "CharStyleName") entry.Value >>= style;
  }
  if (style.isEmpty()) return paragraph_in_symbol;
  if (!styles.is() || !styles->hasByName(style)) return true;
  const std::optional<rtl::OUString> font = font_set_by_style(styles, style);
  return font.has_value() ? is_symbol_font(utf8(*font)) : paragraph_in_symbol;
}

bool note_mark_in_symbol_font(const Reference<css::beans::XPropertySet>& portion,
                              const Reference<css::uno::XInterface>& document,
                              const Reference<css::container::XNameAccess>& styles) {
  if (in_symbol_font(portion)) return true;
  const Reference<css::text::XFootnotesSupplier> footnotes(document, UNO_QUERY);
  const Reference<css::text::XEndnotesSupplier> endnotes(document, UNO_QUERY);
  for (const Reference<css::beans::XPropertySet>& settings :
       {footnotes.is() ? footnotes->getFootnoteSettings() : Reference<css::beans::XPropertySet>(),
        endnotes.is() ? endnotes->getEndnoteSettings() : Reference<css::beans::XPropertySet>()}) {
    if (!settings.is()) continue;
    for (const char* name : {"AnchorCharStyleName", "CharStyleName"}) {
      rtl::OUString style;
      settings->getPropertyValue(rtl::OUString::createFromAscii(name)) >>= style;
      if (style_in_symbol_font(styles, style)) return true;
    }
  }
  Reference<css::text::XFootnote> note;
  if (has(portion, "Footnote")) portion->getPropertyValue("Footnote") >>= note;
  return in_symbol_font(first_paragraph(note));
}

bool number_from_symbol_font(const Reference<css::text::XTextField>& field,
                             const Reference<css::uno::XInterface>& document,
                             const Reference<css::container::XNameAccess>& styles) {
  const Reference<css::text::XTextRange> target = reference_target(field, document);
  if (!target.is()) return true;
  const Reference<css::text::XParagraphCursor> at(target->getText()->createTextCursorByRange(target->getStart()),
                                                  UNO_QUERY);
  if (!at.is()) return true;
  // The paragraphs a paragraph is nested under stand before it, each on a level
  // further up. The number can have their labels in it.
  constexpr int kMaxParagraphs = 10'000;
  sal_Int16 below = -1;
  for (int read = 0; read < kMaxParagraphs; read++) {
    const Reference<css::beans::XPropertySet> paragraph = first_paragraph(at);
    if (!has(paragraph, "NumberingRules") || !has(paragraph, "NumberingLevel")) return true;
    Reference<css::container::XIndexReplace> rules;
    sal_Int16 level = 0;
    paragraph->getPropertyValue("NumberingRules") >>= rules;
    paragraph->getPropertyValue("NumberingLevel") >>= level;
    if (rules.is() && level >= 0 && level < rules->getCount() && (below < 0 || level < below)) {
      Sequence<css::beans::PropertyValue> entries;
      rules->getByIndex(level) >>= entries;
      if (level_in_symbol_font(entries, label_in_symbol_font(paragraph), styles)) return true;
      below = level;
    } else if (below < 0) {
      return false;
    }
    if (below == 0 || !at->gotoPreviousParagraph(false)) return false;
  }
  return true;
}

}  // namespace grlibre
