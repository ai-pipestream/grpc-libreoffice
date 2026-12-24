// Text and marks that are easy to miss or to show by mistake, read by the
// real grlibre-worker binary: the text of content controls, text set in the
// Symbol font, and the markers of slide comments.
// Skips (exit 77) when soffice is not installed.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <print>
#include <string>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "docling_map.h"
#include "worker_fixture.h"
#include "worker_runner.h"

namespace {

namespace officev1 = ai::pipestream::office::v1;

// A Word document around the given body markup.
std::string word_document(const std::string& body, const std::string& numbering = "",
                          const std::string& notes = "", const std::string& styles = "") {
  const std::string schema = "http://schemas.openxmlformats.org/";
  const std::string type = "application/vnd.openxmlformats-officedocument.wordprocessingml.";
  const std::string head = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
  const std::string words_of = " xmlns:w=\"" + schema + "wordprocessingml/2006/main\">";
  const std::string relation = "Type=\"" + schema + "officeDocument/2006/relationships/";
  return stored_zip({
      {"[Content_Types].xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/><Override PartName="/word/numbering.xml" ContentType=")" +
           type + "numbering+xml\"/><Override PartName=\"/word/footnotes.xml\" ContentType=\"" + type +
           "footnotes+xml\"/><Override PartName=\"/word/styles.xml\" ContentType=\"" + type + "styles+xml\"/></Types>"},
      {"_rels/.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)"},
      {"word/document.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:w14="http://schemas.microsoft.com/office/word/2010/wordml"><w:body>)" +
           body + "</w:body></w:document>"},
      {"word/_rels/document.xml.rels",
       head + "<Relationships xmlns=\"" + schema + "package/2006/relationships\"><Relationship Id=\"rId1\" " +
           relation + "numbering\" Target=\"numbering.xml\"/><Relationship Id=\"rId2\" " + relation +
           "footnotes\" Target=\"footnotes.xml\"/><Relationship Id=\"rId3\" " + relation +
           "styles\" Target=\"styles.xml\"/></Relationships>"},
      {"word/numbering.xml", head + "<w:numbering" + words_of + numbering + "</w:numbering>"},
      {"word/footnotes.xml", head + "<w:footnotes" + words_of + notes + "</w:footnotes>"},
      {"word/styles.xml", head + "<w:styles" + words_of + styles + "</w:styles>"},
  });
}

std::string words(const std::string& text) {
  return "<w:r><w:t xml:space=\"preserve\">" + text + "</w:t></w:r>";
}

std::string control(const std::string& content) {
  return "<w:sdt><w:sdtPr><w:text/></w:sdtPr><w:sdtContent>" + content + "</w:sdtContent></w:sdt>";
}

std::string set_in(const std::string& font, const std::string& text) {
  return "<w:r><w:rPr><w:rFonts w:ascii=\"" + font + "\" w:hAnsi=\"" + font +
         "\"/></w:rPr><w:t>" + text + "</w:t></w:r>";
}

// A field that repeats the bookmark "mark", set in the font.
std::string reference_in(const std::string& font, const std::string& text,
                         const std::string& name = "mark", const std::string& part = "") {
  const std::string look =
      "<w:rPr><w:rFonts w:ascii=\"" + font + "\" w:hAnsi=\"" + font + "\"/></w:rPr>";
  return "<w:r>" + look + R"(<w:fldChar w:fldCharType="begin"/></w:r><w:r>)" + look +
         R"(<w:instrText xml:space="preserve"> REF )" + name + part + " </w:instrText></w:r><w:r>" + look +
         R"(<w:fldChar w:fldCharType="separate"/></w:r>)" + set_in(font, text) + "<w:r>" + look +
         R"(<w:fldChar w:fldCharType="end"/></w:r>)";
}

std::vector<officev1::StreamPagesResponse> events_of(const std::string& extension,
                                                     const std::string& document,
                                                     const std::string& parts,
                                                     const officev1::StreamOptions& options = {}) {
  std::vector<std::string> payloads;
  const auto outcome = run_with_extras("pages", extension, document, options, &payloads, parts);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          extension + " document renders ok: " + outcome.detail);
  std::vector<officev1::StreamPagesResponse> events(payloads.size());
  for (size_t i = 0; i < payloads.size(); i++) {
    require(events[i].ParseFromString(payloads[i]), "event parses");
  }
  require(!events.empty() && events.back().has_status(), "the stream ends with its status");
  require(events.back().status().warnings().empty(), "the document is read without a warning");
  return events;
}

std::vector<officev1::Paragraph> paragraphs_of(
    const std::vector<officev1::StreamPagesResponse>& events) {
  std::vector<officev1::Paragraph> paragraphs;
  for (const auto& event : events) {
    if (event.has_paragraph()) paragraphs.push_back(event.paragraph());
  }
  return paragraphs;
}

std::string run_text(const officev1::Paragraph& paragraph) {
  std::string text;
  for (const officev1::TextRun& run : paragraph.runs()) text += run.text();
  return text;
}

int64_t code_points(const std::string& text) {
  return std::ranges::count_if(text, [](char c) { return (c & 0xC0) != 0x80; });
}

// Text inside a content control is text of its paragraph, in the body and in
// a cell, and so is the text of a control inside a control.
void verify_content_controls_are_read() {
  const std::string box =
      R"(<w:sdt><w:sdtPr><w14:checkbox><w14:checked w14:val="1"/></w14:checkbox></w:sdtPr><w:sdtContent>)" +
      words("☒") + "</w:sdtContent></w:sdt>";
  const std::string link =
      R"(<w:hyperlink w:anchor="top">)" + words("link") + "</w:hyperlink>";
  const auto events = events_of(
      "docx",
      word_document("<w:p>" + words("Name: ") + control(words("filled in")) + words(".") +
                    "</w:p><w:p>" + box + words(" done") + "</w:p><w:p>" +
                    control(words("outer ") + control(words("inner"))) + words(" end") +
                    "</w:p><w:p>" + control(link) + words(" after") +
                    "</w:p><w:tbl><w:tblGrid><w:gridCol w:w=\"3000\"/><w:gridCol w:w=\"3000\"/>"
                    "</w:tblGrid><w:tr><w:tc><w:p>" +
                    words("a") + "</w:p></w:tc><w:tc><w:p>" + control(words("filled in")) +
                    "</w:p></w:tc></w:tr></w:tbl><w:p/>"),
      "all");
  const auto paragraphs = paragraphs_of(events);
  require(paragraphs.size() >= 4, "the body paragraphs arrive");
  require(run_text(paragraphs[0]) == "Name: filled in.",
          "a content control's text is read, got: " + run_text(paragraphs[0]));
  require(run_text(paragraphs[1]) == "☒ done",
          "a checkbox's mark is read, got: " + run_text(paragraphs[1]));
  require(run_text(paragraphs[2]) == "outer inner end",
          "a control inside a control is read, got: " + run_text(paragraphs[2]));
  require(run_text(paragraphs[3]) == "link after",
          "a link in a control is read, got: " + run_text(paragraphs[3]));
  std::string cell;
  for (const auto& event : events) {
    if (event.has_table()) cell = event.table().cells(1).text();
  }
  require(cell == "filled in", "a content control in a cell is read, got: " + cell);

  for (const officev1::Paragraph& paragraph : paragraphs) {
    for (const officev1::TextRun& run : paragraph.runs()) {
      require(!run.text().empty() || paragraph.runs_size() == 1, "a control adds no empty run");
    }
  }

  // The runs and the paragraphs after a control stand where the text puts
  // them, and the measured lines cover that same text.
  int64_t at = paragraphs[0].char_offset();
  for (size_t i = 0; i < 3; i++) {
    const officev1::Paragraph& paragraph = paragraphs[i];
    require(paragraph.char_offset() == at, "a paragraph starts where the text before it ends, at " + std::to_string(at) + ", got " +
                std::to_string(paragraph.char_offset()));
    for (const officev1::TextRun& run : paragraph.runs()) {
      require(run.char_offset() == at, "a run starts where the run before it ends");
      at += code_points(run.text());
    }
    at++;  // the paragraph's end
    require(paragraph.line_rects_size() == 1 && paragraph.line_rects(0).char_start() == 0 &&
                paragraph.line_rects(0).char_end() == code_points(run_text(paragraph)),
            "the line of \"" + run_text(paragraph) + "\" covers its text");
  }
}

