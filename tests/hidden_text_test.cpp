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
#include "worker_fixture.h"
#include "worker_runner.h"

namespace {

namespace officev1 = ai::pipestream::office::v1;

// A Word document around the given body markup.
std::string word_document(const std::string& body) {
  return stored_zip({
      {"[Content_Types].xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>)"},
      {"_rels/.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)"},
      {"word/document.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:w14="http://schemas.microsoft.com/office/word/2010/wordml"><w:body>)" +
           body + "</w:body></w:document>"},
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
  const auto events = events_of(
      "docx",
      word_document("<w:p>" + words("Name: ") + control(words("filled in")) + words(".") +
                    "</w:p><w:p>" + box + words(" done") + "</w:p><w:p>" +
                    control(words("outer ") + control(words("inner"))) + words(" end") +
                    "</w:p><w:tbl><w:tblGrid><w:gridCol w:w=\"3000\"/><w:gridCol w:w=\"3000\"/>"
                    "</w:tblGrid><w:tr><w:tc><w:p>" +
                    words("a") + "</w:p></w:tc><w:tc><w:p>" + control(words("filled in")) +
                    "</w:p></w:tc></w:tr></w:tbl><w:p/>"),
      "all");
  const auto paragraphs = paragraphs_of(events);
  require(paragraphs.size() >= 3, "the body paragraphs arrive");
  require(run_text(paragraphs[0]) == "Name: filled in.",
          "a content control's text is read, got: " + run_text(paragraphs[0]));
  require(run_text(paragraphs[1]) == "☒ done",
          "a checkbox's mark is read, got: " + run_text(paragraphs[1]));
  require(run_text(paragraphs[2]) == "outer inner end",
          "a control inside a control is read, got: " + run_text(paragraphs[2]));
  std::string cell;
  for (const auto& event : events) {
    if (event.has_table()) cell = event.table().cells(1).text();
  }
  require(cell == "filled in", "a content control in a cell is read, got: " + cell);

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

}  // namespace

int main(int argc, char** argv) {
  if (!std::filesystem::exists(lo_install_path())) {
    std::println("SKIP: LibreOffice not found at {}", lo_install_path());
    return 77;
  }
  // One check by name, or all of them.
  const std::string only = argc > 1 ? argv[1] : "";
  auto check = [&](const std::string& name, void (*verify)()) {
    if (only.empty() || only == name) verify();
  };
  check("controls", verify_content_controls_are_read);
  check("redaction", verify_redaction_around_a_content_control);
  check("symbol", verify_symbol_font_text);
  check("comments", verify_slide_comments_leave_no_marker);
  std::println("hidden_text_test OK");
  return 0;
}
