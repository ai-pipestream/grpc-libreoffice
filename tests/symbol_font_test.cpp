// The Symbol font's character codes read as the characters it shows.

#include "symbol_font.h"

#include <cstdlib>
#include <print>
#include <string>

namespace {

void require(bool condition, const std::string& what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    std::exit(1);
  }
}

void reads(const std::string& text, const std::string& expected) {
  const std::string got = grlibre::symbol_text(text);
  require(got == expected, "\"" + text + "\" reads \"" + expected + "\", got \"" + got + "\"");
}

}  // namespace

int main() {
  require(grlibre::is_symbol_font("Symbol"), "Symbol is the font");
  require(grlibre::is_symbol_font("symbol;Arial"), "substitutes do not matter");
  require(!grlibre::is_symbol_font("Segoe UI Symbol"), "another font with Symbol in its name");
  require(!grlibre::is_symbol_font("OpenSymbol"), "OpenSymbol is another font");
  require(!grlibre::is_symbol_font("Symbols"), "a longer name is another font");
  require(!grlibre::is_symbol_font(""), "no font");

  reads("", "");
  reads("abcABC", "αβχΑΒΧ");
  reads("\uF061\uF0B7", "α•");
  reads("\u00D6`", "√‾");
  reads("\u00A3 \u00B3", "≤ ≥");
  // Digits and shared punctuation keep their meaning.
  reads("0129 (+)", "0129 (+)");
  // A soft hyphen in a word is not the arrow the font has at its code.
  reads("a\u00ADb\uF0AD", "α\u00ADβ↑");
  // Codes the font has no character for, and text that is no code of the
  // font, stay as they are.
  reads("\t\n\u0085\uF07F", "\t\n\u0085\uF07F");
  reads("α漢😀", "α漢😀");
  // A sequence cut off at the end does not read past the text.
  reads("a\xF0", "α\xF0");
  std::println("symbol_font_test OK");
  return 0;
}
