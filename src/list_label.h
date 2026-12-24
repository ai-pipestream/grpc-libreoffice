// The label a list paragraph shows before its text: the number of a numbered
// list as it is laid out, or the bullet.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <com/sun/star/beans/PropertyValue.hpp>
#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XNameAccess.hpp>
#include <com/sun/star/uno/Reference.hxx>
#include <com/sun/star/uno/Sequence.hxx>
#include <com/sun/star/uno/XInterface.hpp>
#include <rtl/ustring.hxx>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "redaction_text.h"

namespace grlibre {

class ListLabels {
 public:
  // The document's character styles decide the font of some labels. A hidden
  // text is hidden in a label too, but not where it is only a number the list
  // counts to.
  ListLabels(css::uno::Reference<css::uno::XInterface> document, const std::vector<std::string>& hidden);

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
    // The numbers of the label and the texts around them.
    rtl::OUString format;
  };
  const Level& level_of(const css::uno::Reference<css::beans::XPropertySet>& paragraph, const rtl::OUString& style,
                        sal_Int16 level);
  // The number of the list a paragraph is in. A numbered style goes on with the
  // count that its list is at, whichever style began it, unless the paragraph
  // starts to count again. A style with bullets has no count to go on with. A
  // deeper level is in the list around it.
  int32_t number_of(const rtl::OUString& list, const rtl::OUString& style, sal_Int16 level, bool numbered,
                    bool restarts);
  bool in_symbol_font(const css::uno::Reference<css::beans::XPropertySet>& paragraph, const Level& level);

  css::uno::Reference<css::uno::XInterface> document_;
  std::vector<CodePoints> hidden_;
  css::uno::Reference<css::container::XNameAccess> styles_;
  // By list style and level: the rules are a copy of the whole style each time
  // they are asked for.
  std::map<std::pair<rtl::OUString, sal_Int16>, Level> levels_;
  // The number of a list, by the office core's names of the list and of the
  // style of its outermost level. Lists of a Word document that share a
  // definition share the first name, and so does one list with more than one
  // style. The names differ each time the document is loaded.
  std::map<std::pair<rtl::OUString, rtl::OUString>, int32_t> lists_;
  // Where a list is: the number of its latest item, and the one it counts for.
  struct Current {
    int32_t number = 0;
    int32_t counted = 0;
    // It had an item of the outermost level.
    bool begun = false;
  };
  std::map<rtl::OUString, Current> current_;
  int32_t count_ = 0;
};

}  // namespace grlibre
