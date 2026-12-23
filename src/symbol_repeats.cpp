#include "symbol_repeats.h"

#include <algorithm>

#include "shown_font.h"
#include "uno_text.h"

namespace grlibre {

using css::uno::Reference;

void SymbolRepeats::add_list(const Reference<css::container::XIndexReplace>& rules, const rtl::OUString& list) {
  if (!rules.is() || list.isEmpty() || lists_.contains(list)) return;
  std::vector<std::set<char32_t>>& levels = lists_[list];
  levels.resize(static_cast<size_t>(rules->getCount()));
  for (size_t level = 0; level < levels.size(); level++) {
    add_symbol_label_characters(rules, static_cast<sal_Int32>(level), &levels[level]);
  }
}

void SymbolRepeats::add_label(const rtl::OUString& list, sal_Int32 level) {
  const auto levels = lists_.find(list);
  if (levels == lists_.end() || static_cast<size_t>(level) >= levels->second.size()) return;
  characters_.insert_range(levels->second[static_cast<size_t>(level)]);
}

void SymbolRepeats::add_heading(const Reference<css::beans::XPropertySet>& paragraph, const CodePoints& shown,
                                const CodePoints& stored) {
  if (shown == stored || shown.size() != stored.size() || !paragraph.is()
      || !paragraph->getPropertySetInfo()->hasPropertyByName("OutlineLevel")) {
    return;
  }
  sal_Int16 level = 0;
  paragraph->getPropertyValue("OutlineLevel") >>= level;
  for (size_t i = 0; level > 0 && i < stored.size(); i++) {
    if (shown[i] != stored[i]) characters_.insert(stored[i]);
  }
}

bool SymbolRepeats::add_field(const std::string& stored, bool number, bool in_symbol) {
  if (in_symbol) {
    if (!number) fields_.insert(stored);
    return false;
  }
  if (repeats(stored, number)) return true;
  (number ? plain_numbers_ : plain_fields_).insert(stored);
  return false;
}

bool SymbolRepeats::start_over() {
  const bool missed =
      std::ranges::any_of(plain_numbers_, [this](const std::string& stored) { return repeats(stored, true); })
      || std::ranges::any_of(plain_fields_, [this](const std::string& stored) { return repeats(stored, false); });
  plain_numbers_.clear();
  plain_fields_.clear();
  return missed;
}

bool SymbolRepeats::repeats(const std::string& stored, bool number) const {
  if (!number) return fields_.contains(stored);
  return !characters_.empty()
         && std::ranges::any_of(code_points(oustring(stored)), [this](char32_t c) { return characters_.contains(c); });
}

}  // namespace grlibre
