// What a text document shows in the Symbol font and its fields can repeat in
// another: list labels, headings, and other fields.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XIndexReplace.hpp>
#include <com/sun/star/uno/Reference.hxx>
#include <rtl/ustring.hxx>

#include "redaction_text.h"

namespace grlibre {

class SymbolRepeats {
 public:
  // Takes what the labels of a list say, by the list's name. This comes before
  // the first rewrite of the list, and that can come before the paragraph that
  // shows a label.
  void add_list(const css::uno::Reference<css::container::XIndexReplace>& rules, const rtl::OUString& list);
  // A paragraph shows the label of the list's level in the Symbol font.
  void add_label(const rtl::OUString& list, sal_Int32 level);
  // A piece of a paragraph as it is shown and stored. Chapter fields print the
  // text of a heading.
  void add_heading(const css::uno::Reference<css::beans::XPropertySet>& paragraph, const CodePoints& shown,
                   const CodePoints& stored);

  // Takes a field, which can print a paragraph's number, and tells whether it
  // can repeat one of them: a number that has a character of a label or heading,
  // or another field that prints the same as one in the Symbol font.
  bool add_field(const std::string& stored, bool number, bool in_symbol);

  // Whether a field that repeated nothing when it was taken does so by now. The
  // fields are to be taken again then.
  bool start_over();

 private:
  bool repeats(const std::string& stored, bool number) const;

  // The characters that the Symbol font shows as others, of the labels of each
  // list by level, and of those labels and headings that are in it.
  std::map<rtl::OUString, std::vector<std::set<char32_t>>> lists_;
  std::set<char32_t> characters_;
  std::set<std::string> fields_;
  // The numbers and other fields that repeated nothing.
  std::set<std::string> plain_numbers_;
  std::set<std::string> plain_fields_;
};

}  // namespace grlibre
