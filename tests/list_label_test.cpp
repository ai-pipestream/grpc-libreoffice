// The labels of list items and the lists they belong to, read by the real
// grlibre-worker binary.
// Skips (exit 77) when soffice is not installed.

#include <filesystem>
#include <print>
#include <string>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "docling_map.h"
#include "document_fixture.h"
#include "worker_fixture.h"
#include "worker_runner.h"

namespace {

// One level of a Word list. The look goes to its label.
std::string list_level(int number, const std::string& format, const std::string& label, const std::string& font = "") {
  return "<w:lvl w:ilvl=\"" + std::to_string(number) + "\"><w:start w:val=\"1\"/><w:numFmt w:val=\"" + format +
         "\"/><w:lvlText w:val=\"" + label + "\"/><w:lvlJc w:val=\"left\"/>" +
         (font.empty() ? "" : "<w:rPr><w:rFonts w:ascii=\"" + font + "\" w:hAnsi=\"" + font + "\" w:hint=\"default\"/></w:rPr>") +
         "</w:lvl>";
}

// A definition of a list, which is also the list of that number.
std::string list_of(int id, const std::string& levels) {
  return "<w:abstractNum w:abstractNumId=\"" + std::to_string(id) + "\">" + levels + "</w:abstractNum>";
}
std::string use_of(int number, int id, const std::string& changes = "") {
  return "<w:num w:numId=\"" + std::to_string(number) + "\"><w:abstractNumId w:val=\"" + std::to_string(id) + "\"/>" + changes + "</w:num>";
}

std::string list_item(int list, int depth, const std::string& text, const std::string& mark = "") {
  return "<w:p><w:pPr><w:numPr><w:ilvl w:val=\"" + std::to_string(depth) + "\"/><w:numId w:val=\"" +
         std::to_string(list) + "\"/></w:numPr>" + mark + "</w:pPr>" + words(text) + "</w:p>";
}

struct Labelled {
  std::string text;
  int level;
  std::string label;
  bool numbered;
  int list;
};

// Reads the document and compares its paragraphs, and the items made of them.
void require_labels(const std::string& extension, const std::string& document, const std::vector<Labelled>& expected) {
  const auto events = events_of(extension, document, "all");
  const auto paragraphs = paragraphs_of(events);
  auto row = [](const std::string& text, int level, const std::string& label, bool numbered, int list) {
    return text + "|" + std::to_string(level) + "|" + label + "|" + (numbered ? "number" : "") + "|" + std::to_string(list) + "\n";
  };
  std::string got;
  std::string wanted;
  for (const auto& paragraph : paragraphs) {
    got += row(run_text(paragraph), paragraph.list_level(), paragraph.list_label(), paragraph.list_numbered(), paragraph.list_number());
  }
  for (const Labelled& one : expected) wanted += row(one.text, one.level, one.label, one.numbered, one.list);
  require(got == wanted, "the labels, got:\n" + got + "expected:\n" + wanted);
  grlibre::DoclingMapper mapper;
  for (const auto& event : events) mapper.consume(event);
  for (size_t i = 0; i < expected.size(); i++) {
    const auto& text = mapper.document().texts(static_cast<int>(i));
    if (text.has_section_header()) continue;
    require(text.has_list_item() == (expected[i].level >= 0), expected[i].text + " is a list item where it is one");
    if (!text.has_list_item()) continue;
    require(text.list_item().marker() == expected[i].label && text.list_item().enumerated() == expected[i].numbered,
            "the document keeps the label of " + expected[i].text);
  }
}

// A list item arrives with the label the page shows before it, and with the
// list it belongs to.
void verify_list_labels() {
  const std::string numbering =
      list_of(1, list_level(0, "decimal", "%1.") + list_level(1, "lowerLetter", "(%2)") + list_level(2, "upperRoman", "%1.%3")) +
      list_of(2, list_level(0, "bullet", "\uF0B7", "Symbol") + list_level(1, "bullet", "o", "Courier New") + list_level(2, "bullet", "–")) +
      list_of(3, list_level(0, "none", "")) + use_of(1, 1) + use_of(2, 2) + use_of(3, 3) +
      use_of(4, 1, R"(<w:lvlOverride w:ilvl="0"><w:startOverride w:val="1"/></w:lvlOverride>)") + use_of(5, 1) +
      use_of(6, 1, R"(<w:lvlOverride w:ilvl="0">)" + list_level(0, "bullet", "★") + "</w:lvlOverride>") + use_of(7, 2);
  require_labels("docx",
                 word_document(list_item(1, 0, "one") + list_item(1, 1, "one a") + list_item(2, 0, "dot") +
                                   list_item(2, 1, "ring") + list_item(2, 2, "dash") + "<w:p>" + words("text") + "</w:p>" +
                                   list_item(1, 0, "two") + list_item(1, 2, "two one") + list_item(4, 0, "again") +
                                   list_item(4, 1, "again a") + list_item(3, 0, "bare") + list_item(5, 0, "goes on") +
                                   list_item(1, 1, "and on a") + list_item(6, 0, "star") + list_item(7, 0, "other dot"),
                               numbering),
                 {{"one", 0, "1.", true, 1}, {"one a", 1, "(a)", true, 1}, {"dot", 0, "•", false, 2},
                  {"ring", 1, "o", false, 2}, {"dash", 2, "–", false, 2}, {"text", -1, "", false, 0},
                  {"two", 0, "2.", true, 1}, {"two one", 2, "2.I", true, 1}, {"again", 0, "1.", true, 3},
                  {"again a", 1, "(a)", true, 3}, {"bare", 0, "", false, 4}, {"goes on", 0, "2.", true, 3},
                  {"and on a", 1, "(a)", true, 3}, {"star", 0, "★", false, 5}, {"other dot", 0, "•", false, 6}});
  // In OpenDocument a heading without a number is in the list of the outline.
  const std::string open = symbol_text_document(
      R"(<text:h text:outline-level="1">Head</text:h><text:list text:style-name="N"><text:list-item><text:p>first</text:p></text:list-item><text:list-item><text:p>second</text:p></text:list-item></text:list><text:list><text:list-item><text:p>plain</text:p></text:list-item></text:list>)",
      R"x(<text:list-style style:name="N"><text:list-level-style-number text:level="1" text:style-name="S" style:num-format="a" style:num-suffix=")"/></text:list-style>)x");
  require_labels("fodt", open,
                 {{"Head", 0, "", false, 0}, {"first", 0, "α)", true, 1}, {"second", 0, "β)", true, 1}, {"plain", 0, "•", false, 2}});
  // A deeper item can come first, and an item can have a style of its own.
  const std::string item = "<text:list-item><text:p>";
  require_labels("fodt",
                 symbol_text_document(
                     R"(<text:list text:style-name="B"><text:list-item><text:list text:style-name="N">)" + item + "deep</text:p></text:list-item></text:list></text:list-item>" +
                         item + R"(dot</text:p></text:list-item></text:list><text:list text:style-name="N">)" + item + R"(one</text:p></text:list-item><text:list-item text:style-override="O"><text:p>two</text:p></text:list-item>)" + item + "three</text:p></text:list-item></text:list>",
                     R"x(<text:list-style style:name="B"><text:list-level-style-bullet text:level="1" text:bullet-char="•"/></text:list-style><text:list-style style:name="N"><text:list-level-style-number text:level="1" style:num-format="1" style:num-suffix="."/><text:list-level-style-number text:level="2" style:num-format="1" style:num-suffix=":"/></text:list-style><text:list-style style:name="O"><text:list-level-style-number text:level="1" style:num-format="A" style:num-suffix=")"/></text:list-style>)x"),
                 {{"deep", 1, "1:", true, 1}, {"dot", 0, "•", false, 1}, {"one", 0, "1.", true, 2}, {"two", 0, "B)", true, 2}, {"three", 0, "3.", true, 2}});
}

