#include "text_portions.h"

#include <com/sun/star/container/XEnumeration.hpp>
#include <com/sun/star/lang/XServiceInfo.hpp>
#include <com/sun/star/text/FilenameDisplayFormat.hpp>

#include "symbol_font.h"
#include "uno_extract.h"
#include "uno_text.h"

namespace grlibre {

using css::uno::Reference;
using css::uno::UNO_QUERY;

namespace {

std::string& source_name_storage() {
  static std::string name;
  return name;
}

}  // namespace

void set_source_name(const std::string& name) { source_name_storage() = name; }

std::string file_name_field_text(const Reference<css::beans::XPropertySet>& field) {
  sal_Int16 format = css::text::FilenameDisplayFormat::FULL;
  try {
    if (field.is()) field->getPropertyValue("FileFormat") >>= format;
  } catch (const css::uno::Exception&) {
    // Expected probe result: the default full form applies.
  }
  const std::string& name = source_name_storage();
  switch (format) {
    case css::text::FilenameDisplayFormat::PATH:
      return std::string();
    case css::text::FilenameDisplayFormat::NAME: {
      const size_t dot = name.rfind('.');
      return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
    }
    default:
      return name;
  }
}

std::string text_field_code(const Reference<css::text::XTextField>& field) {
  Reference<css::lang::XServiceInfo> info(field, UNO_QUERY);
  if (!info.is()) return std::string();
  static const std::string kPrefix = "com.sun.star.text.textfield.";
  std::string best;
  for (const rtl::OUString& name : info->getSupportedServiceNames()) {
    std::string service = utf8(name);
    if (!service.starts_with(kPrefix)) continue;
    std::string code = service.substr(kPrefix.size());
    if (code.size() > best.size()) best = code;
  }
  return best;
}

std::string text_field_target(const Reference<css::text::XTextField>& field) {
  Reference<css::beans::XPropertySet> props(field, UNO_QUERY);
  if (!props.is()) return std::string();
  try {
    rtl::OUString source;
    props->getPropertyValue("SourceName") >>= source;
    return utf8(source);
  } catch (const css::beans::UnknownPropertyException&) {
    // Expected probe result: only reference fields point at a name.
  } catch (const css::uno::Exception&) {
    // A field that refuses the read simply has no target to report.
  }
  return std::string();
}

std::string field_result(const Reference<css::text::XTextRange>& range,
                         const Reference<css::text::XTextField>& field,
                         const std::string& code) {
  if (code == "FileName") {
    return file_name_field_text(
        Reference<css::beans::XPropertySet>(field, UNO_QUERY));
  }
  std::string resolved = utf8(range->getString());
  if (resolved.empty() && field.is()) resolved = utf8(field->getPresentation(false));
  return resolved;
}

Reference<css::text::XTextField> portion_field(
    const Reference<css::beans::XPropertySet>& props) {
  Reference<css::text::XTextField> field;
  try {
    props->getPropertyValue("TextField") >>= field;
  } catch (const css::beans::UnknownPropertyException&) {
    // Expected probe result: a field portion may not expose its field.
  }
  return field;
}

bool nests_portions(const rtl::OUString& type) {
  return type == "ContentControl" || type == "InContentMetadata";
}

Reference<css::container::XEnumerationAccess> nested_portions(
    const rtl::OUString& type, const Reference<css::beans::XPropertySet>& props) {
  Reference<css::uno::XInterface> nested;
  props->getPropertyValue(type) >>= nested;
  return Reference<css::container::XEnumerationAccess>(nested, UNO_QUERY);
}

namespace {

// The text of the portions, depth portions deep in their paragraph.
std::string text_of_portions(
    const Reference<css::container::XEnumerationAccess>& paragraph, int depth) {
  std::string text;
  const Reference<css::container::XEnumeration> portions = paragraph->createEnumeration();
  while (portions->hasMoreElements()) {
    const css::uno::Any element = portions->nextElement();
    const Reference<css::text::XTextRange> range(element, UNO_QUERY);
    const Reference<css::beans::XPropertySet> props(element, UNO_QUERY);
    if (!range.is() || !props.is()) continue;
    rtl::OUString type;
    props->getPropertyValue("TextPortionType") >>= type;
    if (type == "Text") {
      rtl::OUString font;
      props->getPropertyValue("CharFontName") >>= font;
      const std::string own = utf8(range->getString());
      text += is_symbol_font(utf8(font)) ? symbol_text(own) : own;
    } else if (type == "TextField") {
      const Reference<css::text::XTextField> field = portion_field(props);
      text += field_result(range, field,
                           field.is() ? text_field_code(field) : std::string());
    } else if (nests_portions(type) && depth < kMaxPortionNesting) {
      const auto inner = nested_portions(type, props);
      if (inner.is()) text += text_of_portions(inner, depth + 1);
    }
  }
  return text;
}

}  // namespace

std::string plain_paragraph_text(
    const Reference<css::container::XEnumerationAccess>& paragraph) {
  return text_of_portions(paragraph, 0);
}

}  // namespace grlibre
