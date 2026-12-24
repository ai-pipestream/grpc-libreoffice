// The documents that the tests of text reading make, and how they read them back.
#pragma once

#include <string>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "worker_fixture.h"
#include "worker_runner.h"

namespace officev1 = ai::pipestream::office::v1;

// A Word document around the given body markup.
inline std::string word_document(const std::string& body, const std::string& numbering = "",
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

inline std::string words(const std::string& text) {
  return "<w:r><w:t xml:space=\"preserve\">" + text + "</w:t></w:r>";
}

inline std::vector<officev1::StreamPagesResponse> events_of(const std::string& extension,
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

inline std::vector<officev1::Paragraph> paragraphs_of(
    const std::vector<officev1::StreamPagesResponse>& events) {
  std::vector<officev1::Paragraph> paragraphs;
  for (const auto& event : events) {
    if (event.has_paragraph()) paragraphs.push_back(event.paragraph());
  }
  return paragraphs;
}

inline std::string run_text(const officev1::Paragraph& paragraph) {
  std::string text;
  for (const officev1::TextRun& run : paragraph.runs()) text += run.text();
  return text;
}

// An OpenDocument text that starts with "abg" in the Symbol font. The style T
// is that font for characters, S too but by name, and P for paragraphs. The
// office core reads the settings of the styles only with a master page.
inline std::string symbol_text_document(const std::string& rest, const std::string& settings = "") {
  return std::string(R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0" xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" xmlns:form="urn:oasis:names:tc:opendocument:xmlns:form:1.0" xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0" xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.text"><office:styles><style:style style:name="S" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style>)") +
         settings + R"(</office:styles><office:automatic-styles><style:page-layout style:name="L"><style:page-layout-properties fo:page-width="21cm" fo:page-height="29cm"/></style:page-layout><style:style style:name="T" style:family="text"><style:text-properties fo:font-family="Symbol"/></style:style><style:style style:name="P" style:family="paragraph"><style:text-properties style:font-name="Symbol" fo:font-family="Symbol" fo:font-size="12pt"/></style:style></office:automatic-styles><office:master-styles><style:master-page style:name="Standard" style:page-layout-name="L"/></office:master-styles><office:body><office:text>)" +
         rest + "</office:text></office:body></office:document>";
}

// The look of a run in the Symbol font.
inline constexpr const char* kSymbolLook = R"(<w:rPr><w:rFonts w:ascii="Symbol" w:hAnsi="Symbol"/></w:rPr>)";
