// Where a formula that stands in a line as a character stands, read by the
// real grlibre-worker binary.
// Skips (exit 77) when LibreOffice is not installed.

#include <filesystem>
#include <map>
#include <print>
#include <set>
#include <string>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "document_fixture.h"
#include "worker_fixture.h"
#include "worker_runner.h"

namespace {

const char* const kMathSpace = "http://schemas.openxmlformats.org/officeDocument/2006/math";

std::string math(const std::string& text) {
  return std::string("<m:oMath xmlns:m=\"") + kMathSpace + "\"><m:r><m:t>" + text + "</m:t></m:r></m:oMath>";
}

std::string paragraph(const std::string& content) { return "<w:p>" + content + "</w:p>"; }

// The runs of a paragraph as text, each anchored object as <its name>.
std::string line_of(const google::protobuf::RepeatedPtrField<officev1::TextRun>& runs) {
  std::string line;
  for (const officev1::TextRun& run : runs) {
    line += run.anchored_object().empty() ? run.text() : "<" + run.anchored_object() + ">";
  }
  return line;
}

// The formulas of the document by the name of their object.
std::map<std::string, std::string> formulas_of(const std::vector<officev1::StreamPagesResponse>& events) {
  std::map<std::string, std::string> formulas;
  for (const auto& event : events) {
    if (event.has_embedded_object() && !event.embedded_object().formula().empty()) {
      formulas[event.embedded_object().name()] = event.embedded_object().formula();
    }
  }
  return formulas;
}

// A formula between two pieces of text is a run of no length between their
// runs, and it names the formula's object.
void verify_a_formula_in_a_line_says_where_it_stands() {
  const auto events = events_of(
      "docx", word_document(paragraph(words("Area: ") + math("A") + words(" and force: ") + math("F") + words("."))),
      "all");
  const auto formulas = formulas_of(events);
  require(formulas.size() == 2, "two formulas, got " + std::to_string(formulas.size()));
  const auto paragraphs = paragraphs_of(events);
  require(!paragraphs.empty(), "the paragraph is read");
  std::vector<const officev1::TextRun*> anchors;
  for (const officev1::TextRun& run : paragraphs[0].runs()) {
    if (!run.anchored_object().empty()) anchors.push_back(&run);
  }
  require(anchors.size() == 2, "two places in the line, got: " + line_of(paragraphs[0].runs()));
  require(formulas.contains(anchors[0]->anchored_object()) && formulas.contains(anchors[1]->anchored_object()) &&
              anchors[0]->anchored_object() != anchors[1]->anchored_object(),
          "each place names its own formula: " + line_of(paragraphs[0].runs()));
  require(formulas.at(anchors[0]->anchored_object()).contains("A") &&
              formulas.at(anchors[1]->anchored_object()).contains("F"),
          "the places are in the order of the line");
  const std::string expected =
      "Area: <" + anchors[0]->anchored_object() + "> and force: <" + anchors[1]->anchored_object() + ">.";
  require(line_of(paragraphs[0].runs()) == expected, "the line reads " + expected + ", got " +
                                                         line_of(paragraphs[0].runs()));
  for (const officev1::TextRun* anchor : anchors) {
    require(anchor->text().empty() && anchor->char_length() == 0, "a place has no text and no length");
  }
  require(anchors[0]->char_offset() == paragraphs[0].char_offset() + 6,
          "the first place is after the six characters before it, got " + std::to_string(anchors[0]->char_offset()));
}

// A formula in a cell says where it stands among the cell's runs.
void verify_a_formula_in_a_cell_says_where_it_stands() {
  const auto events = events_of(
      "docx",
      word_document("<w:tbl><w:tr><w:tc>" + paragraph(words("plain")) + "</w:tc><w:tc>" +
                    paragraph(words("is ") + math("x")) + "</w:tc></w:tr></w:tbl><w:p/>"),
      "all");
  const auto formulas = formulas_of(events);
  require(formulas.size() == 1, "one formula, got " + std::to_string(formulas.size()));
  bool seen = false;
  for (const auto& event : events) {
    if (!event.has_table()) continue;
    seen = true;
    require(event.table().cells_size() == 2, "two cells");
    require(line_of(event.table().cells(0).paragraphs(0).runs()) == "plain", "a cell without a formula names none");
    const std::string line = line_of(event.table().cells(1).paragraphs(0).runs());
    require(line == "is <" + formulas.begin()->first + ">", "the cell's line names the formula, got " + line);
  }
  require(seen, "the table is read");
}

}  // namespace

int main() {
  if (!std::filesystem::exists(lo_install_path())) {
    std::println("SKIP: LibreOffice not found at {}", lo_install_path());
    return 77;
  }
  verify_a_formula_in_a_line_says_where_it_stands();
  verify_a_formula_in_a_cell_says_where_it_stands();
  std::println("inline_object_test OK");
  return 0;
}