// A redaction span that lies after a content control, or in it, hides the
// text it names and nothing else.
void verify_redaction_around_a_content_control() {
  const std::string document = word_document("<w:p>" + words("Name: ") +
                                             control(words("filled in")) + words(" SECRET end") +
                                             "</w:p>");
  auto redacted = [&](int64_t start, int64_t end) {
    officev1::StreamOptions options;
    officev1::TextSpan* span = options.add_redact_spans();
    span->set_char_start(start);
    span->set_char_end(end);
    const auto paragraphs = paragraphs_of(events_of("docx", document, "all-but-pages", options));
    require(!paragraphs.empty(), "the redacted paragraph arrives");
    return run_text(paragraphs[0]);
  };
  const std::string after = redacted(16, 22);
  require(after == "Name: filled in ██████ end", "the text after a control is hidden, got: " + after);
  const std::string inside = redacted(6, 12);
  require(inside == "Name: ██████ in SECRET end", "the text in a control is hidden, got: " + inside);
}

// Text set in the Symbol font reads as what the font shows.
void verify_symbol_font_text() {
  const auto paragraphs = paragraphs_of(events_of(
      "docx",
      word_document("<w:p>" + set_in("Symbol", "ab\uF070") +
                    R"(<w:r><w:sym w:font="Symbol" w:char="F0B7"/></w:r>)" +
                    set_in("Liberation Sans", "ab") + "</w:p>"),
      "all-but-pages"));
  require(!paragraphs.empty(), "the Symbol paragraph arrives");
  require(run_text(paragraphs[0]) == "αβπ•ab",
          "Symbol text reads as what it shows, got: " + run_text(paragraphs[0]));
}

// A text document whose first words carry a comment. The style T is the Symbol
// font.
std::string commented_document(const std::string& body, const std::string& comment) {
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0" xmlns:dc="http://purl.org/dc/elements/1.1/" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.text"><office:automatic-styles><style:style style:name="T" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style></office:automatic-styles><office:body><office:text><text:p>)" +
         body + "<office:annotation><dc:creator>Ann Lee</dc:creator><text:p>" + comment +
         "</text:p></office:annotation></text:p></office:text></office:body></office:document>";
}

// Symbol text in the cells of a text table, beside the same letters in
// another font, in a field's result, and in a text box.
void verify_symbol_font_in_cells_and_fields() {
  const std::string cell_start = "<w:tc><w:tcPr><w:tcW w:w=\"3000\" w:type=\"dxa\"/></w:tcPr>";
  const std::string nested = "<w:tbl><w:tblGrid><w:gridCol w:w=\"900\"/></w:tblGrid><w:tr>" +
                             cell_start + "<w:p>" + set_in("Symbol", "ab") +
                             "</w:p></w:tc></w:tr></w:tbl>";
  const auto events = events_of(
      "docx",
      word_document("<w:p>" + reference_in("Symbol", "ab") + words(" and ") +
                    set_in("Symbol", "ab") + "</w:p><w:tbl><w:tblGrid><w:gridCol w:w=\"3000\"/><w:gridCol w:w=\"3000\"/>"
                    "</w:tblGrid><w:tr>" +
                    cell_start + "<w:p>" + set_in("Liberation Sans", "ab") +
                    set_in("Symbol", "ab") + "</w:p><w:p>" + control(set_in("Symbol", "g")) +
                    set_in("Liberation Sans", "g") + "</w:p></w:tc>" + cell_start + "<w:p>" +
                    set_in("Liberation Sans", "ab") + "</w:p>" + nested + "<w:p>" +
                    set_in("Symbol", "ab") + "</w:p></w:tc></w:tr></w:tbl><w:p/>"),
      "all-but-pages");
  const auto paragraphs = paragraphs_of(events);
  require(!paragraphs.empty() && run_text(paragraphs[0]) == "αβ and αβ",
          "a field in the Symbol font reads as what it shows, got: " + run_text(paragraphs[0]));
  std::vector<std::string> cells;
  for (const auto& event : events) {
    if (!event.has_table()) continue;
    for (const auto& cell : event.table().cells()) cells.push_back(cell.text());
  }
  std::string all;
  for (const std::string& cell : cells) all += "[" + cell + "]";
  require(std::ranges::contains(cells, "abαβ\nγg"),
          "each part of a cell reads as its own font shows it, got: " + all);
  const auto noted = events_of("fodt", commented_document(
      "x</text:p><table:table xmlns:table=\"urn:oasis:names:tc:opendocument:xmlns:table:1.0\"><table:table-column/><table:table-row><table:table-cell><text:p>x<text:note text:note-class=\"footnote\"><text:note-citation text:label=\"a\">a</text:note-citation><text:note-body><text:p>note</text:p></text:note-body></text:note><text:span text:style-name=\"T\">a</text:span>y</text:p></table:table-cell></table:table-row></table:table><text:p>",
      "ok"), "all-but-pages");
  for (const auto& event : noted) {
    if (event.has_table()) {
      require(event.table().cells(0).text() == "xaαy",
              "a footnote's label is not taken for the text after it, got: " + event.table().cells(0).text());
    }
  }
  require(std::ranges::contains(cells, "ab\nαβ\nαβ"),
          "the text of a table in a cell is part of the cell's, got: " + all);
}

// Symbol text in a comment of a text document.
void verify_symbol_font_in_a_comment() {
  std::string text;
  for (const auto& event :
       events_of("fodt", commented_document("Plan", "ab <text:span text:style-name=\"T\">ab</text:span>"),
                 "all-but-pages")) {
    if (event.has_comment()) text = event.comment().text();
  }
  require(text == "ab αβ", "a comment reads as its fonts show it, got: " + text);
}