// A label shows the characters of its own font.
void verify_fonts_of_list_labels() {
  std::string numbering;
  std::string uses;
  std::string body;
  std::vector<Labelled> expected;
  auto add = [&](const std::string& format, const std::string& label, const std::string& font, const std::string& shown,
                 const std::string& mark = "") {
    const int id = static_cast<int>(expected.size()) + 1;
    numbering += list_of(id, list_level(0, format, label, font));
    uses += use_of(id, id);
    body += list_item(id, 0, "item", mark);
    expected.push_back({"item", 0, shown, format != "bullet", id});
  };
  const std::string symbol(kSymbolLook);
  add("bullet", "\uF0A7", "Wingdings", "▪");
  add("bullet", "\uF0FC", "wingdings", "✓");
  add("bullet", "l", "Wingdings", "●");
  add("bullet", "l", "Arial", "l");
  add("bullet", "\uF070", "Wingdings", "□", symbol);
  add("bullet", "a", "Courier New", "a", symbol);
  add("bullet", "a", "Symbol", "α");
  add("bullet", "", "Arial", "");
  add("lowerLetter", "(%1)", "Symbol", "(α)");
  add("lowerLetter", "(%1)", "", "(α)", symbol);
  add("lowerLetter", "(%1)", "", "(a)");
  require_labels("docx", word_document(body, numbering + uses), expected);
}

