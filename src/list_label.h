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
#include <com/sun/star/uno/XInterface.hpp>
#include <rtl/ustring.hxx>

#include "ai/pipestream/office/v1/office_service.pb.h"

namespace grlibre {

class ListLabels {
 public:
  // The document's character styles decide the font of some labels.
  explicit ListLabels(css::uno::Reference<css::uno::XInterface> document) : document_(std::move(document)) {}

  // Fills the list fields of a paragraph from its properties; its outline level
  // is set already. Throws what the office core throws.
  void read(const css::uno::Reference<css::beans::XPropertySet>& paragraph,
            ai::pipestream::office::v1::Paragraph* out);

 private:
  struct Level {
    css::uno::Sequence<css::beans::PropertyValue> rules;
    bool numbered = false;
    // The level numbers nothing and has no bullet.
    bool none = false;
    // The bullet, and whether the level names its font. It is shown in that
    // font then, whatever the styles say.
    std::string bullet;
    bool own_font = false;
  };
  const Level& level_of(const css::uno::Reference<css::beans::XPropertySet>& paragraph, const rtl::OUString& style,
                        sal_Int16 level);
  // apart: the style starts a list of its own when it is new.
  int32_t number_of(const rtl::OUString& list, const rtl::OUString& style, bool apart);
  bool in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& paragraph, const Level& level);

  css::uno::Reference<css::uno::XInterface> document_;
  css::uno::Reference<css::container::XNameAccess> styles_;
  // By list style and level: the rules are a copy of the whole style each time
  // they are asked for.
  std::map<std::pair<rtl::OUString, sal_Int16>, Level> levels_;
  // The number of a list, by the office core's names of the list and its style.
  // Lists of a Word document that share a definition share the first name, and
  // so does one list with more than one style. The names differ each time the
  // document is loaded.
  std::map<std::pair<rtl::OUString, rtl::OUString>, int32_t> lists_;
  std::map<rtl::OUString, int32_t> latest_;
  int32_t count_ = 0;
};

}  // namespace grlibre