// Symbol text in a sheet's cell, a slide's table and a slide's comment.
void verify_symbol_font_in_sheets_and_slides() {
  const std::string head =
      R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0" xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0" xmlns:dc="http://purl.org/dc/elements/1.1/" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.)";
  const std::string styles =
      R"(<office:automatic-styles><style:style style:name="S" style:family="table-cell"><style:text-properties fo:font-family="Symbol"/></style:style><style:style style:name="T" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style></office:automatic-styles>)";
  std::string first;
  std::string second;
  std::string note;
  for (const auto& event : events_of(
           "fods",
           head + "spreadsheet\">" + styles +
               R"(<office:body><office:spreadsheet><table:table table:name="One"><table:table-row><table:table-cell table:style-name="S" office:value-type="string"><text:p>ab</text:p></table:table-cell><table:table-cell office:value-type="string"><office:annotation><text:p>ab <text:span text:style-name="T">ab</text:span></text:p></office:annotation><text:p>ab</text:p></table:table-cell></table:table-row></table:table></office:spreadsheet></office:body></office:document>)",
           "all-but-pages")) {
    if (event.has_sheet_cell_comment()) note = event.sheet_cell_comment().text();
    if (!event.has_sheet_row() || event.sheet_row().cells_size() < 2) continue;
    first = event.sheet_row().cells(0).display();
    second = event.sheet_row().cells(1).display();
  }
  require(first == "αβ" && second == "ab",
          "a sheet cell reads as its font shows it, got: " + first + ", " + second);
  require(note == "ab αβ", "a sheet's comment reads as its fonts show it, got: " + note);

  std::string cell;
  std::string comment;
  for (const auto& event : events_of(
           "fodp",
           head + "presentation\">" + styles +
               R"(<office:body><office:presentation><draw:page draw:name="First" draw:master-page-name=""><draw:frame svg:x="2cm" svg:y="2cm" svg:width="12cm" svg:height="3cm"><table:table><table:table-column/><table:table-row><table:table-cell><text:p><text:span text:style-name="T">ab</text:span> ab</text:p></table:table-cell></table:table-row></table:table></draw:frame><office:annotation svg:x="14cm" svg:y="12cm" svg:width="3cm" svg:height="2cm"><text:p><text:span text:style-name="T">ab</text:span> ab</text:p></office:annotation></draw:page></office:presentation></office:body></office:document>)",
           "all-but-pages")) {
    if (event.has_slide_shape() && event.slide_shape().table().cells_size() > 0) {
      cell = event.slide_shape().table().cells(0).text();
    }
    if (event.has_comment()) comment = event.comment().text();
  }
  require(cell == "αβ ab", "a slide's table cell reads as its font shows it, got: " + cell);
  require(comment == "αβ ab", "a slide's comment reads as its font shows it, got: " + comment);
}

// Redaction finds a secret by the letters it shows and by the ones the
// document stores, wherever either stands, and changes nothing beside it.
void verify_redaction_of_symbol_text() {
  auto redacted = [](const std::string& body, int64_t start, int64_t end) {
    officev1::StreamOptions options;
    officev1::TextSpan* span = options.add_redact_spans();
    span->set_char_start(start);
    span->set_char_end(end);
    std::string text;
    for (const auto& event : events_of("docx", word_document(body), "all-but-pages", options)) {
      if (event.has_paragraph()) text += "|" + run_text(event.paragraph());
      if (!event.has_table()) continue;
      for (const auto& cell : event.table().cells()) text += "[" + cell.text() + "]";
    }
    return text;
  };
  auto expect = [](const std::string& what, const std::string& got, const std::string& expected) {
    require(got == expected, what + ": expected " + expected + ", got " + got);
  };
  const std::string plain = set_in("Liberation Sans", "SECRET");
  const std::string symbols = set_in("Symbol", "SECRET");
  expect("the same letters stored in the Symbol font",
         redacted("<w:p>" + plain + words(" plain") + "</w:p><w:p>" + symbols + "</w:p>", 0, 6),
         "|██████ plain|██████");
  // The other way round the letters are another text, and stay.
  expect("letters that only store like a hidden Symbol text",
         redacted("<w:p>" + set_in("Symbol", "a") + words(" is an angle") + "</w:p>", 0, 1),
         "|█ is an angle");
  expect("a field that repeats a hidden Symbol text",
         redacted("<w:p><w:bookmarkStart w:id=\"1\" w:name=\"mark\"/>" + symbols +
                      "<w:bookmarkEnd w:id=\"1\"/></w:p><w:p>" + words("see ") +
                      reference_in("Symbol", "SECRET") + words(" and ") +
                      reference_in("Liberation Sans", "SECRET") +
                      "</w:p>",
                  0, 6),
         "|██████|see ██████ and ██████");
  // A hidden text that is only partly in the field: its other letters stand
  // before the field and after it.
  expect("a hidden text that starts before the field and ends after it",
         redacted("<w:p>" + words("TGF-") + "<w:bookmarkStart w:id=\"1\" w:name=\"mark\"/>" +
                      set_in("Symbol", "b") + "<w:bookmarkEnd w:id=\"1\"/>" + words(" trial began") +
                      "</w:p><w:p>" + words("The TGF-") + reference_in("Liberation Sans", "b") +
                      words(" trial ended, and a TGF-b trial") + "</w:p>",
                  0, 11),
         "|███████████ began|The ███████████ ended, and a TGF-b trial");
  // A reference to other text that is stored with the same codes stays, and
  // so does the Latin letter beside a hidden one that a reference repeats.
  auto marked = [](const std::string& name, const std::string& runs) {
    const std::string id = name == "mark" ? "1" : "2";
    return "<w:bookmarkStart w:id=\"" + id + "\" w:name=\"" + name + "\"/>" + runs + "<w:bookmarkEnd w:id=\"" + id + "\"/>";
  };
  expect("a reference to a text that is not hidden",
         redacted("<w:p>" + set_in("Symbol", "a") + "</w:p><w:p>" + marked("mark", words("Table a")) +
                      "</w:p><w:p>" + words("see ") + reference_in("Liberation Sans", "Table a") + "</w:p>",
                  0, 1),
         "|█|Table a|see Table a");
  expect("a reference to a hidden letter among others",
         redacted("<w:p>" + marked("mark", set_in("Symbol", "a") + words(" as Table a")) + "</w:p><w:p>" +
                      reference_in("Liberation Sans", "a as Table a") + "</w:p>",
                  0, 1),
         "|█ as Table a|█ as Table a");
  // A reference to a text that holds a reference itself.
  expect("a reference in the text another one repeats",
         redacted("<w:p>" + marked("mark", words("TGF-") + set_in("Symbol", "b")) + "</w:p><w:p>" +
                      marked("outer", words("the ") + reference_in("Liberation Sans", "TGF-b") + words(" data")) +
                      "</w:p><w:p>" + words("two ") +
                      reference_in("Liberation Sans", "the TGF-b data", "outer") + "</w:p>",
                  0, 5),
         "|█████|the █████ data|two the █████ data");
  // Digits can be stored in the private use area, though they show as digits.
  expect("a reference to a hidden digit of the Symbol font",
         redacted("<w:p>" + marked("mark", set_in("Symbol", "\uF034") + words(" units")) + "</w:p><w:p>" +
                      reference_in("Liberation Sans", "\uF034 units") + "</w:p>",
                  0, 1),
         "|█ units|█ units");
  // The glyphs of one replaced text stay when the one before it is replaced.
  const std::string reference = reference_in("Liberation Sans", "SECRET");
  expect("two references side by side",
         redacted("<w:p>" + marked("mark", plain) + "</w:p><w:p>" + words("A ") + reference + reference +
                      words(" end") + "</w:p>",
                  0, 6),
         "|██████|A ████████████ end");
  expect("a text with a character of two units before the hidden one",
         redacted("<w:p>" + set_in("Liberation Serif", "\U0001F600a") + words("bcd") + "</w:p>", 1, 4),
         "|\U0001F600███d");
  const std::string table =
      R"(<w:tbl><w:tblGrid><w:gridCol w:w="3000"/></w:tblGrid><w:tr><w:tc><w:tcPr><w:tcW w:w="3000" w:type="dxa"/></w:tcPr><w:p>)" +
      symbols + "</w:p></w:tc></w:tr></w:tbl>";
  const std::string beside = redacted("<w:p>" + plain + "</w:p>" + table + "<w:p/>", 0, 6);
  require(beside.contains("[██████]") && beside.starts_with("|██████"),
          "a Symbol text in a cell is hidden, got: " + beside);
  // The character beyond the first 65536 has the portion written as a whole.
  expect("the symbols beside a hidden one",
         redacted("<w:p>" + set_in("Symbol", "a\u00D2\u00B4\U0001F600bcd") + "</w:p>", 6, 7),
         "|α®×\U0001F600βχ█");
}

