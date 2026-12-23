// UTF-8 to and from the office core's own strings.
#pragma once

#include <string>

#include <rtl/string.hxx>
#include <rtl/ustring.hxx>

namespace grlibre {

inline std::string utf8(const rtl::OUString& text) {
  rtl::OString bytes = rtl::OUStringToOString(text, RTL_TEXTENCODING_UTF8);
  return std::string(bytes.getStr(), static_cast<size_t>(bytes.getLength()));
}

inline rtl::OUString oustring(const std::string& text) {
  return rtl::OUString(text.data(), static_cast<sal_Int32>(text.size()),
                       RTL_TEXTENCODING_UTF8);
}

}  // namespace grlibre