// A list has one number from its first item to where it starts to count again,
// whichever style its items have.
void verify_list_numbers() {
  const std::string restart = R"(<w:lvlOverride w:ilvl="0"><w:startOverride w:val="1"/></w:lvlOverride>)";
  const std::string star = R"(<w:lvlOverride w:ilvl="0">)" + list_level(0, "bullet", "★") + "</w:lvlOverride>";
  const std::string numbering = list_of(1, list_level(0, "decimal", "%1.") + list_level(1, "lowerLetter", "(%2)")) + use_of(1, 1) +
                                use_of(2, 1, restart) + use_of(3, 1, restart) + use_of(4, 1, star) + use_of(5, 1);
  auto check = [&](const std::vector<std::pair<int, int>>& items, const std::vector<int>& expected) {
    std::string body;
    for (const auto& [list, depth] : items) body += list_item(list, depth, "item");
    std::string got;
    std::string wanted;
    for (const auto& paragraph : paragraphs_of(events_of("docx", word_document(body, numbering), "all-but-pages"))) {
      got += std::to_string(paragraph.list_number()) + " ";
    }
    for (const int number : expected) wanted += std::to_string(number) + " ";
    require(got == wanted, "the lists of the items, got: " + got + "expected: " + wanted);
  };
  // Two lists that start again and go on in the first one's style.
  check({{1, 0}, {1, 0}, {2, 0}, {1, 0}, {1, 1}, {3, 0}, {1, 0}}, {1, 1, 2, 2, 2, 3, 3});
  // A deeper item of the first style between two of them.
  check({{1, 0}, {2, 0}, {1, 1}, {3, 0}}, {1, 2, 2, 3});
  // Only deeper items before.
  check({{1, 1}, {1, 1}, {2, 0}, {2, 0}}, {1, 1, 2, 2});
  // Bullets between the numbers.
  check({{1, 0}, {4, 0}, {5, 0}, {4, 0}}, {1, 2, 1, 2});
  // Numbers under a bullet are in its list.
  check({{1, 0}, {4, 0}, {4, 1}, {4, 1}, {1, 0}, {1, 1}}, {1, 2, 2, 2, 1, 1});
}