// A comment is hidden by what it shows, and the rest of it reads as before.
void verify_redaction_of_symbol_text_in_a_comment() {
  auto comment_after = [](const std::string& body, const std::string& comment, int64_t end) {
    officev1::StreamOptions options;
    options.add_redact_spans()->set_char_end(end);
    std::string text;
    for (const auto& event : events_of("fodt", commented_document(body, comment), "all-but-pages", options)) {
      if (event.has_comment()) text = event.comment().text();
    }
    return text;
  };
  const std::string symbols = "<text:span text:style-name=\"T\">abg</text:span>";
  auto expect = [](const std::string& got, const std::string& expected) {
    require(got == expected, "a hidden comment: expected " + expected + ", got " + got);
  };
  expect(comment_after("αβγ secret", "see " + symbols + " and αβγ", 3), "see ███ and ███");
  expect(comment_after("αβγ secret", "see " + symbols, 3), "see ███");
  expect(comment_after("Smith", symbols + " was Smith", 5), "αβγ was █████");
}

constexpr const char* kSymbolLook = R"(<w:rPr><w:rFonts w:ascii="Symbol" w:hAnsi="Symbol"/></w:rPr>)";

// A numbered paragraph whose label starts with the letters. The look is that
// of the label in its list, the mark's that of the paragraph's end mark.
std::string numbered_document(const std::string& letters, const std::string& look, const std::string& mark,
                              const std::string& after = "", const std::string& styles = "") {
  return word_document(
      "<w:p>" + set_in("Symbol", "abg") + "</w:p><w:p><w:pPr><w:numPr><w:ilvl w:val=\"0\"/><w:numId w:val=\"1\"/></w:numPr>" +
          mark + "</w:pPr><w:bookmarkStart w:id=\"1\" w:name=\"mark\"/>" + words("item") + "<w:bookmarkEnd w:id=\"1\"/></w:p>" + after,
      R"(<w:abstractNum w:abstractNumId="0"><w:lvl w:ilvl="0"><w:start w:val="1"/><w:numFmt w:val="decimal"/><w:lvlText w:val=")" +
          letters + "%1)" + R"("/><w:lvlJc w:val="left"/>)" + look +
          R"(</w:lvl></w:abstractNum><w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num>)",
      "", styles);
}

// An OpenDocument text that starts with "abg" in the Symbol font. The style T
// is that font for characters, S too but by name, and P for paragraphs. The
// office core reads the settings of the styles only with a master page.
std::string symbol_text_document(const std::string& rest, const std::string& settings = "") {
  return std::string(R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0" xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" xmlns:form="urn:oasis:names:tc:opendocument:xmlns:form:1.0" xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0" xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.text"><office:styles><style:style style:name="S" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style>)") +
         settings + R"(</office:styles><office:automatic-styles><style:page-layout style:name="L"><style:page-layout-properties fo:page-width="21cm" fo:page-height="29cm"/></style:page-layout><style:style style:name="T" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style><style:style style:name="P" style:family="paragraph"><style:text-properties style:font-name="Symbol" fo:font-family="Symbol" fo:font-size="12pt"/></style:style></office:automatic-styles><office:master-styles><style:master-page style:name="Standard" style:page-layout-name="L"/></office:master-styles><office:body><office:text>)" +
         rest + "</office:text></office:body></office:document>";
}

constexpr const char* kSymbolWords = R"(<text:p><text:span text:style-name="T">abg</text:span></text:p>)";

std::string charted_document(const std::string& title_style, const std::string& axis_style, const std::string& title,
                             const std::string& category, const std::string& series = "S",
                             const std::string& legend_style = "plain") {
  return symbol_text_document(
      std::string(kSymbolWords) +
      R"(<text:p><draw:frame text:anchor-type="as-char" svg:width="9cm" svg:height="5cm"><draw:object><office:document office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.chart"><office:automatic-styles><style:style style:name="symbol" style:family="chart"><style:chart-properties chart:display-label="true"/><style:text-properties style:font-name="Symbol" fo:font-family="Symbol" fo:font-size="12pt"/></style:style><style:style style:name="plain" style:family="chart"><style:chart-properties chart:display-label="true"/></style:style></office:automatic-styles><office:body><office:chart><chart:chart svg:width="9cm" svg:height="5cm" chart:class="chart:bar" chart:style-name="plain"><chart:title chart:style-name=")" +
      title_style + "\"><text:p>" + title +
      R"(</text:p></chart:title><chart:legend chart:legend-position="end" chart:style-name=")" + legend_style +
      R"("/><chart:plot-area><chart:axis chart:dimension="x" chart:name="primary-x" chart:style-name=")" +
      axis_style +
      R"("><chart:categories table:cell-range-address="local-table.A2:.A2"/></chart:axis><chart:axis chart:dimension="y" chart:name="primary-y"/><chart:series chart:values-cell-range-address="local-table.B2:.B2" chart:label-cell-address="local-table.B1" chart:class="chart:bar"/></chart:plot-area><table:table table:name="local-table"><table:table-header-columns><table:table-column/></table:table-header-columns><table:table-columns><table:table-column/></table:table-columns><table:table-header-rows><table:table-row><table:table-cell><text:p/></table:table-cell><table:table-cell office:value-type="string"><text:p>)" + series + R"(</text:p></table:table-cell></table:table-row></table:table-header-rows><table:table-rows><table:table-row><table:table-cell office:value-type="string"><text:p>)" +
      category +
      R"(</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="1"><text:p>1</text:p></table:table-cell></table:table-row></table:table-rows></table:table></chart:chart></office:chart></office:body></office:document></draw:object></draw:frame></text:p>)");
}

