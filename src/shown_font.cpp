#include "shown_font.h"

#include <algorithm>
#include <optional>

#include <com/sun/star/beans/NamedValue.hpp>
#include <com/sun/star/beans/XPropertyState.hpp>
#include <com/sun/star/chart2/DataPointLabel.hpp>
#include <com/sun/star/chart2/XChartTypeContainer.hpp>
#include <com/sun/star/chart2/XCoordinateSystemContainer.hpp>
#include <com/sun/star/chart2/XDataPointCustomLabelField.hpp>
#include <com/sun/star/chart2/XDataSeriesContainer.hpp>
#include <com/sun/star/chart2/XDiagram.hpp>
#include <com/sun/star/chart2/data/XDataSource.hpp>
#include <com/sun/star/container/XEnumerationAccess.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/style/NumberingType.hpp>
#include <com/sun/star/style/XStyle.hpp>
#include <com/sun/star/style/XStyleFamiliesSupplier.hpp>
#include <com/sun/star/text/XEndnotesSupplier.hpp>
#include <com/sun/star/text/XFootnote.hpp>
#include <com/sun/star/text/XFootnotesSupplier.hpp>

#include "redaction_text.h"
#include "symbol_font.h"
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

// The most points that one of the data sequences of a series has.
sal_Int32 point_count(const Reference<css::chart2::XDataSeries>& series) {
  const Reference<css::chart2::data::XDataSource> source(series, UNO_QUERY);
  if (!source.is()) return SAL_MAX_INT32;
  sal_Int32 count = 0;
  for (const Reference<css::chart2::data::XLabeledDataSequence>& data : source->getDataSequences()) {
    if (data.is() && data->getValues().is()) count = std::max(count, data->getValues()->getData().getLength());
  }
  return count;
}

void add_series_labels(const Reference<css::chart2::XDataSeries>& series, ChartSymbolTexts* found) {
  const Reference<css::beans::XPropertySet> props(series, UNO_QUERY);
  if (!props.is()) return;
  Sequence<sal_Int32> points;
  props->getPropertyValue("AttributedDataPoints") >>= points;
  // A point with settings of its own has those of the series that it does not
  // change too. Where every point has some, no label is drawn by the series alone.
  if (points.getLength() < point_count(series)) add_data_labels(props, found);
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

}  // namespace

bool in_symbol_font(const Reference<css::beans::XPropertySet>& props, const char* property) {
  const rtl::OUString name = rtl::OUString::createFromAscii(property);
  return has(props, name) && names_symbol(props->getPropertyValue(name));
}

bool label_in_symbol_font(const Reference<css::beans::XPropertySet>& paragraph,
                          const Reference<css::container::XNameAccess>& styles) {
  Sequence<css::beans::NamedValue> mark;
  if (has(paragraph, "ListAutoFormat")) paragraph->getPropertyValue("ListAutoFormat") >>= mark;
  std::optional<rtl::OUString> by_style;
  for (const css::beans::NamedValue& value : mark) {
    if (value.Name == "CharFontName") return names_symbol(value.Value);
    rtl::OUString style;
    if (value.Name != "CharStyleName" || !(value.Value >>= style) || !styles.is()) continue;
    by_style = font_set_by_style(styles, style);
  }
  return by_style.has_value() ? is_symbol_font(utf8(*by_style)) : in_symbol_font(paragraph);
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
  found.trend_lines = legend_in_symbol;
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
          // A legend lists the categories where each has a color of its own, and
          // the names of the series otherwise.
          if (!legend_in_symbol) continue;
          const bool by_category = pie || flag(Reference<css::beans::XPropertySet>(series, UNO_QUERY), "VaryColorsByPoint");
          (by_category ? found.categories : found.series_names) = true;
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
  Reference<css::text::XFootnote> note;
  if (has(portion, "Footnote")) portion->getPropertyValue("Footnote") >>= note;
  const Reference<css::lang::XServiceInfo> kind(note, UNO_QUERY);
  if (!kind.is()) return true;
  Reference<css::beans::XPropertySet> settings;
  if (kind->supportsService("com.sun.star.text.Endnote")) {
    if (endnotes.is()) settings = endnotes->getEndnoteSettings();
  } else if (footnotes.is()) {
    settings = footnotes->getFootnoteSettings();
  }
  if (settings.is()) {
    for (const char* name : {"AnchorCharStyleName", "CharStyleName"}) {
      rtl::OUString style;
      settings->getPropertyValue(rtl::OUString::createFromAscii(name)) >>= style;
      if (style_in_symbol_font(styles, style)) return true;
    }
  }
  return in_symbol_font(first_paragraph(note));
}

void add_symbol_label_characters(const Reference<css::container::XIndexReplace>& rules, sal_Int32 level,
                                 std::set<char32_t>* characters) {
  auto add = [characters](const rtl::OUString& text) {
    const CodePoints stored = code_points(text);
    const CodePoints shown = code_points(oustring(symbol_text(utf8(text))));
    for (size_t i = 0; i < stored.size(); i++) {
      if (i >= shown.size() || stored[i] != shown[i]) characters->insert(stored[i]);
    }
  };
  // The levels whose numbers the label has, by the count of them or by name.
  sal_Int16 numbers = 1;
  rtl::OUString format;
  for (sal_Int32 from = level; from >= 0; from--) {
    Sequence<css::beans::PropertyValue> entries;
    rules->getByIndex(from) >>= entries;
    for (const css::beans::PropertyValue& entry : entries) {
      rtl::OUString text;
      sal_Int16 type = css::style::NumberingType::ARABIC;
      if (from == level && (entry.Name == "Prefix" || entry.Name == "Suffix" || entry.Name == "ListFormat")) {
        entry.Value >>= text;
        if (entry.Name == "ListFormat") format = text;
        add(text);
      } else if (from == level && entry.Name == "ParentNumbering") {
        entry.Value >>= numbers;
      } else if (entry.Name == "NumberingType" && (entry.Value >>= type)) {
        namespace kind = css::style::NumberingType;
        const bool letters = type != kind::ARABIC && type != kind::CHAR_SPECIAL && type != kind::NUMBER_NONE
                             && type != kind::BITMAP;
        const bool printed =
            from == level || from > level - numbers || format.indexOf("%" + rtl::OUString::number(from + 1) + "%") >= 0;
        if (letters && printed) add("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
      }
    }
  }
}

}  // namespace grlibre
