// Which texts outside a paragraph's own characters the document shows in the
// Symbol font: list labels, ruby text, form controls and the texts of a chart.
// Their strings hold the codes that the font shows as other characters.
#pragma once

#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/chart2/XChartDocument.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/frame/XModel.hpp>
#include <com/sun/star/uno/Reference.hxx>

namespace grlibre {

// Whether the font that the property names is the Symbol font. False for an
// object without that property.
bool in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& props,
                    const char* property = "CharFontName");

// Whether a paragraph shows its list label in the Symbol font, as far as the
// paragraph and not the list decides it: its own font, or its end mark's.
bool label_in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& paragraph);

// Whether any axis, series, data point or the legend of a chart is set in the
// Symbol font.
bool chart_uses_symbol_font(const css::uno::Reference<css::chart2::XChartDocument>& chart);

// The character styles of a document by name; empty for one without styles.
css::uno::Reference<css::container::XNameAccess> character_styles(
    const css::uno::Reference<css::uno::XInterface>& document);

}  // namespace grlibre