// Hidden Symbol text goes where the document shows it outside a paragraph's own
// characters too: in list labels, notes' marks, ruby text, form controls and
// charts. The same letters in another font are another text, and stay.
void verify_redaction_of_symbol_text_beside_the_text() {
  struct Outcome {
    bool refused = false;
    std::string text;
  };
  // The PDF's text layer carries all of them; the events do not.
  auto hide = [](const std::string& extension, const std::string& document) {
    officev1::StreamOptions options;
    options.add_redact_spans()->set_char_end(3);
    std::vector<std::string> payloads;
    const auto outcome = run_with_extras("pdf", extension, document, options, &payloads);
    const bool refused = outcome.kind != grlibre::WorkerOutcome::Kind::kOk;
    require(!refused || outcome.detail.contains("redaction could not be applied"),
            "only what stays readable is refused, got: " + outcome.detail);
    return Outcome{refused, refused ? "" : pdf_text(fold_pdf(payloads))};
  };
  // Hidden once in the body, and once or more in the other place.
  auto hidden = [&hide](const std::string& what, const std::string& extension, const std::string& document,
                        int places = 1) {
    const Outcome got = hide(extension, document);
    require(!got.refused, what + " in the Symbol font is rewritten, not refused");
    int glyphs = 0;
    for (size_t at = got.text.find("███"); at != std::string::npos; at = got.text.find("███", at + 1)) glyphs++;
    require(glyphs == places + 1, what + " in the Symbol font is hidden, got: " + got.text);
  };
  auto stays = [&hide](const std::string& what, const std::string& extension, const std::string& document) {
    const Outcome got = hide(extension, document);
    require(!got.refused && got.text.contains("abg"), what + " in another font stays, got: " + got.text);
  };

  hidden("a list label", "docx", numbered_document("abg", kSymbolLook, ""));
  hidden("a list label with its paragraph's mark", "docx", numbered_document("abg", "", kSymbolLook));
  stays("a list label", "docx", numbered_document("abg", "", ""));

  const std::string note =
      R"(<w:footnote w:id="2"><w:p><w:r><w:t>below</w:t></w:r></w:p></w:footnote>)";
  auto noted = [&note](const std::string& look) {
    return word_document("<w:p>" + set_in("Symbol", "abg") + "</w:p><w:p>" + words("text") + "<w:r>" + look +
                             R"(<w:footnoteReference w:customMarkFollows="1" w:id="2"/><w:t>abg</w:t></w:r></w:p>)",
                         "", note);
  };
  // One mark in the Symbol font is no reason to hide a label whose list has a
  // font of its own.
  stays("a list label with a font of its own", "docx",
        numbered_document("abg", R"(<w:rPr><w:rFonts w:ascii="Liberation Sans" w:hAnsi="Liberation Sans"/></w:rPr>)", kSymbolLook));

  // A reference to a list item prints its label. Hidden in the body, in the
  // label and in the reference.
  auto referred = [](const std::string& look, const std::string& part) {
    return numbered_document("abg", look, "", "<w:p>" + words("see ") + reference_in("Liberation Sans", "abg1)", "mark", part) + "</w:p>");
  };
  auto see = [](const std::string& document) {
    officev1::StreamOptions options;
    options.add_redact_spans()->set_char_end(3);
    return run_text(paragraphs_of(events_of("docx", document, "all-but-pages", options)).back());
  };
  for (const char* part : {" \\r", " \\n", " \\w"}) {
    const std::string found = see(referred(kSymbolLook, part));
    require(found == "see ███1)", "a reference to a label in the Symbol font is hidden, got: " + found);
    const std::string other = see(referred("", part));
    require(other == "see abg1)", "a reference to a label in another font stays, got: " + other);
  }
  // Another reference can repeat the text that such a reference is in.
  auto repeated = [](const std::string& look) {
    return numbered_document("abg", look, "",
                             R"(<w:p><w:bookmarkStart w:id="2" w:name="outer"/>)" + reference_in("Liberation Sans", "abg1)", "mark", " \\r") +
                                 R"(<w:bookmarkEnd w:id="2"/></w:p><w:p>)" + words("see ") + reference_in("Liberation Sans", "abg1)", "outer") + "</w:p>");
  };
  const std::string outer = see(repeated(kSymbolLook));
  require(outer == "see ███1)", "a reference to a reference to a hidden label is hidden, got: " + outer);

  // A list names the numbers it prints by the level, and such a name is no text.
  officev1::StreamOptions digit;
  digit.add_redact_spans()->set_char_end(1);
  std::vector<std::string> numbered;
  run_with_extras("pdf", "docx",
                  word_document("<w:p>" + words("1") + R"(</w:p><w:p><w:pPr><w:numPr><w:ilvl w:val="0"/><w:numId w:val="1"/></w:numPr></w:pPr>)" + words("item") + "</w:p>",
                                R"X(<w:abstractNum w:abstractNumId="0"><w:lvl w:ilvl="0"><w:start w:val="2"/><w:numFmt w:val="decimal"/><w:lvlText w:val="%1)"/><w:lvlJc w:val="left"/></w:lvl></w:abstractNum><w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num>)X"),
                  digit, &numbered);
  const std::string second_item = pdf_text(fold_pdf(numbered));
  require(second_item.contains("2)") && !second_item.contains("%"), "a list's number stays, got: " + second_item);

  // The number of an item can have the labels of those it is nested under in
  // it, wherever they stand, and the reference can stand before them all. A
  // hidden text can start before the reference.
  auto nested = [](const std::string& before, const std::string& part, const std::string& printed, bool parent = true) {
    const auto item = [](int list, int level, const std::string& text) {
      return "<w:p><w:pPr><w:numPr><w:ilvl w:val=\"" + std::to_string(level) + "\"/><w:numId w:val=\"" + std::to_string(list) +
             "\"/></w:numPr></w:pPr>" + text + "</w:p>";
    };
    const auto level = [](int number, const std::string& text, const std::string& look) {
      return "<w:lvl w:ilvl=\"" + std::to_string(number) + "\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/><w:lvlText w:val=\"" +
             text + "\"/><w:lvlJc w:val=\"left\"/>" + look + "</w:lvl>";
    };
    const std::string plain = R"(<w:rPr><w:rFonts w:ascii="Liberation Sans" w:hAnsi="Liberation Sans"/></w:rPr>)";
    return word_document(
        "<w:p>" + before + set_in("Symbol", "b") + "</w:p><w:p>" + before + reference_in("Liberation Sans", printed, "mark", part) +
            "</w:p>" + (parent ? item(1, 0, words("parent")) : "") + item(2, 0, words("other")) + R"(<w:tbl><w:tblGrid><w:gridCol w:w="3000"/></w:tblGrid><w:tr><w:tc><w:tcPr><w:tcW w:w="3000" w:type="dxa"/></w:tcPr>)" +
            item(1, 1, "<w:bookmarkStart w:id=\"1\" w:name=\"mark\"/>" + words("child") + "<w:bookmarkEnd w:id=\"1\"/>") +
            "</w:tc></w:tr></w:tbl><w:p/>",
        "<w:abstractNum w:abstractNumId=\"0\">" + level(0, "b%1.", kSymbolLook) + level(1, "x%2", plain) +
            "</w:abstractNum><w:abstractNum w:abstractNumId=\"1\">" + level(0, "%1)", plain) +
            R"(</w:abstractNum><w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num><w:num w:numId="2"><w:abstractNumId w:val="1"/></w:num>)");
  };
  auto second = [](const std::string& document, int length) {
    officev1::StreamOptions options;
    options.add_redact_spans()->set_char_end(length);
    return run_text(paragraphs_of(events_of("docx", document, "all-but-pages", options)).at(1));
  };
  const std::string full = second(nested("", " \\w", "b1.x1"), 1);
  require(full.starts_with("█1") && !full.contains("b"), "a parent's label in a full number is hidden, got: " + full);
  // Also when no paragraph is on the parent's level.
  const std::string alone = second(nested("", " \\w", "b1.x1", false), 1);
  require(alone.starts_with("█1") && !alone.contains("b"), "an unused parent's label in a full number is hidden, got: " + alone);
  const std::string partly = second(nested(words("section "), " \\w", "b1.x1"), 9);
  require(partly.starts_with("█████████1"), "a hidden text that ends in a number is hidden, got: " + partly);

  // Only the characters of the labels in Symbol tell a reference apart.
  const std::string plain_child = second(nested("", " \\n", "x1"), 1);
  require(plain_child == "x1", "a reference to a label in another font stays, got: " + plain_child);

  // The mark of a paragraph can take the font from a character style.
  hidden("a list label with a style on its paragraph's mark", "docx",
         numbered_document("abg", "", R"(<w:rPr><w:rStyle w:val="CS"/></w:rPr>)", "",
                           R"(<w:style w:type="character" w:styleId="CS"><w:name w:val="CS"/>)" + std::string(kSymbolLook) + "</w:style>"));

  // Its own font goes before that of the style.
  stays("a list label whose paragraph's mark has a style in Symbol", "docx",
        numbered_document("abg", "", R"(<w:rPr><w:rStyle w:val="CS"/><w:rFonts w:ascii="Liberation Sans" w:hAnsi="Liberation Sans"/></w:rPr>)", "",
                          R"(<w:style w:type="character" w:styleId="CS"><w:name w:val="CS"/>)" + std::string(kSymbolLook) + "</w:style>"));
  // A level that no paragraph is on shows no label.
  const std::string unused = see(referred(
      R"(</w:lvl><w:lvl w:ilvl="1"><w:start w:val="1"/><w:numFmt w:val="lowerLetter"/><w:lvlText w:val="%2"/><w:lvlJc w:val="left"/>)" +
          std::string(kSymbolLook), " \\r"));
  require(unused == "see abg1)", "a reference beside an unused level in the Symbol font stays, got: " + unused);
  // A label can have the letters of the level above in it.
  const auto lettered = [](int level, const std::string& text) {
    return R"(<w:p><w:pPr><w:numPr><w:ilvl w:val=")" + std::to_string(level) + R"("/><w:numId w:val="1"/></w:numPr></w:pPr>)" + text + "</w:p>";
  };
  const std::string above = second(word_document(
      "<w:p>" + set_in("Symbol", "b") + "</w:p><w:p>" + words("see ") + reference_in("Liberation Sans", "b.1)", "mark", " \\r") + "</w:p>" +
          lettered(0, words("one")) + lettered(0, words("two")) +
          lettered(1, R"(<w:bookmarkStart w:id="1" w:name="mark"/>)" + words("child") + R"(<w:bookmarkEnd w:id="1"/>)"),
      R"X(<w:abstractNum w:abstractNumId="0"><w:lvl w:ilvl="0"><w:start w:val="1"/><w:numFmt w:val="lowerLetter"/><w:lvlText w:val="%1)"/><w:lvlJc w:val="left"/></w:lvl><w:lvl w:ilvl="1"><w:start w:val="1"/><w:numFmt w:val="decimal"/><w:lvlText w:val="%1.%2)"/><w:lvlJc w:val="left"/>)X" +
          std::string(kSymbolLook) + R"(</w:lvl></w:abstractNum><w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num>)"), 1);
  require(above == "see █.1)", "a parent's letter in a label in the Symbol font is hidden, got: " + above);

  // Other fields repeat a label, a heading or each other in a font of their own.
  const std::string outline =
      R"X(<text:outline-style style:name="Outline"><text:outline-level-style text:level="1" text:style-name="S" style:num-format="1" style:num-prefix="abg" style:num-suffix=")"/></text:outline-style>)X";
  const std::string chapter =
      R"(<text:p><text:chapter text:display="number-and-name" text:outline-level="1">abg1) Head</text:chapter></text:p>)";
  hidden("a chapter field's number", "fodt",
         symbol_text_document(std::string(kSymbolWords) + R"(<text:h text:outline-level="1">Head</text:h>)" + chapter, outline), 2);
  hidden("a chapter field's name", "fodt",
         symbol_text_document(std::string(kSymbolWords) +
             R"(<text:h text:outline-level="1"><text:span text:style-name="T">abg</text:span></text:h><text:p><text:chapter text:display="name" text:outline-level="1">abg</text:chapter></text:p>)"), 2);
  const std::string field = R"(<text:user-field-get text:name="v">abg</text:user-field-get>)";
  auto fields = [&field](const std::string& shown) {
    return symbol_text_document(
        R"(<text:user-field-decls><text:user-field-decl text:name="v" office:value-type="string" office:string-value="abg"/></text:user-field-decls>)" +
        std::string(kSymbolWords) + "<text:p>" + field + "</text:p><text:p>" + shown + "</text:p>");
  };
  hidden("a field shown once more", "fodt", fields(R"(<text:span text:style-name="T">)" + field + "</text:span>"), 2);
  stays("a field", "fodt", fields(field));

  // The mark of a note cannot be rewritten in place.
  require(hide("docx", noted(kSymbolLook)).refused, "a note's mark in the Symbol font is found");
  stays("a note's mark", "docx", noted(""));
  // Its style can have the font too, here or at the note.
  auto styled = [&note](const std::string& look) {
    return word_document("<w:p>" + set_in("Symbol", "abg") + "</w:p><w:p>" + words("text") +
                             R"(<w:r><w:rPr><w:rStyle w:val="FR"/></w:rPr><w:footnoteReference w:customMarkFollows="1" w:id="2"/><w:t>abg</w:t></w:r></w:p>)",
                         "", note, R"(<w:style w:type="character" w:styleId="FR"><w:name w:val="footnote reference"/>)" + look + "</w:style>");
  };
  require(hide("docx", styled(kSymbolLook)).refused, "a note's mark in a style of the Symbol font is found");
  stays("a note's mark in a style", "docx", styled(""));
  auto cited = [](const std::string& styles, const std::string& kind = "footnote",
                  const std::string& endnotes = "") {
    return symbol_text_document(std::string(kSymbolWords) +
        "<text:p>text<text:note text:note-class=\"" + kind + R"("><text:note-citation text:label="abg">abg</text:note-citation><text:note-body><text:p>below</text:p></text:note-body></text:note></text:p>)",
        "<text:notes-configuration text:note-class=\"footnote\"" + styles + "/>" + endnotes);
  };
  require(hide("fodt", cited(" text:citation-body-style-name=\"S\"")).refused, "a mark in the text in the Symbol font is found");
  require(hide("fodt", cited(" text:citation-style-name=\"S\"")).refused, "a mark at the note in the Symbol font is found");
  stays("a note's label", "fodt", cited(""));
  // Footnotes and endnotes have settings of their own.
  const std::string endnotes = R"(<text:notes-configuration text:note-class="endnote" text:citation-style-name="S"/>)";
  require(hide("fodt", cited("", "endnote", endnotes)).refused, "an endnote's mark in the Symbol font is found");
  stays("a footnote's label beside such endnotes", "fodt", cited("", "footnote", endnotes));
  stays("an endnote's label beside such footnotes", "fodt", cited(" text:citation-style-name=\"S\"", "endnote"));

  auto ruby = [](const std::string& look) {
    return word_document("<w:p>" + set_in("Symbol", "abg") + "</w:p><w:p>" + words("x ") +
                         R"(<w:r><w:ruby><w:rubyPr><w:rubyAlign w:val="center"/><w:hps w:val="12"/><w:hpsRaise w:val="18"/><w:hpsBaseText w:val="24"/><w:lid w:val="ja-JP"/></w:rubyPr><w:rt><w:r>)" +
                         look + "<w:t>abg</w:t></w:r></w:rt><w:rubyBase>" + words("base") + "</w:rubyBase></w:ruby></w:r>" +
                         words(" y") + "</w:p>");
  };
  // The office core takes no new ruby text for a portion.
  require(hide("docx", ruby(kSymbolLook)).refused, "ruby text in the Symbol font is found");
  stays("ruby text", "docx", ruby(""));

  auto controls = [](const std::string& style) {
    return symbol_text_document(
        R"(<office:forms form:automatic-focus="false" form:apply-design-mode="false"><form:form form:name="F"><form:checkbox form:name="box" form:id="c1" form:label="abg"/><form:text form:name="field" form:id="c2" form:current-value="abg" form:value="abg"/></form:form></office:forms>)" +
        std::string(kSymbolWords) + "<text:p><draw:control text:anchor-type=\"as-char\"" + style +
        " svg:width=\"5cm\" svg:height=\"1cm\" draw:control=\"c1\"/><draw:control text:anchor-type=\"as-char\"" + style +
        " svg:width=\"5cm\" svg:height=\"1cm\" draw:control=\"c2\"/></text:p>");
  };
  hidden("a form control", "fodt", controls(" draw:text-style-name=\"P\""), 2);
  stays("a form control", "fodt", controls(""));

  // The service does not rewrite a chart: one that shows the text is refused.
  require(hide("fodt", charted_document("symbol", "plain", "abg", "Q1")).refused,
          "a chart's title in the Symbol font is found");
  require(hide("fodt", charted_document("plain", "symbol", "Sales", "abg")).refused,
          "a chart's category on an axis in the Symbol font is found");
  stays("a chart's title", "fodt", charted_document("plain", "plain", "abg", "Q1"));
  // An axis does not draw the names of the series, nor the legend the categories.
  require(hide("fodt", charted_document("plain", "plain", "Sales", "Q1", "abg", "symbol")).refused,
          "a series in a legend in the Symbol font is found");
  stays("a series beside an axis in the Symbol font", "fodt", charted_document("plain", "symbol", "Sales", "Q1", "abg"));
  stays("a category beside a legend in the Symbol font", "fodt",
        charted_document("plain", "plain", "Sales", "abg", "S", "symbol"));

  auto changed = [](std::string document, const std::string& from, const std::string& to) {
    require(document.contains(from), "the chart has " + from);
    for (size_t at = 0; (at = document.find(from, at)) != std::string::npos; at += to.size()) document.replace(at, from.size(), to);
    return document;
  };
  // The legend of a pie lists its categories, and not the name of the series.
  for (const char* kind : {"chart:circle", "chart:ring"}) {
    // The series of a ring is a circle's.
    auto pie = [&changed, kind](const std::string& document) {
      const std::string series = R"(local-table.B1" chart:class=")";
      return changed(changed(document, series + "chart:bar", series + "chart:circle"), "chart:class=\"chart:bar\"",
                     "chart:class=\"" + std::string(kind) + "\"");
    };
    require(hide("fodt", pie(charted_document("plain", "plain", "Sales", "abg", "S", "symbol"))).refused,
            "a category in a pie's legend in the Symbol font is found");
    stays("a series beside a pie's legend in the Symbol font", "fodt",
          pie(charted_document("plain", "plain", "abg", "Q1", "abg", "symbol")));
  }
  // A point can have a font of its own for its label.
  auto labelled = [&changed](const std::string& series, const std::string& point) {
    std::string document = changed(charted_document("plain", "plain", "Sales", "abg"), "</office:automatic-styles><office:body><office:chart>",
        R"(<style:style style:name="symbol-label" style:family="chart"><style:chart-properties chart:data-label-text="true"/><style:text-properties style:font-name="Symbol" fo:font-family="Symbol" fo:font-size="12pt"/></style:style><style:style style:name="plain-label" style:family="chart"><style:chart-properties chart:data-label-text="true"/><style:text-properties style:font-name="Liberation Sans" fo:font-family="Liberation Sans" fo:font-size="12pt"/></style:style></office:automatic-styles><office:body><office:chart>)");
    return changed(document, R"(chart:label-cell-address="local-table.B1" chart:class="chart:bar"/>)",
                   R"(chart:label-cell-address="local-table.B1" chart:class="chart:bar" chart:style-name=")" + series + "\">" + point + "</chart:series>");
  };
  require(hide("fodt", labelled("symbol-label", "")).refused, "a data label in the Symbol font is found");
  require(hide("fodt", labelled("plain-label", R"(<chart:data-point chart:style-name="symbol-label"/>)")).refused,
          "a point's label in the Symbol font is found");
  stays("a point's label", "fodt", labelled("symbol-label", R"(<chart:data-point chart:style-name="plain-label"/>)"));
}

