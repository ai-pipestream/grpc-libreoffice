#include "list_label.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include <com/sun/star/container/XIndexAccess.hpp>
#include <com/sun/star/style/NumberingType.hpp>

#include "shown_font.h"
#include "symbol_font.h"
#include "uno_text.h"

namespace grlibre {

namespace NumberingType = css::style::NumberingType;
using css::uno::Reference;

namespace {

struct Bullet {
  std::string_view font;
  char16_t code;
  char16_t shown;
};

// The bullets that word processors offer from fonts of signs, which documents
// store as codes of those fonts. A font of one byte has its codes shifted into
// the private use area, or as they are.
constexpr std::array<Bullet, 37> kBullets = {{
    {"wingdings", 0xF046, u'☞'},   {"wingdings", 0xF06C, u'●'},   {"wingdings", 0xF06E, u'■'},
    {"wingdings", 0xF06F, u'□'},   {"wingdings", 0xF070, u'□'},   {"wingdings", 0xF071, u'❑'},
    {"wingdings", 0xF072, u'❒'},   {"wingdings", 0xF073, u'⬧'},   {"wingdings", 0xF074, u'⧫'},
    {"wingdings", 0xF075, u'◆'},   {"wingdings", 0xF076, u'❖'},   {"wingdings", 0xF077, u'⬥'},
    {"wingdings", 0xF09F, u'•'},   {"wingdings", 0xF0A1, u'○'},   {"wingdings", 0xF0A4, u'◉'},
    {"wingdings", 0xF0A7, u'▪'},   {"wingdings", 0xF0A8, u'◻'},   {"wingdings", 0xF0AB, u'★'},
    {"wingdings", 0xF0D8, u'➢'},   {"wingdings", 0xF0E0, u'→'},   {"wingdings", 0xF0E8, u'➔'},
    {"wingdings", 0xF0F0, u'⇨'},   {"wingdings", 0xF0FB, u'✗'},   {"wingdings", 0xF0FC, u'✓'},
    {"wingdings", 0xF0FD, u'☒'},   {"wingdings", 0xF0FE, u'☑'},   {"wingdings 2", 0xF050, u'✓'},
    {"wingdings 2", 0xF052, u'☑'}, {"wingdings 2", 0xF0A3, u'□'}, {"webdings", 0xF034, u'▸'},
    {"starbats", 0xF095, u'•'},    {"opensymbol", 0xE00A, u'■'},  {"opensymbol", 0xE00B, u'□'},
    {"opensymbol", 0xE00C, u'◆'},  {"starsymbol", 0xE00A, u'■'},
    {"starsymbol", 0xE00B, u'□'},   {"starsymbol", 0xE00C, u'◆'},
}};

// The bullet as its font shows it, where the table above has it; the bullet
// itself otherwise.
rtl::OUString bullet_in(const rtl::OUString& bullet, const rtl::OUString& font) {
  if (bullet.getLength() != 1) return bullet;
  // How the office core has a bullet without a character.
  if (bullet[0] == 0) return rtl::OUString();
  const std::string name = utf8(font.getToken(0, ';').toAsciiLowerCase());
  const char16_t code = bullet[0] >= 0x20 && bullet[0] <= 0xFF ? static_cast<char16_t>(bullet[0] + 0xF000) : bullet[0];
  const auto found = std::ranges::find_if(kBullets, [&](const Bullet& known) {
    return known.code == code && known.font == name;
  });
  return found == kBullets.end() ? bullet : rtl::OUString(found->shown);
}

}  // namespace

ListLabels::ListLabels(Reference<css::uno::XInterface> document, const std::vector<std::string>& hidden)
    : document_(std::move(document)) {
  for (const std::string& piece : hidden) hidden_.push_back(code_points(oustring(piece)));
}

const ListLabels::Level& ListLabels::level_of(const Reference<css::beans::XPropertySet>& paragraph,
                                              const rtl::OUString& style, sal_Int16 level) {
  if (const auto known = levels_.find({style, level}); known != levels_.end()) return known->second;
  Level read;
  Reference<css::container::XIndexAccess> rules;
  paragraph->getPropertyValue("NumberingRules") >>= rules;
  if (rules.is() && level >= 0 && level < rules->getCount()) rules->getByIndex(level) >>= read.rules;
  sal_Int16 type = NumberingType::NUMBER_NONE;
  rtl::OUString bullet;
  rtl::OUString font;
  rtl::OUString prefix;
  rtl::OUString suffix;
  for (const css::beans::PropertyValue& entry : read.rules) {
    if (entry.Name == "NumberingType") entry.Value >>= type;
    if (entry.Name == "BulletChar") entry.Value >>= bullet;
    if (entry.Name == "BulletFontName") entry.Value >>= font;
    if (entry.Name == "ListFormat") entry.Value >>= read.format;
    if (entry.Name == "Prefix") entry.Value >>= prefix;
    if (entry.Name == "Suffix") entry.Value >>= suffix;
  }
  read.numbered = type != NumberingType::CHAR_SPECIAL && type != NumberingType::BITMAP
                  && type != NumberingType::NUMBER_NONE;
  read.none = type == NumberingType::NUMBER_NONE;
  if (read.format.isEmpty()) read.format = prefix + "%" + rtl::OUString::number(level + 1) + "%" + suffix;
  // A level above that numbers nothing leaves the label, with the text after it.
  for (sal_Int16 above = 0; read.numbered && above < level; above++) {
    css::uno::Sequence<css::beans::PropertyValue> entries;
    rules->getByIndex(above) >>= entries;
    sal_Int16 its_type = NumberingType::ARABIC;
    for (const css::beans::PropertyValue& entry : entries) {
      if (entry.Name == "NumberingType") entry.Value >>= its_type;
    }
    const rtl::OUString name = "%" + rtl::OUString::number(above + 1) + "%";
    const sal_Int32 at = its_type == NumberingType::NUMBER_NONE ? read.format.indexOf(name) : -1;
    const sal_Int32 next = at < 0 ? -1 : read.format.indexOf('%', at + name.getLength());
    if (next >= 0) read.format = read.format.replaceAt(at, next - at, rtl::OUString());
  }
  if (type == NumberingType::CHAR_SPECIAL) {
    // A bullet's own font goes before every other.
    read.own_font = !font.isEmpty();
    read.bullet = utf8(bullet_in(bullet, font));
    if (is_symbol_font(utf8(font))) read.bullet = symbol_text(read.bullet);
  }
  return levels_.emplace(std::pair(style, level), std::move(read)).first->second;
}

int32_t ListLabels::number_of(const rtl::OUString& list, const rtl::OUString& style, sal_Int16 level, bool numbered,
                              bool restarts) {
  Current& current = current_[list];
  int32_t number = numbered ? current.counted : 0;
  if (level > 0) {
    if (number == 0) number = current.number;
    if (number == 0) number = ++count_;
    return current.number = number;
  }
  const auto [known, first] = lists_.try_emplace({list, style}, 0);
  if (!numbered) number = known->second;
  // The outermost level can come after the deeper ones it is around.
  if (number == 0 && !current.begun) number = current.number;
  if (number == 0 || (first && restarts)) number = ++count_;
  if (numbered) current.counted = number;
  current.begun = true;
  return current.number = known->second = number;
}

bool ListLabels::in_symbol_font(const Reference<css::beans::XPropertySet>& paragraph, const Level& level) {
  if (!styles_.is()) styles_ = character_styles(document_);
  return level_in_symbol_font(level.rules, label_in_symbol_font(paragraph, styles_), styles_);
}

void ListLabels::read(const Reference<css::beans::XPropertySet>& paragraph,
                      ai::pipestream::office::v1::Paragraph* out) {
  sal_Bool in_list = false;
  paragraph->getPropertyValue("NumberingIsNumber") >>= in_list;
  if (!in_list) return;
  sal_Int16 level = 0;
  paragraph->getPropertyValue("NumberingLevel") >>= level;
  out->set_list_level(level);
  rtl::OUString list;
  rtl::OUString style;
  paragraph->getPropertyValue("ListId") >>= list;
  paragraph->getPropertyValue("NumberingStyleName") >>= style;
  const Level& rules = level_of(paragraph, style, level);
  std::string label = rules.bullet;
  std::string stored = label;
  if (label.empty()) {
    rtl::OUString text;
    paragraph->getPropertyValue("ListLabelString") >>= text;
    label = stored = utf8(text);
  }
  if (!rules.own_font) {
    std::string symbols = symbol_text(label);
    if (symbols != label && in_symbol_font(paragraph, rules)) label = std::move(symbols);
  }
  if (!hidden_.empty()) {
    CodePoints shown = code_points(oustring(label));
    const CodePoints written = code_points(oustring(stored));
    const Intervals numbers = rules.numbered ? numbers_of_label(written, rules.format, level + 1) : Intervals();
    const Intervals covered = covered_in_label(shown, written, numbers, hidden_);
    if (!covered.empty()) label = utf8(from_code_points(masked(std::move(shown), covered)));
  }
  out->set_list_label(label);
  out->set_list_numbered(rules.numbered);
  // Every heading of an OpenDocument text is in the outline's list, also one
  // without a number.
  const bool plain_heading = rules.none && label.empty() && out->outline_level() > 0;
  if (list.isEmpty() || plain_heading) return;
  sal_Bool restarts = false;
  paragraph->getPropertyValue("ParaIsNumberingRestart") >>= restarts;
  out->set_list_number(number_of(list, style, level, rules.numbered, restarts));
}

}  // namespace grlibre
