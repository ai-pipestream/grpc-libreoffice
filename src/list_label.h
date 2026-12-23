// The label a list paragraph shows before its text: the number of a numbered
// list as it is laid out, or the bullet.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>

#include <com/sun/star/beans/PropertyValue.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/uno/Reference.hxx>
#include <com/sun/star/uno/Sequence.hxx>
#include <rtl/ustring.hxx>

#include "ai/pipestream/office/v1/office_service.pb.h"

namespace grlibre {

class ListLabels {
 public:
  // styles are the document's character styles, which decide a bullet's font.
  explicit ListLabels(css::uno::Reference<css::container::XNameAccess> styles) : styles_(std::move(styles)) {}

  // Fills the list fields of a paragraph from its properties. Throws what the
  // office core throws.
  void read(const css::uno::Reference<css::beans::XPropertySet>& paragraph,
            ai::pipestream::office::v1::Paragraph* out);

 private:
  struct Level {
    css::uno::Sequence<css::beans::PropertyValue> rules;
    bool numbered = false;
    // The bullet's own font is the Symbol font.
    bool symbol_font = false;
    // The bullet as it is stored, or as Wingdings shows it, and as the Symbol
    // font shows it.
    std::string bullet;
    std::string symbol_bullet;
  };
  const Level& level_of(const css::uno::Reference<css::beans::XPropertySet>& paragraph, sal_Int16 level);

  css::uno::Reference<css::container::XNameAccess> styles_;
  // By list style and level: the rules are a copy of the whole style each time
  // they are asked for.
  std::map<std::pair<rtl::OUString, sal_Int16>, Level> levels_;
  // The office core's names of the lists, which differ each time it loads the
  // document, to their numbers.
  std::map<rtl::OUString, int32_t> lists_;
};

}  // namespace grlibre