// Overlapping bookmarks repeat each other's text; each is still known.
void verify_redaction_with_overlapping_bookmarks() {
  constexpr int kBookmarks = 400;
  std::string starts;
  std::string ends;
  std::string references;
  for (int i = 1; i <= kBookmarks; i++) {
    const std::string number = std::to_string(i);
    starts += "<w:bookmarkStart w:id=\"" + number + "\" w:name=\"m" + number + "\"/>";
    ends += "<w:bookmarkEnd w:id=\"" + number + "\"/>";
    references += "<w:p>" + reference_in("Liberation Sans", "a as Table a", "m" + number) + "</w:p>";
  }
  std::string runs;
  for (int i = 0; i < 50; i++) runs += set_in(i % 2 == 0 ? "Liberation Sans" : "Liberation Serif", "x");
  officev1::StreamOptions options;
  options.add_redact_spans()->set_char_end(1);
  int kept = 0;
  const std::string document = word_document("<w:p>" + starts + set_in("Symbol", "a") + words(" as Table a") + ends +
                                             "</w:p><w:p>" + runs + "</w:p>" + references);
  for (const auto& paragraph : paragraphs_of(events_of("docx", document, "all-but-pages", options))) {
    kept += run_text(paragraph) == "█ as Table a" ? 1 : 0;
  }
  require(kept == kBookmarks + 1, "every reference keeps the text beside the hidden one, got " + std::to_string(kept));
}

