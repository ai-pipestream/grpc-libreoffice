#include "redaction_text.h"

#include <algorithm>

#include <rtl/ustrbuf.hxx>

namespace grlibre {

CodePoints code_points(const rtl::OUString& text) {
  CodePoints out;
  out.reserve(static_cast<size_t>(text.getLength()));
  for (sal_Int32 i = 0; i < text.getLength();) {
    out.push_back(static_cast<char32_t>(text.iterateCodePoints(&i)));
  }
  return out;
}

rtl::OUString from_code_points(const CodePoints& text) {
  rtl::OUStringBuffer buffer(static_cast<sal_Int32>(text.size()));
  for (char32_t c : text) buffer.appendUtf32(static_cast<sal_uInt32>(c));
  return buffer.makeStringAndClear();
}

bool redaction_space(char32_t c) {
  return c == U' ' || c == U'\t' || c == U'\n' || c == U'\r' || c == U'\v'
      || c == U'\f' || c == 0x00A0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200B)
      || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F
      || c == 0x3000 || c == 0xFEFF;
}

Intervals merged(Intervals found) {
  std::sort(found.begin(), found.end());
  Intervals out;
  for (const auto& interval : found) {
    if (!out.empty() && interval.first <= out.back().second) {
      out.back().second = std::max(out.back().second, interval.second);
    } else {
      out.push_back(interval);
    }
  }
  return out;
}

Intervals covered_intervals(const CodePoints& text,
                            const std::vector<CodePoints>& pieces) {
  Intervals found;
  for (const CodePoints& piece : pieces) {
    if (piece.empty() || piece.size() > text.size()) continue;
    for (size_t at = text.find(piece); at != CodePoints::npos;
         at = text.find(piece, at + 1)) {
      found.emplace_back(at, at + piece.size());
    }
  }
  return merged(std::move(found));
}

Intervals covered_by_either(const CodePoints& shown, const CodePoints& stored,
                            const std::vector<CodePoints>& pieces) {
  Intervals found = covered_intervals(shown, pieces);
  if (stored == shown) return found;
  found.append_range(covered_intervals(stored, pieces));
  return merged(std::move(found));
}

CodePoints masked(CodePoints text, const Intervals& intervals) {
  for (const auto& [first, last] : intervals) {
    for (size_t i = first; i < last && i < text.size(); i++) {
      text[i] = kRedactionGlyph;
    }
  }
  return text;
}

namespace {
constexpr sal_Unicode kNumberName = 1;
constexpr sal_Int32 kListLevels = 10;
}  // namespace

rtl::OUString without_number_names(const rtl::OUString& format, sal_Int32 levels, std::vector<rtl::OUString>* names) {
  rtl::OUStringBuffer text;
  for (sal_Int32 at = 0; at < format.getLength();) {
    sal_Int32 end = at + 1;
    while (format[at] == '%' && end < format.getLength() && format[end] >= '0' && format[end] <= '9') end++;
    const bool plain = end > at + 1 && end < at + 4 && format[at + 1] != '0';
    const sal_Int32 level = plain ? format.copy(at + 1, end - at - 1).toInt32() : 0;
    if (level > 0 && level <= kListLevels && end < format.getLength() && format[end] == '%') {
      const rtl::OUString name = format.copy(at, end + 1 - at);
      at = end + 1;
      // The office core has no number for a deeper level, and shows its name.
      if (level > levels) {
        text.append(name);
        continue;
      }
      names->push_back(name);
      text.append(kNumberName);
    } else {
      text.append(format[at++]);
    }
  }
  return text.makeStringAndClear();
}

rtl::OUString with_number_names(const rtl::OUString& text, const std::vector<rtl::OUString>& names) {
  rtl::OUStringBuffer format;
  size_t name = 0;
  for (sal_Int32 at = 0; at < text.getLength(); at++) {
    if (text[at] == kNumberName && name < names.size()) {
      format.append(names[name++]);
    } else {
      format.append(text[at]);
    }
  }
  return format.makeStringAndClear();
}

Intervals numbers_of_label(const CodePoints& label, const rtl::OUString& format, sal_Int32 levels) {
  std::vector<rtl::OUString> names;
  CodePoints authored = code_points(without_number_names(format, levels, &names));
  if (names.empty()) return {};
  const auto name = static_cast<char32_t>(kNumberName);
  const CodePoints before = authored.substr(0, authored.find(name));
  const CodePoints after = authored.substr(authored.rfind(name) + 1);
  if (label.size() < before.size() + after.size() || !label.starts_with(before) || !label.ends_with(after)) return {};
  // The texts between two numbers, and where they are from the front on. When
  // they are elsewhere from the back on, one of them can also be in a number.
  const size_t end = label.size() - after.size();
  authored = authored.substr(before.size(), authored.size() - before.size() - after.size());
  std::vector<CodePoints> texts;
  Intervals numbers;
  size_t at = before.size();
  for (size_t from = 1; from < authored.size();) {
    const size_t next = authored.find(name, from);
    const CodePoints text = authored.substr(from, next - from);
    from = next + 1;
    if (text.empty()) continue;
    const size_t found = label.find(text, at);
    if (found == CodePoints::npos || found + text.size() > end) return {};
    numbers.emplace_back(at, found);
    at = found + text.size();
    texts.push_back(text);
  }
  numbers.emplace_back(at, end);
  size_t last = end;
  for (size_t i = texts.size(); i-- > 0;) {
    if (label.rfind(texts[i], last - texts[i].size()) != numbers[i].second) return {};
    last = numbers[i].second;
  }
  return numbers;
}

Intervals covered_in_label(const CodePoints& shown, const CodePoints& stored, const Intervals& numbers,
                           const std::vector<CodePoints>& pieces) {
  Intervals covered;
  for (const CodePoints& text : {shown, stored}) {
    for (const CodePoints& piece : pieces) {
      if (piece.empty()) continue;
      for (size_t at = text.find(piece); at != CodePoints::npos; at = text.find(piece, at + 1)) {
        const size_t end = at + piece.size();
        const bool counted = std::ranges::any_of(numbers, [&](const auto& number) {
          return number.first <= at && end <= number.second;
        });
        if (!counted) covered.emplace_back(at, end);
      }
    }
  }
  return merged(std::move(covered));
}

}  // namespace grlibre
