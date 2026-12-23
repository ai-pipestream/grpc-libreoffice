#include "shown_font.h"

#include <com/sun/star/beans/NamedValue.hpp>
#include <com/sun/star/chart2/XChartTypeContainer.hpp>
#include <com/sun/star/chart2/XCoordinateSystemContainer.hpp>
#include <com/sun/star/chart2/XDataSeriesContainer.hpp>
#include <com/sun/star/chart2/XDiagram.hpp>
#include <com/sun/star/style/XStyleFamiliesSupplier.hpp>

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

template <typename Object>
bool object_in_symbol_font(const Reference<Object>& object) {
  return in_symbol_font(Reference<css::beans::XPropertySet>(object, UNO_QUERY));
}

bool series_in_symbol_font(const Reference<css::chart2::XDataSeries>& series) {
  const Reference<css::beans::XPropertySet> props(series, UNO_QUERY);
  if (!props.is()) return false;
  if (in_symbol_font(props)) return true;
  Sequence<sal_Int32> points;
  props->getPropertyValue("AttributedDataPoints") >>= points;
  for (const sal_Int32 point : points) {
    if (in_symbol_font(series->getDataPointByIndex(point))) return true;
  }
  return false;
}

bool axes_in_symbol_font(const Reference<css::chart2::XCoordinateSystem>& system) {
  for (sal_Int32 dimension = 0; dimension < system->getDimension(); dimension++) {
    const sal_Int32 last = system->getMaximumAxisIndexByDimension(dimension);
    for (sal_Int32 index = 0; index <= last; index++) {
      if (object_in_symbol_font(system->getAxisByDimension(dimension, index))) return true;
    }
  }
  return false;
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

bool chart_uses_symbol_font(const Reference<css::chart2::XChartDocument>& chart) {
  const Reference<css::chart2::XDiagram> diagram = chart->getFirstDiagram();
  if (!diagram.is()) return false;
  if (object_in_symbol_font(diagram->getLegend()) || object_in_symbol_font(diagram->getDataTable())) {
    return true;
  }
  const Reference<css::chart2::XCoordinateSystemContainer> systems(diagram, UNO_QUERY);
  if (!systems.is()) return false;
  for (const Reference<css::chart2::XCoordinateSystem>& system : systems->getCoordinateSystems()) {
    if (!system.is()) continue;
    if (axes_in_symbol_font(system)) return true;
    const Reference<css::chart2::XChartTypeContainer> types(system, UNO_QUERY);
    if (!types.is()) continue;
    for (const Reference<css::chart2::XChartType>& type : types->getChartTypes()) {
      const Reference<css::chart2::XDataSeriesContainer> container(type, UNO_QUERY);
      if (!container.is()) continue;
      for (const Reference<css::chart2::XDataSeries>& series : container->getDataSeries()) {
        if (series_in_symbol_font(series)) return true;
      }
    }
  }
  return false;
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

}  // namespace grlibre