// A text form field in a content control takes a value like any other.
void verify_form_field_in_a_content_control() {
  const std::string field =
      R"(<w:r><w:fldChar w:fldCharType="begin"><w:ffData><w:name w:val="who"/><w:enabled/><w:textInput/></w:ffData></w:fldChar></w:r><w:r><w:instrText xml:space="preserve"> FORMTEXT </w:instrText></w:r><w:r><w:fldChar w:fldCharType="separate"/></w:r>)" +
      words("nobody") + R"(<w:r><w:fldChar w:fldCharType="end"/></w:r>)";
  officev1::StreamOptions options;
  officev1::FormFillValue* fill = options.add_form_values();
  fill->set_name("who");
  fill->set_value("Ann Lee");
  const auto paragraphs = paragraphs_of(events_of(
      "docx",
      word_document("<w:p>" + words("By ") + control(field) + words(" today") + "</w:p>"),
      "all-but-pages", options));
  require(!paragraphs.empty() && run_text(paragraphs[0]) == "By Ann Lee today",
          "the field is filled and nothing else changes, got: " + run_text(paragraphs[0]));
}

// Two slides; the comment sits on the first.
std::string deck(const std::string& comment) {
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:dc="http://purl.org/dc/elements/1.1/" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.presentation">
 <office:body><office:presentation>
  <draw:page draw:name="First" draw:master-page-name="">
   <draw:frame svg:x="2cm" svg:y="2cm" svg:width="12cm" svg:height="3cm"><draw:text-box><text:p>Plan</text:p></draw:text-box></draw:frame>
)" + comment + R"(  </draw:page>
  <draw:page draw:name="Second" draw:master-page-name="">
   <draw:frame svg:x="2cm" svg:y="2cm" svg:width="12cm" svg:height="3cm"><draw:text-box><text:p>Steps</text:p></draw:text-box></draw:frame>
  </draw:page>
 </office:presentation></office:body>
</office:document>
)";
}

