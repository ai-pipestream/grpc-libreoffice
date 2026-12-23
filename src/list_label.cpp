#include "list_label.h"

#include <algorithm>
#include <array>

#include <com/sun/star/container/XIndexAccess.hpp>
#include <com/sun/star/style/NumberingType.hpp>

#include "shown_font.h"
#include "symbol_font.h"
#include "uno_text.h"

namespace grlibre {

namespace NumberingType = css::style::NumberingType;
using css::uno::Reference;

namespace {

// The bullets that word processors offer from the Wingdings font, which they
// store as codes of the private use area.
constexpr std::array<std::pair<char16_t, char16_t>, 20> kWingdings = {{
    {0xF046, u'\u261E'}, {0xF06C, u'\u25CF'}, {0xF06E, u'\u25A0'}, {0xF06F, u'\u25A1'}, {0xF071, u'\u2751'},
    {0xF072, u'\u2752'}, {0xF075, u'\u25C6'}, {0xF076, u'\u2756'}, {0xF077, u'\u2B25'}, {0xF09F, u'\u2022'},
    {0xF0A7, u'\u25AA'}, {0xF0A8, u'\u25FB'}, {0xF0AB, u'\u2605'}, {0xF0D8, u'\u27A2'}, {0xF0E0, u'\u2192'},
    {0xF0E8, u'\u2794'}, {0xF0F0, u'\u21E8'}, {0xF0FC, u'\u2713'}, {0xF0FD, u'\u2612'}, {0xF0FE, u'\u2611'},
}};

// The bullet as the font shows it, where that is Wingdings and the bullet one
// of the common ones; the bullet itself otherwise.
rtl::OUString wingdings_bullet(const rtl::OUString& bullet, const rtl::OUString& font) {
  if (bullet.getLength() != 1 || font.getToken(0, ';') != "Wingdings") return bullet;
  const auto found = std::ranges::find(kWingdings, bullet[0], &std::pair<char16_t, char16_t>::first);
  return found == kWingdings.end() ? bullet : rtl::OUString(found->second);
}

}  // namespace

const ListLabels::Level& ListLabels::level_of(const Reference<css::beans::XPropertySet>& paragraph,
                                              sal_Int16 level) {
  rtl::OUString style;
  paragraph->getPropertyValue("NumberingStyleName") >>= style;
  if (const auto known = levels_.find({style, level}); known != levels_.end()) return known->second;
  Level read;
  Reference<css::container::XIndexAccess> rules;
  paragraph->getPropertyValue("NumberingRules") >>= rules;
  if (rules.is() && level >= 0 && level < rules->getCount()) rules->getByIndex(level) >>= read.rules;
  sal_Int16 type = NumberingType::NUMBER_NONE;
  rtl::OUString bullet;
  rtl::OUString font;
  for (const css::beans::PropertyValue& entry : read.rules) {
    if (entry.Name == "NumberingType") entry.Value >>= type;
    if (entry.Name == "BulletChar") entry.Value >>= bullet;
    if (entry.Name == "BulletFontName") entry.Value >>= font;
  }
  read.numbered = type != NumberingType::CHAR_SPECIAL && type != NumberingType::BITMAP
                  && type != NumberingType::NUMBER_NONE;
  if (type == NumberingType::CHAR_SPECIAL) {
    read.bullet = utf8(wingdings_bullet(bullet, font));
    read.symbol_font = is_symbol_font(utf8(font));
    read.symbol_bullet = symbol_text(read.bullet);
  }
  return levels_.emplace(std::pair(style, level), std::move(read)).first->second;
}

void ListLabels::read(const Reference<css::beans::XPropertySet>& paragraph,
                      ai::pipestream::office::v1::Paragraph* out) {
  sal_Bool in_list = false;
  paragraph->getPropertyValue("NumberingIsNumber") >>= in_list;
  if (!in_list) return;
  sal_Int16 level = 0;
  paragraph->getPropertyValue("NumberingLevel") >>= level;
  out->set_list_level(level);
  rtl::OUString text;
  paragraph->getPropertyValue("ListId") >>= text;
  out->set_list_number(lists_.try_emplace(text, static_cast<int32_t>(lists_.size()) + 1).first->second);
  const Level& rules = level_of(paragraph, level);
  out->set_list_numbered(rules.numbered);
  if (rules.bullet.empty()) {
    paragraph->getPropertyValue("ListLabelString") >>= text;
    out->set_list_label(utf8(text));
    return;
  }
  const bool in_symbol = rules.bullet != rules.symbol_bullet
                         && (rules.symbol_font
                             || level_in_symbol_font(rules.rules, label_in_symbol_font(paragraph, styles_), styles_));
  out->set_list_label(in_symbol ? rules.symbol_bullet : rules.bullet);
}

}  // namespace grlibre
