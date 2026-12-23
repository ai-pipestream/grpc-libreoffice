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
}  // namespace

rtl::OUString without_number_names(const rtl::OUString& format, std::vector<rtl::OUString>* names) {
  rtl::OUStringBuffer text;
  for (sal_Int32 at = 0; at < format.getLength();) {
    sal_Int32 end = at + 1;
    while (format[at] == '%' && end < format.getLength() && format[end] >= '0' && format[end] <= '9') end++;
    if (end > at + 1 && end < format.getLength() && format[end] == '%') {
      names->push_back(format.copy(at, end + 1 - at));
      text.append(kNumberName);
      at = end + 1;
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

}  // namespace grlibre