// A comment on a slide is a Comment event. The marker the office core draws
// for it is neither a shape of the slide nor part of its image: the slide
// paints the same with and without the comment.
void verify_slide_comments_leave_no_marker() {
  struct Pages {
    std::vector<std::string> images;
    std::vector<std::string> shape_types;
    std::vector<officev1::Comment> comments;
  };
  auto read = [](const std::string& comment) {
    Pages pages;
    for (const auto& event : events_of("fodp", deck(comment), "all")) {
      if (event.has_page_image()) pages.images.push_back(event.page_image().png());
      if (event.has_slide_shape()) pages.shape_types.push_back(event.slide_shape().shape_type());
      if (event.has_comment()) pages.comments.push_back(event.comment());
    }
    return pages;
  };
  const Pages plain = read("");
  const Pages commented = read(
      R"(   <office:annotation svg:x="14cm" svg:y="12cm" svg:width="3cm" svg:height="2cm"><dc:creator>Ann Lee</dc:creator><text:p>Shorten this</text:p></office:annotation>
)");
  require(plain.images.size() == 2 && plain.comments.empty(), "the deck without a comment renders");
  require(commented.comments.size() == 1, "the comment arrives once");
  const officev1::Comment& comment = commented.comments[0];
  require(comment.text() == "Shorten this" && comment.author() == "Ann Lee" &&
              comment.page_index() == 0,
          "the comment arrives with its text, its author and its slide");
  require(commented.shape_types == plain.shape_types, "a comment's marker is no shape of the slide");
  require(commented.images == plain.images, "a comment does not change the image of its slide");
}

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
                                   list_item(4, 0, "and on") + list_item(6, 0, "star") + list_item(7, 0, "other dot"),
                               numbering),
                 {{"one", 0, "1.", true, 1}, {"one a", 1, "(a)", true, 1}, {"dot", 0, "•", false, 2},
                  {"ring", 1, "o", false, 2}, {"dash", 2, "–", false, 2}, {"text", -1, "", false, 0},
                  {"two", 0, "2.", true, 1}, {"two one", 2, "2.I", true, 1}, {"again", 0, "1.", true, 3},
                  {"again a", 1, "(a)", true, 3}, {"bare", 0, "", false, 4}, {"goes on", 0, "2.", true, 3},
                  {"and on", 0, "3.", true, 3}, {"star", 0, "★", false, 5}, {"other dot", 0, "•", false, 6}});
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

// A hidden text is hidden in a label too, unless it is a number that the list
// counts to.
void verify_redaction_beside_a_list() {
  auto check = [](const std::string& before, const std::string& hidden, int length, const std::string& level,
                  const std::vector<std::string>& expected) {
    std::string body = "<w:p>" + words(before + hidden + " there") + "</w:p>";
    for (size_t i = 0; i < expected.size(); i++) body += list_item(1, 0, "item");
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
  check("Age ", "3", 1, list_level(0, "decimal", "%1."), {"1.", "2.", "3."});
  check("Age ", "3", 1, list_level(0, "decimal", "3-%1"), {"█-1", "█-2", "█-3"});
  check("See ", "Annex 1", 7, list_level(0, "decimal", "Annex %1"), {"███████", "Annex 2"});
  check("Word ", "SECRET", 6, list_level(0, "none", "SEC%1RET"), {"██████"});
  check("Code ", "X", 1, list_level(0, "bullet", "X", "Arial"), {"█"});
  check("Greek ", "α", 1, list_level(0, "bullet", "a", "Symbol"), {"█"});
  check("Mark ", "✓", 1, list_level(0, "bullet", "\uF0FC", "Wingdings"), {"█"});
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
  check("controls", verify_content_controls_are_read);
  check("redaction", verify_redaction_around_a_content_control);
  check("symbol", verify_symbol_font_text);
  check("symbol-cells", verify_symbol_font_in_cells_and_fields);
  check("symbol-comment", verify_symbol_font_in_a_comment);
  check("symbol-sheets", verify_symbol_font_in_sheets_and_slides);
  check("symbol-redaction", verify_redaction_of_symbol_text);
  check("comment-redaction", verify_redaction_of_symbol_text_in_a_comment);
  check("symbol-beside", verify_redaction_of_symbol_text_beside_the_text);
  check("bookmarks", verify_redaction_with_overlapping_bookmarks);
  check("form", verify_form_field_in_a_content_control);
  check("comments", verify_slide_comments_leave_no_marker);
  check("lists", verify_list_labels);
  check("list-fonts", verify_fonts_of_list_labels);
  check("list-redaction", verify_redaction_beside_a_list);
  require(found, "no check is named " + only);
  std::println("hidden_text_test OK");
  return 0;
}
