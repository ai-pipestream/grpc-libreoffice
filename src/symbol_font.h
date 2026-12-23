// Text set in the Symbol font. The font shows Greek letters and signs for
// character codes that mean something else ("a" is an alpha), and documents
// store those codes, either as they are or shifted into the private use
// area (U+F061).
#pragma once

#include <string>
#include <string_view>

namespace grlibre {

// Whether a font name, which may list substitutes after a semicolon, is the
// Symbol font.
bool is_symbol_font(std::string_view font);

// The Unicode character the Symbol font shows for a code; the code itself
// where the font has no character of its own.
char32_t symbol_character(char32_t code);

// symbol_character over text, which must be valid UTF-8. The number of code
// points stays.
std::string symbol_text(std::string_view utf8);

}  // namespace grlibre