// A hidden text is hidden in a label too, unless it is a number that the list
// counts to.
void verify_redaction_beside_a_list() {
  auto check = [](const std::string& before, const std::string& hidden, int length, const std::string& level,
                  const std::vector<std::string>& expected, int depth = 0) {
    std::string body = "<w:p>" + words(before + hidden + " there") + "</w:p>";
    for (size_t i = 0; i < expected.size(); i++) body += list_item(1, i == 0 ? 0 : depth, "item");
    officev1::StreamOptions options;
    officev1::TextSpan* span = options.add_redact_spans();
    span->set_char_start(static_cast<int>(before.size()));
    span->set_char_end(static_cast<int>(before.size()) + length);
    const auto paragraphs = paragraphs_of(
        events_of("docx", word_document(body, list_of(1, level) + use_of(1, 1)), "all-but-pages", options));
    require(!run_text(paragraphs[0]).contains(hidden), "the text is hidden, got: " + run_text(paragraphs[0]));
    for (size_t i = 0; i < expected.size(); i++) {
      const std::string& label = paragraphs[i + 1].list_label();
      require(label == expected[i], "the label beside the hidden " + hidden + ", got: " + label);
    }
  };
  auto start = [](int number, std::string level) {
    const std::string one = "<w:start w:val=\"1\"/>";
    return level.replace(level.find(one), one.size(), "<w:start w:val=\"" + std::to_string(number) + "\"/>");
  };
  check("Age ", "3", 1, list_level(0, "decimal", "%1."), {"1.", "2.", "3."});
  check("Age ", "3", 1, list_level(0, "decimal", "3-%1"), {"█-1", "█-2", "█-3"});
  check("See ", "Annex 1", 7, list_level(0, "decimal", "Annex %1"), {"███████", "Annex 2"});
  check("Code ", "11", 2, start(111, list_level(0, "decimal", "1%1")), {"██11"});
  // The text between two numbers can look like a part of the first.
  const std::string letters = list_level(0, "lowerLetter", "%1");
  check("Code ", "a1", 2, letters + list_level(1, "decimal", "%1a%2"), {"a", "a██"}, 1);
  check("Code ", "1", 1, letters + list_level(1, "decimal", "%1.%2"), {"a", "a.1"}, 1);
  check("Code ", "1", 1, list_level(0, "none", "") + list_level(1, "decimal", "%1.%2."), {"", "1."}, 1);
  check("Word ", "SECRET", 6, list_level(0, "none", "SEC%1RET"), {"██████"});
  check("Code ", "X", 1, list_level(0, "bullet", "X", "Arial"), {"█"});
  check("Greek ", "α", 1, list_level(0, "bullet", "a", "Symbol"), {"█"});
  check("Code ", "l", 1, list_level(0, "bullet", "l", "Wingdings"), {"●"});
  check("Mark ", "✓", 1, list_level(0, "bullet", "\uF0FC", "Wingdings"), {"█"});
  // What only looks like the name of a number is text.
  officev1::StreamOptions options;
  officev1::TextSpan* span = options.add_redact_spans();
  span->set_char_start(5);
  span->set_char_end(7);
  for (const std::string number : {"50", "01"}) {
    const auto paragraphs = paragraphs_of(events_of(
        "fodt",
        symbol_text_document(
            "<text:p>Save " + number + R"( now</text:p><text:list text:style-name="N"><text:list-item><text:p>item</text:p></text:list-item></text:list>)",
            R"(<text:list-style style:name="N"><text:list-level-style-number text:level="1" style:num-prefix="%)" + number +
                R"(% " style:num-format="1" style:num-suffix="."/></text:list-style>)"),
        "all-but-pages", options));
    require(paragraphs[1].list_label() == "%██% 1.", "a number between percent signs, got: " + paragraphs[1].list_label());
  }
  // The name of a deeper level is text, and ends before what follows it.
  span->set_char_end(6);
  const auto paragraphs = paragraphs_of(events_of(
      "fodt",
      symbol_text_document(
          R"(<text:p>Save 1 now</text:p><text:list text:style-name="N"><text:list-item><text:p>item</text:p></text:list-item></text:list>)",
          R"(<text:list-style style:name="N"><text:list-level-style-number text:level="1" style:num-prefix="%5%1% " style:num-format="1" style:num-suffix="."/></text:list-style>)"),
      "all-but-pages", options));
  require(paragraphs[1].list_label() == "%5%█% 1.", "a number after the name of a level, got: " + paragraphs[1].list_label());
}

}  // namespace

int main(int argc, char** argv) {
  if (!std::filesystem::exists(lo_install_path())) {
    std::println("SKIP: LibreOffice not found at {}", lo_install_path());
    return 77;
  }
  // One check by name, or all of them.
  const std::string only = argc > 1 ? argv[1] : "";
  bool found = only.empty();
  auto check = [&](const std::string& name, void (*verify)()) {
    if (!only.empty() && only != name) return;
    found = true;
    verify();
  };
  check("lists", verify_list_labels);
  check("list-numbers", verify_list_numbers);
  check("list-fonts", verify_fonts_of_list_labels);
  check("list-redaction", verify_redaction_beside_a_list);
  require(found, "no check is named " + only);
  std::println("list_label_test OK");
  return 0;
}
