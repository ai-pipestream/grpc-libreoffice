// Runs the real grlibre-worker binary against a headless LibreOffice.
// Skips (exit 77) when soffice is not installed.

#include <linux/magic.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "docling_map.h"
#include "document_passwords.h"
#include "encrypted_docx_fixture.h"
#include "pdf_page_range.h"
#include "worker_runner.h"

namespace {

namespace officev1 = ai::pipestream::office::v1;

void require(bool condition, const std::string& what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    std::exit(1);
  }
}

std::string worker_path() {
  const char* path = std::getenv("GRLIBRE_WORKER");
  require(path != nullptr, "GRLIBRE_WORKER must point at the worker binary");
  return path;
}

std::string lo_install_path() {
  const char* configured = std::getenv("GRLIBRE_LO_PATH");
  return configured != nullptr ? configured : "/usr/lib/libreoffice/program";
}

// The service always stages options.pb, and the worker refuses to run
// without it; an empty file is the all-defaults StreamOptions.
void stage_default_options(const std::string& work_dir) {
  std::ofstream out(work_dir + "/options.pb", std::ios::binary);
  out.close();
  require(!out.fail(), "stage options.pb");
}

// Work dirs live on tmpfs, mirroring the service: the worker refuses a
// disk-backed work dir outright.
std::string make_work_dir() {
  const char* base = std::getenv("GRLIBRE_TMPFS_DIR");
  std::string pattern = std::string(base != nullptr && *base != '\0' ? base : "/dev/shm")
      + "/grlibre-test-XXXXXX";
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  require(::mkdtemp(buffer.data()) != nullptr, "mkdtemp");
  stage_default_options(buffer.data());
  return buffer.data();
}

// parts_token is the worker's 8th argv token: "all" or comma-joined
// DocumentPart numbers.
grlibre::WorkerOutcome run_with_parts(const std::string& mode,
                                      const std::string& extension,
                                      const std::string& document,
                                      const std::string& parts_token,
                                      std::vector<std::string>* payloads) {
  std::string work_dir = make_work_dir();
  std::vector<std::string> argv = {
      worker_path(), mode, extension, "96", "2048",
      work_dir, lo_install_path(), parts_token};
  grlibre::WorkerOutcome outcome = grlibre::run_worker(
      argv, document, std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&& payload) {
        payloads->push_back(std::move(payload));
        return true;
      });
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return outcome;
}

grlibre::WorkerOutcome run(const std::string& mode, const std::string& extension,
                           const std::string& document,
                           std::vector<std::string>* payloads) {
  return run_with_parts(mode, extension, document, "all", payloads);
}

// Runs the worker with per-request StreamOptions staged as options.pb in
// the work dir, the way the service hands extras to the worker.
grlibre::WorkerOutcome run_with_extras(const std::string& mode,
                                       const std::string& extension,
                                       const std::string& document,
                                       const officev1::StreamOptions& extras,
                                       std::vector<std::string>* payloads,
                                       const std::string& parts_token = "all",
                                       std::string* refusal = nullptr) {
  std::string work_dir = make_work_dir();
  {
    std::ofstream out(work_dir + "/options.pb", std::ios::binary);
    require(extras.SerializeToOstream(&out), "extras serialize");
  }
  std::vector<std::string> argv = {
      worker_path(), mode, extension, "96", "2048",
      work_dir, lo_install_path(), parts_token};
  grlibre::WorkerOutcome outcome = grlibre::run_worker(
      argv, document, std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&& payload) {
        payloads->push_back(std::move(payload));
        return true;
      });
  if (refusal != nullptr) {
    // A refusing worker leaves its reason behind for the parent.
    std::ifstream in(work_dir + "/refusal.txt", std::ios::binary);
    refusal->assign(std::istreambuf_iterator<char>(in),
                    std::istreambuf_iterator<char>());
  }
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return outcome;
}

// Folds a pages-mode payload list into its typed pieces.
struct PagesRun {
  officev1::DocumentInfo info;
  std::vector<officev1::PageImage> pages;
  std::vector<officev1::Paragraph> paragraphs;
  std::vector<officev1::PageStyleInfo> page_styles;
  officev1::RenderStatus status;
  bool got_status = false;
};

PagesRun fold_pages(const std::vector<std::string>& payloads) {
  PagesRun run;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "pages event parses");
    if (event.has_document_info()) run.info = event.document_info();
    if (event.has_page_image()) run.pages.push_back(event.page_image());
    if (event.has_paragraph()) run.paragraphs.push_back(event.paragraph());
    if (event.has_page_style()) run.page_styles.push_back(event.page_style());
    if (event.has_status()) {
      run.status = event.status();
      run.got_status = true;
    }
  }
  return run;
}

// Concatenates a pdf-mode payload list into the PDF bytes.
std::string fold_pdf(const std::vector<std::string>& payloads) {
  std::string pdf;
  for (const std::string& payload : payloads) {
    officev1::ConvertToPdfResponse event;
    require(event.ParseFromString(payload), "pdf event parses");
    if (event.has_pdf_chunk()) pdf += event.pdf_chunk().data();
  }
  return pdf;
}

// The DocumentInfo event of a pdf-mode payload list.
officev1::DocumentInfo pdf_info(const std::vector<std::string>& payloads) {
  officev1::DocumentInfo info;
  for (const std::string& payload : payloads) {
    officev1::ConvertToPdfResponse event;
    require(event.ParseFromString(payload), "pdf event parses");
    if (event.has_document_info()) info = event.document_info();
  }
  return info;
}

// Rasterizes a PDF with pdftoppm into a scratch dir and returns one P6
// PPM byte buffer per page. Requires poppler-utils, present in CI and the
// dev image alongside soffice.
std::vector<std::string> rasterize_pdf(const std::string& pdf) {
  std::string work_dir = make_work_dir();
  {
    std::ofstream out(work_dir + "/doc.pdf", std::ios::binary);
    out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
  }
  std::string command = "pdftoppm -r 100 '" + work_dir + "/doc.pdf' '"
      + work_dir + "/page' >/dev/null 2>&1";
  require(std::system(command.c_str()) == 0, "pdftoppm runs");
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(work_dir)) {
    if (entry.path().extension() == ".ppm") names.push_back(entry.path());
  }
  std::ranges::sort(names);
  std::vector<std::string> pages;
  for (const std::string& name : names) {
    std::ifstream in(name, std::ios::binary);
    pages.emplace_back(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
  }
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return pages;
}

// The PDF's text layer, as pdftotext extracts it: what selecting the text,
// copy and paste, or any text extraction recovers from the file.
// Requires poppler-utils, like rasterize_pdf.
std::string pdf_text(const std::string& pdf) {
  std::string work_dir = make_work_dir();
  {
    std::ofstream out(work_dir + "/doc.pdf", std::ios::binary);
    out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
  }
  std::string command = "pdftotext -enc UTF-8 '" + work_dir + "/doc.pdf' '"
      + work_dir + "/doc.txt' >/dev/null 2>&1";
  require(std::system(command.c_str()) == 0, "pdftotext runs");
  std::ifstream in(work_dir + "/doc.txt", std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return text;
}

// The longest horizontal run of near-black pixels in a P6 PPM. Text
// glyph strokes stay short; only a filled redaction box produces a long
// run.
int longest_black_run(const std::string& ppm) {
  size_t pos = 0;
  auto token = [&]() {
    while (pos < ppm.size() && std::isspace(static_cast<unsigned char>(ppm[pos]))) pos++;
    size_t start = pos;
    while (pos < ppm.size() && !std::isspace(static_cast<unsigned char>(ppm[pos]))) pos++;
    return ppm.substr(start, pos - start);
  };
  require(token() == "P6", "ppm magic");
  const int width = std::atoi(token().c_str());
  const int height = std::atoi(token().c_str());
  require(token() == "255", "ppm depth");
  pos++;  // The single whitespace byte after the header.
  require(ppm.size() - pos >= static_cast<size_t>(width) * height * 3,
          "ppm payload complete");
  int longest = 0;
  for (int y = 0; y < height; y++) {
    int current = 0;
    for (int x = 0; x < width; x++) {
      const unsigned char* p = reinterpret_cast<const unsigned char*>(
          ppm.data() + pos + (static_cast<size_t>(y) * width + x) * 3);
      const bool black = p[0] < 40 && p[1] < 40 && p[2] < 40;
      current = black ? current + 1 : 0;
      if (current > longest) longest = current;
    }
  }
  return longest;
}

// Flat-ODF fixtures: text-based stand-ins for real uploads, exercising
// sheet visibility, used ranges, notes pages, and tracked changes without
// binary blobs.
constexpr char kTwoSheetFods[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:automatic-styles>
  <style:style style:name="taShown" style:family="table">
   <style:table-properties table:display="true"/>
  </style:style>
  <style:style style:name="taHidden" style:family="table">
   <style:table-properties table:display="false"/>
  </style:style>
 </office:automatic-styles>
 <office:body>
  <office:spreadsheet>
   <table:table table:name="Shown" table:style-name="taShown">
    <table:table-column table:number-columns-repeated="4"/>
    <table:table-row table:number-rows-repeated="4">
     <table:table-cell table:number-columns-repeated="4"/>
    </table:table-row>
    <table:table-row>
     <table:table-cell table:number-columns-repeated="2"/>
     <table:table-cell office:value-type="string"><text:p>offset data</text:p></table:table-cell>
    </table:table-row>
   </table:table>
   <table:table table:name="Hidden" table:style-name="taHidden">
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>hidden data</text:p></table:table-cell>
    </table:table-row>
   </table:table>
  </office:spreadsheet>
 </office:body>
</office:document>
)";

// Three sheets with the hidden one in the middle, so leaving it out moves
// the sheet after it up one place in the emitted page list.
constexpr char kHiddenMiddleSheetFods[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:automatic-styles>
  <style:style style:name="taShown" style:family="table">
   <style:table-properties table:display="true"/>
  </style:style>
  <style:style style:name="taHidden" style:family="table">
   <style:table-properties table:display="false"/>
  </style:style>
 </office:automatic-styles>
 <office:body>
  <office:spreadsheet>
   <table:table table:name="First" table:style-name="taShown">
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>first data</text:p></table:table-cell>
    </table:table-row>
   </table:table>
   <table:table table:name="Hidden" table:style-name="taHidden">
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>hidden data</text:p></table:table-cell>
    </table:table-row>
   </table:table>
   <table:table table:name="Last" table:style-name="taShown">
    <table:table-column table:number-columns-repeated="6"/>
    <table:table-row table:number-rows-repeated="8">
     <table:table-cell table:number-columns-repeated="6"/>
    </table:table-row>
    <table:table-row>
     <table:table-cell table:number-columns-repeated="5"/>
     <table:table-cell office:value-type="string"><text:p>last data</text:p></table:table-cell>
    </table:table-row>
   </table:table>
  </office:spreadsheet>
 </office:body>
</office:document>
)";

constexpr char kNotesFodp[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:presentation="urn:oasis:names:tc:opendocument:xmlns:presentation:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.presentation">
 <office:body>
  <office:presentation>
   <draw:page draw:name="page1">
    <draw:frame draw:layer="layout" svg:width="10cm" svg:height="2cm"
     svg:x="1cm" svg:y="1cm">
     <draw:text-box><text:p>Slide one</text:p></draw:text-box>
    </draw:frame>
    <presentation:notes>
     <draw:frame presentation:class="notes" svg:width="10cm" svg:height="5cm"
      svg:x="1cm" svg:y="1cm">
      <draw:text-box><text:p>Speaker notes here</text:p></draw:text-box>
     </draw:frame>
    </presentation:notes>
   </draw:page>
  </office:presentation>
 </office:body>
</office:document>
)";

constexpr char kTrackedChangeFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:tracked-changes>
    <text:changed-region xml:id="ct1" text:id="ct1">
     <text:insertion>
      <office:change-info>
       <dc:creator>Tester</dc:creator>
       <dc:date>2024-01-01T00:00:00</dc:date>
      </office:change-info>
     </text:insertion>
    </text:changed-region>
   </text:tracked-changes>
   <text:p>Alpha <text:change-start text:change-id="ct1"/>INSERTED <text:change-end text:change-id="ct1"/>omega.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// Two pages under two different page styles: the first paragraph opens
// "First Page", the second forces a page break onto "Standard". The two
// styles share one page layout, so nothing but the style name tells the
// pages apart.
constexpr char kTwoPageStyleFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:page-layout style:name="pm1">
   <style:page-layout-properties fo:page-width="21cm" fo:page-height="29.7cm"
    fo:margin-left="2cm" fo:margin-right="2cm" fo:margin-top="2cm"
    fo:margin-bottom="2cm"/>
  </style:page-layout>
  <style:style style:name="P1" style:family="paragraph"
   style:master-page-name="First_20_Page"/>
  <style:style style:name="P2" style:family="paragraph"
   style:master-page-name="Standard"/>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="First_20_Page" style:display-name="First Page"
   style:page-layout-name="pm1" style:next-style-name="Standard"/>
  <style:master-page style:name="Standard" style:page-layout-name="pm1"/>
 </office:master-styles>
 <office:body>
  <office:text>
   <text:p text:style-name="P1">Front matter on the first page style.</text:p>
   <text:p text:style-name="P2">Body matter on the default page style.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// The joined run text of every extracted paragraph.
std::string all_paragraph_text(const PagesRun& run) {
  std::string text;
  for (const officev1::Paragraph& paragraph : run.paragraphs) {
    for (const officev1::TextRun& text_run : paragraph.runs()) {
      text += text_run.text();
    }
    text += "\n";
  }
  return text;
}

void verify_text_pages() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "txt", "Hello from the render worker.\n", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "txt pages render ok: " + outcome.detail);
  require(payloads.size() >= 3, "info + page + status events");
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "first event parses");
  require(first.has_document_info(), "first event is DocumentInfo");
  require(first.document_info().document_type() == "text", "text document type");
  require(first.document_info().page_count() >= 1, "at least one page");
  officev1::StreamPagesResponse page;
  require(page.ParseFromString(payloads[1]), "second event parses");
  require(page.has_page_image(), "second event is a page");
  const std::string& png = page.page_image().png();
  require(png.size() > 8 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G', "page is PNG");
  require(page.page_image().width_px() > 0 && page.page_image().height_px() > 0,
          "page has dimensions");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "last event parses");
  require(last.has_status(), "last event is status");
  require(last.status().state() == officev1::RenderStatus::STATE_OK, "status ok");
  require(last.status().output_bytes() > 0, "output bytes counted");
}

void verify_csv_is_spreadsheet() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "csv", "a,b,c\n1,2,3\n4,5,6\n", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "csv renders ok: " + outcome.detail);
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "csv info parses");
  require(first.document_info().document_type() == "spreadsheet", "csv is spreadsheet");
}

void verify_tsv_is_spreadsheet() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "tsv", "a\tb\n1\t2\n", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "tsv renders ok: " + outcome.detail);
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "tsv info parses");
  require(first.document_info().document_type() == "spreadsheet", "tsv is spreadsheet");
}

// The PDF now streams straight from the export filter into PdfChunk
// frames, so the checks are structural: complete PDF envelope, event
// order, chunk bounds, and byte accounting. Byte identity with any other
// export route is deliberately not asserted; the produced PDF differs in
// timestamps and document id on every run.
void verify_pdf_mode() {
  std::vector<std::string> payloads;
  auto outcome = run("pdf", "txt", "PDF output please.\n", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "pdf mode ok: " + outcome.detail);
  require(payloads.size() >= 3, "pdf info + chunk + status events");
  std::string pdf;
  long reported_bytes = -1;
  for (size_t i = 0; i < payloads.size(); i++) {
    officev1::ConvertToPdfResponse event;
    require(event.ParseFromString(payloads[i]), "pdf event parses");
    if (i == 0) require(event.has_document_info(), "first pdf event is DocumentInfo");
    if (i + 1 == payloads.size()) {
      require(event.has_status(), "last pdf event is status");
      reported_bytes = event.status().output_bytes();
    }
    if (event.has_pdf_chunk()) {
      require(event.pdf_chunk().data().size() <= 256 * 1024,
              "pdf chunk within the frame bound");
      pdf.append(event.pdf_chunk().data());
    }
  }
  require(pdf.size() > 500, "PDF has substance");
  require(pdf.starts_with("%PDF-"), "PDF magic");
  require(pdf.rfind("%%EOF") != std::string::npos &&
              pdf.rfind("%%EOF") + 10 > pdf.size(),
          "PDF ends with its EOF marker");
  require(reported_bytes == static_cast<long>(pdf.size()),
          "status output_bytes matches the streamed PDF size");
}

// A document big enough that the PDF spans several chunks proves the
// streaming aggregation: every chunk but the last is exactly the frame
// bound, and the concatenation is one valid PDF.
void verify_pdf_chunk_streaming() {
  std::string csv;
  for (int row = 0; row < 9000; row++) {
    for (int column = 0; column < 6; column++) {
      csv += "row-" + std::to_string(row) + "-col-" + std::to_string(column);
      csv += column + 1 < 6 ? ',' : '\n';
    }
  }
  std::vector<std::string> payloads;
  auto outcome = run("pdf", "csv", csv, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "big csv pdf ok: " + outcome.detail);
  std::vector<size_t> chunk_sizes;
  std::string pdf;
  for (const std::string& payload : payloads) {
    officev1::ConvertToPdfResponse event;
    require(event.ParseFromString(payload), "big pdf event parses");
    if (event.has_pdf_chunk()) {
      chunk_sizes.push_back(event.pdf_chunk().data().size());
      pdf.append(event.pdf_chunk().data());
    }
  }
  require(chunk_sizes.size() >= 2, "PDF spans several chunks");
  for (size_t i = 0; i + 1 < chunk_sizes.size(); i++) {
    require(chunk_sizes[i] == 256 * 1024, "every full chunk is the frame bound");
  }
  require(pdf.starts_with("%PDF-") && pdf.contains("%%EOF"),
          "chunk concatenation is one PDF");
}

// A flat ODT with a heading, a bold span, a 2x2 table, and an embedded 1x1
// PNG. Flat XML keeps the fixture diskless and reviewable.
const char kTypedFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:style style:name="B1" style:family="text">
   <style:text-properties fo:font-weight="bold"/>
  </style:style>
  <style:page-layout style:name="pm1">
   <style:page-layout-properties fo:page-width="21cm" fo:page-height="29.7cm"
    fo:margin-top="2cm" fo:margin-bottom="2cm" fo:margin-left="2cm" fo:margin-right="2cm"/>
  </style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Standard" style:page-layout-name="pm1">
   <style:header><text:p>Header text</text:p></style:header>
  </style:master-page>
 </office:master-styles>
 <office:body><office:text>
  <text:h text:outline-level="1">Heading One</text:h>
  <text:p>Body <text:span text:style-name="B1">bold</text:span> text.<text:note text:note-class="footnote" text:id="ftn1"><text:note-citation>1</text:note-citation><text:note-body><text:p>Footnote text.</text:p></text:note-body></text:note></text:p>
  <table:table table:name="T1">
   <table:table-column table:number-columns-repeated="2"/>
   <table:table-row>
    <table:table-cell><text:p>A1v</text:p></table:table-cell>
    <table:table-cell><text:p>B1v</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell><text:p>A2v</text:p></table:table-cell>
    <table:table-cell><text:p>B2v</text:p></table:table-cell>
   </table:table-row>
  </table:table>
  <text:p><draw:frame draw:name="Img1" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image></draw:frame></text:p>
  <text:p><draw:frame draw:name="Frame1" text:anchor-type="paragraph" svg:width="5cm" svg:height="2cm"><draw:text-box draw:chain-next-name="Frame2"><text:p>frame body with a <text:span text:style-name="B1">bold</text:span> run</text:p><text:p>and a second paragraph</text:p></draw:text-box></draw:frame><draw:frame draw:name="Frame2" text:anchor-type="paragraph" svg:x="8cm" svg:width="5cm" svg:height="2cm"><draw:text-box/></draw:frame></text:p>
  <text:p><draw:custom-shape draw:name="Shape1" text:anchor-type="paragraph" svg:width="4cm" svg:height="2cm"><text:p>shape text</text:p><draw:enhanced-geometry draw:type="rectangle"/></draw:custom-shape></text:p>
  <text:p><draw:g draw:name="WPG1" text:anchor-type="paragraph"><draw:custom-shape draw:name="GShape1" svg:x="1cm" svg:y="0cm" svg:width="3cm" svg:height="1cm"><text:p>grouped alpha</text:p><draw:enhanced-geometry draw:type="rectangle"/></draw:custom-shape><draw:custom-shape draw:name="GShape2" svg:x="1cm" svg:y="1.5cm" svg:width="3cm" svg:height="1cm"><text:p>grouped beta</text:p><draw:enhanced-geometry draw:type="rectangle"/></draw:custom-shape></draw:g></text:p>
 </office:text></office:body>
</office:document>
)";

void verify_typed_content() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kTypedFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "typed fodt renders ok: " + outcome.detail);
  int pages = 0;
  int metadata = 0;
  int tables = 0;
  int images = 0;
  bool saw_heading = false;
  bool saw_bold_run = false;
  bool table_ok = false;
  bool image_ok = false;
  bool footnote_ok = false;
  bool header_ok = false;
  bool page_style_ok = false;
  bool frame1_ok = false;
  bool frame2_ok = false;
  bool shape_ok = false;
  bool frame_leaked_into_shapes = false;
  bool out_of_body_text_in_paragraphs = false;
  bool group_ok = false;
  int group_z = -1;
  std::vector<std::string> child_paths;
  std::set<std::string> child_texts;
  bool children_ok = true;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "typed event parses");
    switch (event.event_case()) {
      case officev1::StreamPagesResponse::kPageImage:
        pages++;
        break;
      case officev1::StreamPagesResponse::kMetadata:
        metadata++;
        break;
      case officev1::StreamPagesResponse::kParagraph: {
        const officev1::Paragraph& para = event.paragraph();
        if (!para.runs().empty() && para.runs(0).text() == "Heading One") {
          saw_heading = para.outline_level() == 1 && para.page_index() == 0 &&
                        !para.runs(0).font().empty() && para.runs(0).size_pt() > 0;
        }
        std::string para_text;
        for (const officev1::TextRun& text_run : para.runs()) {
          para_text += text_run.text();
          if (text_run.text() == "bold" && text_run.weight() >= 150.0f &&
              text_run.char_offset() == 17 && text_run.char_length() == 4) {
            saw_bold_run = true;
          }
        }
        // Frame and shape text is out of the body flow and must not leak
        // into body paragraphs.
        if (para_text.contains("frame body") ||
            para_text.contains("shape text")) {
          out_of_body_text_in_paragraphs = true;
        }
        break;
      }
      case officev1::StreamPagesResponse::kTextFrame: {
        const officev1::TextFrame& frame = event.text_frame();
        if (frame.name() == "Frame1") {
          std::string text;
          bool offsets_ok = true;
          bool bold_ok = false;
          for (const officev1::TextRun& text_run : frame.runs()) {
            text += text_run.text();
            offsets_ok = offsets_ok && text_run.char_offset() == -1;
            if (text_run.text() == "bold" && text_run.weight() >= 150.0f) {
              bold_ok = true;
            }
          }
          frame1_ok = frame.chain_next() == "Frame2" &&
                      frame.width_twips() > 0 && frame.height_twips() > 0 &&
                      text == "frame body with a bold run\nand a second paragraph" &&
                      offsets_ok &&
                      bold_ok;
        }
        if (frame.name() == "Frame2") {
          frame2_ok = frame.chain_prev() == "Frame1";
        }
        break;
      }
      case officev1::StreamPagesResponse::kShape: {
        const officev1::Shape& shape = event.shape();
        if (shape.name() == "Frame1" || shape.name() == "Frame2") {
          frame_leaked_into_shapes = true;
        }
        if (shape.name() == "Shape1") {
          std::string text;
          bool offsets_ok = true;
          for (const officev1::TextRun& text_run : shape.runs()) {
            text += text_run.text();
            offsets_ok = offsets_ok && text_run.char_offset() == -1;
          }
          shape_ok = !shape.shape_type().empty() && text == "shape text" &&
                     offsets_ok && shape.width_twips() > 0;
        }
        if (shape.name() == "WPG1") {
          group_ok = shape.is_group() && shape.group_path().empty() &&
                     shape.width_twips() > 0 && shape.height_twips() > 0;
          group_z = shape.z_order();
        }
        if (shape.name() == "GShape1" || shape.name() == "GShape2") {
          std::string text;
          for (const officev1::TextRun& text_run : shape.runs()) {
            text += text_run.text();
          }
          child_texts.insert(text);
          child_paths.push_back(shape.group_path());
          children_ok = children_ok && !shape.is_group() &&
                        shape.has_position() && shape.width_twips() > 0;
        }
        break;
      }
      case officev1::StreamPagesResponse::kFootnote: {
        const officev1::Footnote& note = event.footnote();
        std::string text;
        for (const officev1::TextRun& text_run : note.runs()) {
          text += text_run.text();
        }
        footnote_ok = !note.endnote() && note.label() == "1" &&
                      note.page_index() == 0 && text == "Footnote text." &&
                      (note.runs().empty() || note.runs(0).char_offset() == -1);

        break;
      }
      case officev1::StreamPagesResponse::kHeaderFooter: {
        const officev1::HeaderFooter& header = event.header_footer();
        header_ok = !header.footer() && header.page_style() == "Standard" &&
                    header.paragraphs_size() == 1 &&
                    !header.paragraphs(0).runs().empty() &&
                    header.paragraphs(0).runs(0).text() == "Header text" &&
                    header.paragraphs(0).runs(0).char_offset() == -1;
        break;
      }
      case officev1::StreamPagesResponse::kPageStyle: {
        const officev1::PageStyleInfo& style = event.page_style();
        page_style_ok = style.name() == "Standard" &&
                        style.width_twips() > 10000 &&
                        style.height_twips() > style.width_twips() &&
                        style.margin_left_twips() > 1000 && style.columns() == 1;
        break;
      }
      case officev1::StreamPagesResponse::kTable: {
        tables++;
        const officev1::TableData& table = event.table();
        bool cells_ok = table.cells_size() == 4;
        for (const officev1::TableCellData& cell : table.cells()) {
          if (cell.name() == "B2") {
            cells_ok = cells_ok && cell.row() == 1 && cell.column() == 1 &&
                       cell.text() == "B2v";
          }
        }
        table_ok = table.rows() == 2 && table.columns() == 2 && cells_ok &&
                   table.page_index() == 0 && table.start().y() > 0;
        break;
      }
      case officev1::StreamPagesResponse::kEmbeddedImage: {
        images++;
        const officev1::EmbeddedImage& image = event.embedded_image();
        const std::string& data = image.data();
        image_ok = data.size() > 8 && data[1] == 'P' && data[2] == 'N' &&
                   data[3] == 'G' && image.width_twips() > 0;
        break;
      }
      default:
        break;
    }
  }
  require(pages >= 1, "typed fodt painted a page");
  require(metadata == 1, "one metadata event");
  require(saw_heading, "heading paragraph with outline level and layout data");
  require(saw_bold_run, "bold run detected via numeric weight");
  require(tables == 1 && table_ok, "2x2 table with named, addressed cells");
  require(images == 1 && image_ok, "embedded PNG extracted with layout size");
  require(footnote_ok, "footnote with label, page, and out-of-body offsets");
  require(header_ok, "header content for the Standard page style");
  require(page_style_ok, "page geometry with margins and column count");
  require(frame1_ok, "text frame with chain, geometry, and styled runs");
  require(frame2_ok, "chained frame carries its back link");
  require(shape_ok, "text-bearing shape with runs and geometry");
  require(group_ok, "group container emitted as its own Shape event");
  require(child_paths.size() == 2 && children_ok,
          "both grouped shapes surface with position and text");
  for (const std::string& path : child_paths) {
    require(path == std::to_string(group_z),
            "grouped shapes name their container through group_path");
  }
  require(child_texts.count("grouped alpha") == 1 &&
              child_texts.count("grouped beta") == 1,
          "grouped shape text is captured");
  require(!frame_leaked_into_shapes, "frames are not double-counted as shapes");
  require(!out_of_body_text_in_paragraphs,
          "frame and shape text stays out of body paragraphs");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "typed last event parses");
  require(last.has_status(), "typed stream ends with status");
  require(last.status().warnings().empty(),
          "typed extraction produced no warnings");
}

// A flat ODS with two sheets: a data sheet exercising a merged header, a
// numeric cell, a currency-formatted cell, a formula, a cell comment, and
// text (plain and formula-made) under date and boolean formats, plus a
// hidden second sheet. Flat XML keeps the fixture diskless and
// reviewable.
const char kTypedFods[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:number="urn:oasis:names:tc:opendocument:xmlns:datastyle:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:of="urn:oasis:names:tc:opendocument:xmlns:of:1.2"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:automatic-styles>
  <number:currency-style style:name="N107">
   <number:currency-symbol number:language="en" number:country="US">$</number:currency-symbol>
   <number:number number:decimal-places="2" number:min-integer-digits="1"/>
  </number:currency-style>
  <style:style style:name="ce1" style:family="table-cell" style:data-style-name="N107"/>
  <number:date-style style:name="N84">
   <number:year number:style="long"/><number:text>-</number:text><number:month number:style="long"/><number:text>-</number:text><number:day number:style="long"/>
  </number:date-style>
  <style:style style:name="ce2" style:family="table-cell" style:data-style-name="N84"/>
  <number:boolean-style style:name="N99"><number:boolean/></number:boolean-style>
  <style:style style:name="ce3" style:family="table-cell" style:data-style-name="N99"/>
  <style:style style:name="ta2" style:family="table">
   <style:table-properties table:display="false"/>
  </style:style>
 </office:automatic-styles>
 <office:body><office:spreadsheet>
  <table:table table:name="Data">
   <table:table-row>
    <table:table-cell table:number-columns-spanned="2" office:value-type="string"><text:p>Name</text:p></table:table-cell>
    <table:covered-table-cell/>
    <table:table-cell office:value-type="string"><text:p>Price</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell office:value-type="string"><office:annotation><dc:creator>Kris</dc:creator><text:p>Check stock</text:p></office:annotation><text:p>Widget</text:p></table:table-cell>
    <table:table-cell office:value-type="float" office:value="42"><text:p>42</text:p></table:table-cell>
    <table:table-cell table:style-name="ce1" office:value-type="currency" office:currency="USD" office:value="9.99"><text:p>$9.99</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell table:style-name="ce3" office:value-type="string"><text:p>Flag</text:p></table:table-cell>
    <table:table-cell table:style-name="ce2" table:formula="of:=&quot;x&quot;&amp;&quot;y&quot;" office:value-type="string" office:string-value="xy"><text:p>xy</text:p></table:table-cell>
    <table:table-cell table:formula="of:=[.B2]*[.C2]" office:value-type="float" office:value="419.58"><text:p>419.58</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell table:style-name="ce2" office:value-type="date" office:date-value="2023-03-15"><text:p>2023-03-15</text:p></table:table-cell>
    <table:table-cell table:style-name="ce3" office:value-type="boolean" office:boolean-value="true"><text:p>TRUE</text:p></table:table-cell>
    <table:table-cell table:style-name="ce2" office:value-type="string"><text:p>Date</text:p></table:table-cell>
   </table:table-row>
  </table:table>
  <table:table table:name="Hidden" table:style-name="ta2">
   <table:table-row>
    <table:table-cell office:value-type="string"><text:p>secret</text:p></table:table-cell>
   </table:table-row>
  </table:table>
  <table:named-expressions>
   <table:named-range table:name="Prices" table:base-cell-address="$Data.$A$1" table:cell-range-address="$Data.$C$2:$C$3"/>
  </table:named-expressions>
  <table:database-ranges>
   <table:database-range table:name="DBData" table:target-range-address="Data.A1:Data.C3" table:contains-header="true" table:display-filter-buttons="true"/>
  </table:database-ranges>
 </office:spreadsheet></office:body>
</office:document>
)";

// A flat ODS whose first sheet carries a bar chart drawn from A1:B3 of
// that sheet. Calc reports the chart twice, once as a sheet chart with its
// source ranges and once as a draw-page OLE object with its typed data.
const char kSheetChartFods[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:body><office:spreadsheet>
  <table:table table:name="Data">
   <table:shapes>
    <draw:frame draw:name="Sales chart" svg:x="5cm" svg:y="1cm" svg:width="8cm" svg:height="5cm">
     <draw:object draw:notify-on-update-of-ranges="Data.A1:Data.B3">
      <office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.chart"><office:body><office:chart>
       <chart:chart chart:class="chart:bar">
        <chart:plot-area table:cell-range-address="Data.A1:Data.B3" chart:data-source-has-labels="both">
         <chart:axis chart:dimension="x" chart:name="primary-x"><chart:categories table:cell-range-address="Data.A2:Data.A3"/></chart:axis>
         <chart:axis chart:dimension="y" chart:name="primary-y"/>
         <chart:series chart:values-cell-range-address="Data.B2:Data.B3" chart:label-cell-address="Data.B1"/>
        </chart:plot-area>
       </chart:chart>
      </office:chart></office:body></office:document>
     </draw:object>
    </draw:frame>
   </table:shapes>
   <table:table-row>
    <table:table-cell office:value-type="string"><text:p>Quarter</text:p></table:table-cell>
    <table:table-cell office:value-type="string"><text:p>Sales</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell office:value-type="string"><text:p>Q1</text:p></table:table-cell>
    <table:table-cell office:value-type="float" office:value="10"><text:p>10</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell office:value-type="string"><text:p>Q2</text:p></table:table-cell>
    <table:table-cell office:value-type="float" office:value="20"><text:p>20</text:p></table:table-cell>
   </table:table-row>
  </table:table>
 </office:spreadsheet></office:body>
</office:document>
)";

// A chart on a sheet is one chart, so the folded Document holds one chart
// picture carrying both where its data came from (ChartMeta) and the data
// itself (the typed chart annotations), not two unlinked pictures.
void verify_sheet_chart_is_one_picture() {
  namespace docv1 = ai::pipestream::document::v1;
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fods", kSheetChartFods, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "sheet chart fods renders ok: " + outcome.detail);
  grlibre::DoclingMapper mapper;
  int sheet_charts = 0;
  int chart_objects = 0;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "sheet chart event parses");
    if (event.has_sheet_chart()) sheet_charts++;
    if (event.has_embedded_object()
        && event.embedded_object().kind()
               == officev1::EMBEDDED_OBJECT_KIND_CHART) {
      chart_objects++;
      // The sheet's chart list names a chart by its storage name, not by
      // the shape name the user sees, so the object reports both.
      require(event.embedded_object().name() == "Sales chart"
                  && !event.embedded_object().persist_name().empty(),
              "the chart object carries its shape and storage names");
    }
    mapper.consume(event);
  }
  require(sheet_charts == 1 && chart_objects == 1,
          "the worker reports the sheet chart and its OLE object, got "
              + std::to_string(sheet_charts) + " and "
              + std::to_string(chart_objects));
  const auto& document = mapper.document();
  std::vector<const docv1::PictureItem*> charts;
  for (const docv1::PictureItem& picture : document.pictures()) {
    if (picture.label() == docv1::DOC_ITEM_LABEL_CHART) {
      charts.push_back(&picture);
    }
  }
  require(charts.size() == 1,
          "one sheet chart folds into one chart picture, got "
              + std::to_string(charts.size()));
  const docv1::PictureItem& chart = *charts.front();
  require(chart.chart().sources_size() == 1
              && chart.chart().sources(0).start().sheet() == "Data"
              && chart.chart().sources(0).end().row() == 2
              && chart.chart().sources(0).end().col() == 1,
          "the chart picture names its source range");
  bool has_bars = false;
  bool has_tabular = false;
  for (const auto& annotation : chart.annotations()) {
    if (annotation.has_bar_chart()) {
      has_bars = true;
      require(annotation.bar_chart().series_name() == "Sales",
              "the bar annotation names its series, got '"
                  + annotation.bar_chart().series_name() + "'");
    }
    if (annotation.has_tabular_chart()) has_tabular = true;
  }
  require(has_bars && has_tabular,
          "the same chart picture carries the typed chart data");
  require(chart.shape().name() == "Sales chart",
          "the chart picture keeps the chart's shape name");
  const docv1::GroupItem* sheet = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_SHEET && group.name() == "Data") {
      sheet = &group;
    }
  }
  require(sheet != nullptr && chart.parent().ref() == sheet->self_ref(),
          "the chart picture hangs under its sheet");
  int links = 0;
  for (const auto& child : sheet->children()) {
    if (child.ref() == chart.self_ref()) links++;
  }
  for (const auto& child : document.body().children()) {
    if (child.ref() == chart.self_ref()) links++;
  }
  require(links == 1, "the chart picture is linked exactly once");
}

// A flat ODS whose only data sits at M50:N51.
const char kOffsetFods[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:body><office:spreadsheet>
  <table:table table:name="Offset">
   <table:table-row table:number-rows-repeated="49"><table:table-cell table:number-columns-repeated="14"/></table:table-row>
   <table:table-row>
    <table:table-cell table:number-columns-repeated="12"/>
    <table:table-cell office:value-type="string"><text:p>first</text:p></table:table-cell>
    <table:table-cell/>
   </table:table-row>
   <table:table-row>
    <table:table-cell table:number-columns-repeated="13"/>
    <table:table-cell office:value-type="float" office:value="7"><text:p>7</text:p></table:table-cell>
   </table:table-row>
  </table:table>
 </office:spreadsheet></office:body>
</office:document>
)";

// The sheet's table holds its used range only, and its origin says the
// range starts at M50, so the grid is not 51 rows of mostly nothing.
void verify_sheet_table_starts_at_used_range() {
  namespace docv1 = ai::pipestream::document::v1;
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fods", kOffsetFods, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "offset fods renders ok: " + outcome.detail);
  grlibre::DoclingMapper mapper;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "offset event parses");
    if (event.has_sheet()) {
      require(event.sheet().used_start_row() == 49
                  && event.sheet().used_start_column() == 12,
              "the worker reports the used range starting at M50, got row "
                  + std::to_string(event.sheet().used_start_row())
                  + " col "
                  + std::to_string(event.sheet().used_start_column()));
    }
    mapper.consume(event);
  }
  const auto& document = mapper.document();
  require(document.tables_size() == 1, "one table for the sheet");
  const docv1::TableData& data = document.tables(0).data();
  require(data.num_rows() == 2 && data.num_cols() == 2,
          "the table covers M50:N51 only, got "
              + std::to_string(data.num_rows()) + " by "
              + std::to_string(data.num_cols()));
  require(data.has_origin() && data.origin().row() == 49
              && data.origin().col() == 12,
          "the table's origin is M50");
  bool first_ok = false;
  bool last_ok = false;
  for (const docv1::TableCell& cell : data.table_cells()) {
    if (cell.text() == "first") {
      first_ok = cell.start_row_offset_idx() == 0
          && cell.start_col_offset_idx() == 0;
    }
    if (cell.text() == "7") {
      last_ok = cell.start_row_offset_idx() == 1
          && cell.start_col_offset_idx() == 1 && cell.value().number() == 7.0;
    }
  }
  require(first_ok && last_ok, "cells sit at grid positions from the origin");
}

std::map<int, int> run_selection(const std::string& extension,
                                 const std::string& document,
                                 const std::string& parts_token,
                                 const std::string& what);

void verify_typed_spreadsheet() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fods", kTypedFods, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "typed fods renders ok: " + outcome.detail);
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "fods info parses");
  require(first.document_info().document_type() == "spreadsheet",
          "fods is a spreadsheet");
  std::vector<officev1::Sheet> sheets;
  std::vector<officev1::SheetRow> rows;
  std::vector<officev1::SheetCellComment> comments;
  std::vector<officev1::SheetDatabaseRange> database_ranges;
  bool named_range_ok = true;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "fods event parses");
    if (event.has_sheet_named_range()) {
      const officev1::SheetNamedRange& range = event.sheet_named_range();
      named_range_ok = range.has_range() && range.sheet_index() >= 0;
    }
    if (event.has_sheet()) sheets.push_back(event.sheet());
    if (event.has_sheet_row()) rows.push_back(event.sheet_row());
    if (event.has_sheet_cell_comment()) {
      comments.push_back(event.sheet_cell_comment());
    }
    if (event.has_sheet_database_range()) {
      database_ranges.push_back(event.sheet_database_range());
    }
  }
  require(sheets.size() == 2, "two sheet headers");
  require(sheets[0].index() == 0 && sheets[0].name() == "Data" &&
              sheets[0].visible(),
          "data sheet header with name and visibility");
  require(sheets[1].index() == 1 && sheets[1].name() == "Hidden" &&
              !sheets[1].visible(),
          "hidden sheet detected at index 1");
  require(sheets[0].used_end_row() == 3 && sheets[0].used_end_column() == 2,
          "used bounds cover A1:C4");
  require(sheets[0].column_widths_twips_size() == 3
              && sheets[0].column_widths_twips(0) > 0,
          "the sheet reports a width for every used column");
  bool merge_ok = false;
  bool value_ok = false;
  bool currency_ok = false;
  bool formula_ok = false;
  bool text_formula_ok = false;
  bool value_cells_unmarked = true;
  bool covered_cell_absent = true;
  bool date_ok = false;
  bool boolean_ok = false;
  int formatted_text_cells = 0;
  bool formatted_text_untyped = true;
  for (const officev1::SheetRow& row : rows) {
    require(row.sheet_index() != 0 || row.row() <= 3,
            "rows stay inside the used bounds");
    for (const officev1::SheetCell& cell : row.cells()) {
      if (row.sheet_index() == 0 && row.row() == 0 && cell.column() == 0) {
        merge_ok = cell.merged_columns() == 2 && cell.merged_rows() == 1 &&
                   cell.type() == officev1::SHEET_CELL_TYPE_TEXT &&
                   cell.display() == "Name";
      }
      if (row.sheet_index() == 0 && row.row() == 0 && cell.column() == 1) {
        covered_cell_absent = false;
      }
      if (row.sheet_index() == 0 && row.row() == 1 && cell.column() == 1) {
        value_ok = cell.type() == officev1::SHEET_CELL_TYPE_VALUE &&
                   cell.number() == 42.0;
      }
      if (row.sheet_index() == 0 && row.row() == 3 && cell.column() == 0) {
        // 2023-03-15, resolved against the document's own null date.
        date_ok = cell.is_datetime() && cell.datetime().year() == 2023 &&
                  cell.datetime().month() == 3 && cell.datetime().day() == 15;
      }
      if (row.sheet_index() == 0 && row.row() == 3 && cell.column() == 1) {
        boolean_ok = cell.is_boolean() && cell.number() == 1.0;
      }
      const bool formatted_text =
          row.sheet_index() == 0
          && ((row.row() == 2 && cell.column() <= 1)
              || (row.row() == 3 && cell.column() == 2));
      if (formatted_text) {
        // Text keeps the column's format code but never borrows a date or
        // a flag from it: its value is no serial.
        formatted_text_cells++;
        // The formula-made text says its result is text.
        if (cell.type() == officev1::SHEET_CELL_TYPE_FORMULA) {
          text_formula_ok =
              cell.formula_result() == officev1::SHEET_CELL_TYPE_TEXT;
        } else {
          value_cells_unmarked =
              value_cells_unmarked
              && cell.formula_result() == officev1::SHEET_CELL_TYPE_UNSPECIFIED;
        }
        formatted_text_untyped = formatted_text_untyped && !cell.is_datetime()
                                 && !cell.is_boolean()
                                 && !cell.has_datetime()
                                 && !cell.number_format_string().empty();
      }
      if (row.sheet_index() == 0 && row.row() == 1 && cell.column() == 2) {
        currency_ok = cell.type() == officev1::SHEET_CELL_TYPE_VALUE &&
                      cell.number() == 9.99 && cell.number_format() != 0 &&
                      !cell.number_format_string().empty();
      }
      if (row.sheet_index() == 0 && row.row() == 2 && cell.column() == 2) {
        formula_ok = cell.type() == officev1::SHEET_CELL_TYPE_FORMULA &&
                     !cell.formula().empty() &&
                     cell.formula_result() == officev1::SHEET_CELL_TYPE_VALUE &&
                     cell.number() > 419.57 && cell.number() < 419.59;
      }
    }
  }
  require(merge_ok, "merge anchor carries its span");
  require(covered_cell_absent, "covered merge cells are absent");
  require(value_ok, "numeric cell keeps its number");
  require(currency_ok, "currency cell carries its number format code");
  require(date_ok, "a date cell resolves its serial against the null date");
  require(named_range_ok,
          "a named range resolves to the cells it refers to");
  require(boolean_ok, "a logical cell is marked boolean, not just numeric");
  require(formatted_text_cells == 3 && formatted_text_untyped,
          "text under a date or boolean format is neither a date nor a flag");
  require(formula_ok,
          "formula cell keeps formula, computed number, and says the result "
          "is a number");
  require(text_formula_ok, "a formula that yields text says so");
  require(value_cells_unmarked, "cells that are not formulas state no result");
  require(comments.size() == 1 && comments[0].sheet_index() == 0 &&
              comments[0].row() == 1 && comments[0].column() == 0 &&
              comments[0].author() == "Kris" &&
              comments[0].text() == "Check stock",
          "cell comment with author, position, and text");
  require(database_ranges.size() == 1, "one database range event");
  require(database_ranges[0].name() == "DBData" &&
              database_ranges[0].sheet_index() == 0 &&
              database_ranges[0].range().start_row() == 0 &&
              database_ranges[0].range().start_column() == 0 &&
              database_ranges[0].range().end_row() == 2 &&
              database_ranges[0].range().end_column() == 2,
          "database range covers Data.A1:C3 by name");
  require(database_ranges[0].contains_header() &&
              database_ranges[0].auto_filter() &&
              !database_ranges[0].totals_row(),
          "database range keeps header and filter flags");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "fods last event parses");
  require(last.has_status(), "fods stream ends with status");
  require(last.status().state() == officev1::RenderStatus::STATE_OK,
          "fods status ok");
  require(last.status().warnings().empty(),
          "fods extraction produced no warnings");

  // Born gated: SHEETS only emits the sheet family and nothing else.
  std::map<int, int> counts =
      run_selection("fods", kTypedFods, "10", "sheets-only");
  require(counts[officev1::StreamPagesResponse::kSheet] == 2,
          "sheets-only emits sheet headers");
  require(counts[officev1::StreamPagesResponse::kSheetRow] > 0,
          "sheets-only emits rows");
  require(counts[officev1::StreamPagesResponse::kPageImage] == 0 &&
              counts[officev1::StreamPagesResponse::kMetadata] == 0,
          "sheets-only emits no pages or metadata");
}

// A flat ODG with, on one page: a rectangle with text, an ellipse, a text
// box with a bold span, a line, a group of two shapes, and an embedded 1x1
// PNG. Flat XML keeps the fixture diskless and reviewable.
const char kDrawFodg[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.graphics">
 <office:automatic-styles>
  <style:style style:name="B1" style:family="text">
   <style:text-properties fo:font-weight="bold"/>
  </style:style>
  <style:page-layout style:name="PM0">
   <style:page-layout-properties fo:page-width="21cm" fo:page-height="29.7cm"
    fo:margin-top="1cm" fo:margin-bottom="1cm" fo:margin-left="1cm" fo:margin-right="1cm"/>
  </style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Default" style:page-layout-name="PM0"/>
 </office:master-styles>
 <office:body><office:drawing>
  <draw:page draw:name="page1" draw:master-page-name="Default">
   <draw:rect draw:name="Rect1" svg:x="1cm" svg:y="1cm" svg:width="4cm" svg:height="2cm">
    <text:p>Rect text</text:p>
   </draw:rect>
   <draw:ellipse draw:name="Ell1" svg:x="6cm" svg:y="1cm" svg:width="3cm" svg:height="3cm"/>
   <draw:frame draw:name="Text1" svg:x="1cm" svg:y="5cm" svg:width="5cm" svg:height="2cm">
    <draw:text-box><text:p>Plain <text:span text:style-name="B1">bold</text:span></text:p></draw:text-box>
   </draw:frame>
   <draw:line draw:name="Line1" svg:x1="1cm" svg:y1="8cm" svg:x2="8cm" svg:y2="9cm"/>
   <draw:g draw:name="Group1">
    <draw:rect draw:name="GRect" svg:x="10cm" svg:y="1cm" svg:width="2cm" svg:height="1cm"/>
    <draw:ellipse draw:name="GEll" svg:x="10cm" svg:y="3cm" svg:width="2cm" svg:height="1cm"/>
   </draw:g>
   <draw:frame draw:name="Img1" svg:x="10cm" svg:y="6cm" svg:width="1cm" svg:height="1cm">
    <draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image>
   </draw:frame>
  </draw:page>
 </office:drawing></office:body>
</office:document>
)";

void verify_draw_shapes() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodg", kDrawFodg, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "draw fodg renders ok: " + outcome.detail);
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "draw info parses");
  require(first.document_info().document_type() == "drawing",
          "fodg is a drawing document");
  std::vector<officev1::DrawingShape> shapes;
  int metadata = 0;
  bool image_ok = false;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "draw event parses");
    if (event.has_metadata()) metadata++;
    if (event.has_drawing_shape()) shapes.push_back(event.drawing_shape());
    if (event.has_embedded_image()) {
      const officev1::EmbeddedImage& image = event.embedded_image();
      const std::string& data = image.data();
      image_ok = !image.mime_type().empty() && data.size() > 8 &&
                 data[1] == 'P' && data[2] == 'N' && data[3] == 'G' &&
                 image.page_index() == 0 && image.width_twips() > 0;
    }
  }
  require(metadata == 1, "one draw metadata event");
  // Six top-level shapes, one of them a group node with two children.
  require(shapes.size() == 8, "eight drawing shapes, got " +
                                  std::to_string(shapes.size()));
  int group_index = -1;
  std::vector<int> top_level_orders;
  for (const officev1::DrawingShape& shape : shapes) {
    require(shape.page_index() == 0, "shape on page 0");
    if (shape.group_path().empty()) {
      top_level_orders.push_back(shape.z_order());
      if (shape.is_group()) {
        require(shape.shape_type() == "com.sun.star.drawing.GroupShape",
                "group node has the group shape type");
        require(shape.name() == "Group1", "group node keeps its name");
        group_index = shape.z_order();
      }
    }
  }
  require(group_index >= 0, "group node emitted");
  require(top_level_orders == std::vector<int>({0, 1, 2, 3, 4, 5}),
          "top-level z order contiguous in paint order");
  std::vector<int> child_orders;
  for (const officev1::DrawingShape& shape : shapes) {
    if (shape.group_path() == std::to_string(group_index)) {
      child_orders.push_back(shape.z_order());
      require(!shape.is_group(), "group children are leaves");
    } else {
      require(shape.group_path().empty(), "no unexpected nesting");
    }
  }
  require(child_orders == std::vector<int>({0, 1}),
          "two group children with restarted z order");
  bool rect_ok = false;
  bool ellipse_ok = false;
  bool text_ok = false;
  bool line_ok = false;
  bool graphic_ok = false;
  for (const officev1::DrawingShape& shape : shapes) {
    if (shape.name() == "Rect1") {
      std::string text;
      for (const officev1::TextRun& text_run : shape.runs()) text += text_run.text();
      rect_ok = shape.shape_type() == "com.sun.star.drawing.RectangleShape" &&
                shape.has_text() && text == "Rect text" &&
                shape.position().x() > 0 && shape.position().y() > 0 &&
                shape.width_twips() > 0 && shape.height_twips() > 0;
    }
    if (shape.name() == "Ell1") {
      ellipse_ok = shape.shape_type() == "com.sun.star.drawing.EllipseShape" &&
                   shape.width_twips() > 0 && shape.height_twips() > 0;
    }
    if (shape.name() == "Text1") {
      bool bold_run = false;
      for (const officev1::TextRun& text_run : shape.runs()) {
        require(text_run.char_offset() == -1,
                "shape runs are outside the annotation space");
        if (text_run.text() == "bold" && text_run.weight() >= 150.0f) {
          bold_run = true;
        }
      }
      text_ok = shape.shape_type() == "com.sun.star.drawing.TextShape" &&
                shape.has_text() && bold_run;
    }
    if (shape.name() == "Line1") {
      line_ok = shape.shape_type() == "com.sun.star.drawing.LineShape";
    }
    if (shape.name() == "Img1") {
      graphic_ok =
          shape.shape_type() == "com.sun.star.drawing.GraphicObjectShape";
    }
  }
  require(rect_ok, "rectangle with text, geometry, and shape type");
  require(ellipse_ok, "ellipse with geometry");
  require(text_ok, "text box with a bold run and out-of-body offsets");
  require(line_ok, "line shape emitted");
  require(graphic_ok, "graphic object shape emitted");
  require(image_ok, "image shape bytes extracted with page index and size");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "draw last event parses");
  require(last.has_status(), "draw stream ends with status");
  require(last.status().state() == officev1::RenderStatus::STATE_OK,
          "draw status ok");
  require(last.status().warnings().empty(),
          "draw extraction produced no warnings");
}

// A flat ODP with three slides: a title slide (title + subtitle
// placeholders), a content slide (title, two-depth outline, and an embedded
// 1x1 PNG), and a slide carrying speaker notes. Flat XML keeps the fixture
// diskless and reviewable.
const char kTypedFodp[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 xmlns:presentation="urn:oasis:names:tc:opendocument:xmlns:presentation:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.presentation">
 <office:automatic-styles>
  <style:page-layout style:name="PM0">
   <style:page-layout-properties fo:page-width="28cm" fo:page-height="21cm"
    fo:margin-top="0cm" fo:margin-bottom="0cm" fo:margin-left="0cm" fo:margin-right="0cm"/>
  </style:page-layout>
  <style:style style:name="pr1" style:family="presentation"/>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Default" style:page-layout-name="PM0"/>
 </office:master-styles>
 <office:body><office:presentation>
  <draw:page draw:name="TitleSlide" draw:master-page-name="Default">
   <draw:frame presentation:style-name="pr1" presentation:class="title" presentation:placeholder="false" svg:x="2cm" svg:y="2cm" svg:width="20cm" svg:height="3cm">
    <draw:text-box><text:p>Deck Title</text:p></draw:text-box>
   </draw:frame>
   <draw:frame presentation:style-name="pr1" presentation:class="subtitle" presentation:placeholder="false" svg:x="2cm" svg:y="6cm" svg:width="20cm" svg:height="3cm">
    <draw:text-box><text:p>Deck subtitle</text:p></draw:text-box>
   </draw:frame>
  </draw:page>
  <draw:page draw:name="ContentSlide" draw:master-page-name="Default">
   <draw:frame presentation:style-name="pr1" presentation:class="title" presentation:placeholder="false" svg:x="2cm" svg:y="1cm" svg:width="20cm" svg:height="2cm">
    <draw:text-box><text:p>Agenda</text:p></draw:text-box>
   </draw:frame>
   <draw:frame presentation:style-name="pr1" presentation:class="outline" presentation:placeholder="false" svg:x="2cm" svg:y="4cm" svg:width="18cm" svg:height="10cm">
    <draw:text-box>
     <text:list><text:list-item><text:p>First point</text:p>
      <text:list><text:list-item><text:p>Nested detail</text:p></text:list-item></text:list>
     </text:list-item></text:list>
    </draw:text-box>
   </draw:frame>
   <draw:frame draw:name="Tbl1" svg:x="2cm" svg:y="15cm" svg:width="18cm" svg:height="4cm">
    <table:table>
     <table:table-column table:number-columns-repeated="2"/>
     <table:table-row>
      <table:table-cell><text:p>Quarter</text:p></table:table-cell>
      <table:table-cell><text:p>Revenue</text:p></table:table-cell>
     </table:table-row>
     <table:table-row>
      <table:table-cell><text:p>Q1</text:p></table:table-cell>
      <table:table-cell><text:p>1200</text:p></table:table-cell>
     </table:table-row>
    </table:table>
   </draw:frame>
   <draw:frame draw:name="Pic1" svg:x="24cm" svg:y="4cm" svg:width="1cm" svg:height="1cm">
    <draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image>
    <svg:title>Slide picture</svg:title>
    <svg:desc>A one pixel placeholder</svg:desc>
   </draw:frame>
  </draw:page>
  <draw:page draw:name="NotesSlide" draw:master-page-name="Default">
   <draw:frame presentation:style-name="pr1" presentation:class="title" presentation:placeholder="false" svg:x="2cm" svg:y="1cm" svg:width="20cm" svg:height="2cm">
    <draw:text-box><text:p>Wrap up</text:p></draw:text-box>
   </draw:frame>
   <presentation:notes>
    <draw:frame presentation:style-name="pr1" presentation:class="notes" presentation:placeholder="false" svg:x="2cm" svg:y="12cm" svg:width="16cm" svg:height="8cm">
     <draw:text-box><text:p>Remember the demo.</text:p></draw:text-box>
    </draw:frame>
   </presentation:notes>
  </draw:page>
 </office:presentation></office:body>
</office:document>
)";

std::map<int, int> run_selection(const std::string& extension,
                                 const std::string& document,
                                 const std::string& parts_token,
                                 const std::string& what);

void verify_typed_presentation() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodp", kTypedFodp, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "typed fodp renders ok: " + outcome.detail);
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "fodp info parses");
  require(first.document_info().document_type() == "presentation",
          "fodp is a presentation");
  require(first.document_info().page_count() == 3, "three slides painted");
  std::vector<officev1::Slide> slides;
  std::vector<officev1::SlideShape> shapes;
  std::vector<officev1::EmbeddedImage> images;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "fodp event parses");
    if (event.has_slide()) slides.push_back(event.slide());
    if (event.has_slide_shape()) shapes.push_back(event.slide_shape());
    if (event.has_embedded_image()) images.push_back(event.embedded_image());
  }
  // A deck's pictures and tables were invisible before: the picture never
  // got bytes and the table's content lived behind an interface the text
  // walk does not reach.
  require(images.size() == 1 && !images[0].data().empty()
              && images[0].page_index() == 1,
          "a slide picture arrives with its bytes on its own slide");
  require(images[0].description() == "A one pixel placeholder"
              && images[0].title() == "Slide picture",
          "a slide picture reports its alt text");
  bool slide_table_ok = false;
  for (const officev1::SlideShape& shape : shapes) {
    if (!shape.has_table()) continue;
    const officev1::TableData& table = shape.table();
    if (table.rows() != 2 || table.columns() != 2) continue;
    for (const officev1::TableCellData& cell : table.cells()) {
      if (cell.name() == "B2" && cell.text() == "1200") slide_table_ok = true;
    }
  }
  require(slide_table_ok, "a slide table shape carries its cell grid");
  require(slides.size() == 3, "one Slide header per slide");
  for (int i = 0; i < 3; i++) {
    require(slides[i].index() == i, "slide indexes are in slide order");
    require(!slides[i].name().empty(), "slide keeps its name");
    require(!slides[i].master_page_name().empty(),
            "slide resolves its master page");
  }
  bool title_ok = false;
  bool subtitle_ok = false;
  bool outline_ok = false;
  bool graphic_ok = false;
  bool notes_ok = false;
  for (const officev1::SlideShape& shape : shapes) {
    if (!shape.notes()) {
      require(shape.width_twips() > 0 && shape.height_twips() > 0,
              "slide shape has real geometry");
    }
    if (shape.slide_index() == 0 &&
        shape.placeholder_role() == officev1::PLACEHOLDER_ROLE_TITLE) {
      std::string text;
      for (const officev1::SlideTextParagraph& para : shape.paragraphs()) {
        for (const officev1::TextRun& text_run : para.runs()) {
          text += text_run.text();
          require(text_run.char_offset() == -1,
                  "slide runs are outside the annotation space");
        }
      }
      title_ok = shape.is_placeholder() && text == "Deck Title";
    }
    if (shape.slide_index() == 0 &&
        shape.placeholder_role() == officev1::PLACEHOLDER_ROLE_SUBTITLE) {
      subtitle_ok = shape.is_placeholder();
    }
    if (shape.slide_index() == 1 &&
        shape.placeholder_role() == officev1::PLACEHOLDER_ROLE_OUTLINE) {
      outline_ok = shape.paragraphs_size() == 2 &&
                   shape.paragraphs(0).outline_depth() == 0 &&
                   shape.paragraphs(1).outline_depth() == 1 &&
                   !shape.paragraphs(0).runs().empty() &&
                   shape.paragraphs(0).runs(0).text() == "First point" &&
                   !shape.paragraphs(1).runs().empty() &&
                   shape.paragraphs(1).runs(0).text() == "Nested detail";
    }
    if (shape.slide_index() == 1 &&
        shape.shape_type() == "com.sun.star.drawing.GraphicObjectShape") {
      // Header only: image bytes for slide shapes belong to the
      // embedded-objects work.
      graphic_ok = shape.width_twips() > 0;
    }
    if (shape.notes()) {
      std::string text;
      for (const officev1::SlideTextParagraph& para : shape.paragraphs()) {
        for (const officev1::TextRun& text_run : para.runs()) {
          text += text_run.text();
        }
      }
      notes_ok = shape.slide_index() == 2 &&
                 shape.placeholder_role() == officev1::PLACEHOLDER_ROLE_NOTES &&
                 text == "Remember the demo.";
    }
  }
  require(title_ok, "title placeholder with role and text");
  require(subtitle_ok, "subtitle placeholder with role");
  require(outline_ok, "outline placeholder keeps outline depths");
  require(graphic_ok, "graphic shape header emitted with geometry");
  require(notes_ok, "speaker notes extracted from the notes page");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "fodp last event parses");
  require(last.has_status(), "fodp stream ends with status");
  require(last.status().state() == officev1::RenderStatus::STATE_OK,
          "fodp status ok");
  require(last.status().warnings().empty(),
          "fodp extraction produced no warnings");

  // Born gated: SLIDES only emits slide events and nothing else.
  std::map<int, int> counts =
      run_selection("fodp", kTypedFodp, "11", "slides-only");
  require(counts[officev1::StreamPagesResponse::kSlide] == 3,
          "slides-only emits slide headers");
  require(counts[officev1::StreamPagesResponse::kSlideShape] > 0,
          "slides-only emits slide shapes");
  require(counts[officev1::StreamPagesResponse::kPageImage] == 0 &&
              counts[officev1::StreamPagesResponse::kMetadata] == 0,
          "slides-only emits no pages or metadata");
}

// Counts events by case for one selection run and checks the envelope:
// DocumentInfo first, RenderStatus STATE_OK last, no warnings.
std::map<int, int> run_selection(const std::string& extension,
                                 const std::string& document,
                                 const std::string& parts_token,
                                 const std::string& what) {
  std::vector<std::string> payloads;
  auto outcome = run_with_parts("pages", extension, document, parts_token,
                                &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          what + " renders ok: " + outcome.detail);
  std::map<int, int> counts;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), what + " event parses");
    counts[event.event_case()]++;
  }
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), what + " first parses");
  require(first.has_document_info(), what + " starts with DocumentInfo");
  require(first.document_info().page_count() >= 1,
          what + " keeps a page count");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), what + " last parses");
  require(last.has_status(), what + " ends with RenderStatus");
  require(last.status().state() == officev1::RenderStatus::STATE_OK,
          what + " status ok");
  require(last.status().warnings().empty(), what + " produced no warnings");
  return counts;
}

// A flat ODT whose stored category is the user-defined property the office
// core files an OOXML cp:category under, beside an ordinary custom property
// and a description.
constexpr char kCategoryFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:meta="urn:oasis:names:tc:opendocument:xmlns:meta:1.0"
 office:version="1.3"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:meta>
  <dc:title>Quarterly board pack</dc:title>
  <dc:description>Board pack, final</dc:description>
  <meta:user-defined meta:name="OOXMLCorePropertyCategory">Board papers</meta:user-defined>
  <meta:user-defined meta:name="Owner">Finance</meta:user-defined>
 </office:meta>
 <office:body>
  <office:text>
   <text:p>Agenda.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// The category reaches its typed field and does not also ride as a custom
// property; the other custom properties and the description are unchanged.
void verify_document_category() {
  std::vector<std::string> payloads;
  auto outcome = run_with_parts("pages", "fodt", kCategoryFodt, "2", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "category fodt renders ok: " + outcome.detail);
  int metadata_events = 0;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "category event parses");
    if (!event.has_metadata()) continue;
    metadata_events++;
    const officev1::DocumentMetadata& meta = event.metadata();
    require(meta.category() == "Board papers",
            "the stored category fills the typed field, got: " + meta.category());
    require(meta.description() == "Board pack, final",
            "the description sits beside the category");
    require(meta.user_properties_size() == 1
                && meta.user_properties(0).name() == "Owner"
                && meta.user_properties(0).text() == "Finance",
            "the category is not repeated as a custom property");
  }
  require(metadata_events == 1, "one metadata event for the category fixture");
}

// A flat ODT whose stored statistics are wrong, with text in every place the
// character count covers: the body (one character outside the BMP), a table
// with a table inside a cell, a footnote, a header, and a file-name field in
// its full form, which extraction prints as the copy's bare name, doc.fodt.
constexpr char kCountedFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:meta="urn:oasis:names:tc:opendocument:xmlns:meta:1.0"
 office:version="1.3"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:meta>
  <meta:document-statistic meta:character-count="7" meta:non-whitespace-character-count="6"/>
 </office:meta>
 <office:automatic-styles>
  <style:page-layout style:name="PL"><style:header-style/></style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Standard" style:page-layout-name="PL">
   <style:header><text:p>Head</text:p></style:header>
  </style:master-page>
 </office:master-styles>
 <office:body><office:text>
  <text:p>Alpha beta.<text:note text:id="n1" text:note-class="footnote"><text:note-citation>1</text:note-citation><text:note-body><text:p>Noted.</text:p></text:note-body></text:note></text:p>
  <text:p>File <text:file-name text:display="full">C:\old\report.odt</text:file-name><text:s/>end.</text:p>
  <text:p>a&#x1F600;b</text:p>
  <table:table table:name="Outer">
   <table:table-column/>
   <table:table-row><table:table-cell><text:p>x y</text:p></table:table-cell></table:table-row>
   <table:table-row><table:table-cell><text:p>in</text:p>
    <table:table table:name="Inner"><table:table-column/>
     <table:table-row><table:table-cell><text:p>deep</text:p></table:table-cell></table:table-row>
    </table:table>
   </table:table-cell></table:table-row>
  </table:table>
 </office:text></office:body>
</office:document>
)";

// The character counts are the extracted text's own: exact, not the stored
// figures, and the same on every conversion while four run at once.
void verify_characters_are_counted_from_the_text() {
  constexpr int kAtOnce = 4;
  constexpr int kRounds = 3;
  std::vector<std::string> problems(kAtOnce);
  std::vector<std::jthread> threads;
  for (int t = 0; t < kAtOnce; t++) {
    threads.emplace_back([&problems, t] {
      for (int round = 0; round < kRounds; round++) {
        std::vector<std::string> payloads;
        const auto outcome = run("pages", "fodt", kCountedFodt, &payloads);
        if (outcome.kind != grlibre::WorkerOutcome::Kind::kOk) {
          problems[t] += "render failed: " + outcome.detail + "; ";
          continue;
        }
        int metadata_events = 0;
        for (const std::string& payload : payloads) {
          officev1::StreamPagesResponse event;
          if (!event.ParseFromString(payload)) problems[t] += "unparsed event; ";
          if (!event.has_metadata()) continue;
          metadata_events++;
          const auto& stats = event.metadata().statistics();
          const auto all = stats.find("CharacterCount");
          const auto tight = stats.find("NonWhitespaceCharacterCount");
          if (all == stats.end() || all->second != 51 ||
              tight == stats.end() || tight->second != 47) {
            problems[t] += "counts "
                + (all == stats.end() ? "none" : std::to_string(all->second)) + "/"
                + (tight == stats.end() ? "none" : std::to_string(tight->second))
                + ", want 51/47; ";
          }
        }
        if (metadata_events != 1) problems[t] += "no single metadata event; ";
      }
    });
  }
  threads.clear();
  for (const std::string& problem : problems) {
    require(problem.empty(), "counted characters: " + problem);
  }
}

// A flat ODT whose dates fall before 1970: the creation date, a dated
// custom property, and a comment.
constexpr char kOldDatesFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:meta="urn:oasis:names:tc:opendocument:xmlns:meta:1.0"
 office:version="1.3"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:meta>
  <meta:creation-date>1962-03-01T09:30:00</meta:creation-date>
  <dc:date>2024-01-02T03:04:05</dc:date>
  <meta:user-defined meta:name="Founded" meta:value-type="date">1962-03-01</meta:user-defined>
 </office:meta>
 <office:body>
  <office:text>
   <text:p>Minutes<office:annotation><dc:creator>Ada</dc:creator><dc:date>1965-07-04T12:00:00</dc:date><text:p>An old note</text:p></office:annotation> of the meeting.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// A date is reported as the instant it is, however old: dates before 1970
// are negative milliseconds, never the 0 that means "not set". A date the
// document does not carry is left unset rather than sent as 0.
void verify_dates_before_1970() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kOldDatesFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "old-dates fodt renders ok: " + outcome.detail);
  bool metadata_seen = false;
  bool comment_seen = false;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "old-dates event parses");
    if (event.has_metadata()) {
      metadata_seen = true;
      const officev1::DocumentMetadata& meta = event.metadata();
      require(meta.has_created_epoch_ms() &&
                  meta.created_epoch_ms() == -247329000000LL,
              "a 1962 creation date is its own negative instant, got "
                  + std::to_string(meta.created_epoch_ms()));
      require(meta.has_modified_epoch_ms() &&
                  meta.modified_epoch_ms() == 1704164645000LL,
              "a 2024 modification date is unchanged");
      require(!meta.has_printed_epoch_ms(),
              "a document never printed carries no print date, got "
                  + std::to_string(meta.printed_epoch_ms()));
      bool founded = false;
      for (const officev1::UserProperty& property : meta.user_properties()) {
        if (property.name() == "Founded") {
          founded = property.has_epoch_ms() &&
                    property.epoch_ms() == -247363200000LL;
        }
      }
      require(founded, "a 1962 date property keeps its date");
    }
    if (event.has_comment() && event.comment().author() == "Ada") {
      comment_seen = true;
      require(event.comment().has_epoch_ms() &&
                  event.comment().epoch_ms() == -141825600000LL,
              "a 1965 comment keeps its time, got "
                  + std::to_string(event.comment().epoch_ms()));
    }
  }
  require(metadata_seen && comment_seen,
          "the metadata and the comment are both emitted");
}

void verify_part_selection() {
  using Response = officev1::StreamPagesResponse;
  // METADATA only: no pages painted, no text content walked.
  std::map<int, int> counts =
      run_selection("fodt", kTypedFodt, "2", "metadata-only");
  require(counts[Response::kMetadata] == 1, "metadata-only emits metadata");
  require(counts[Response::kPageImage] == 0, "metadata-only paints no pages");
  require(counts[Response::kParagraph] == 0 && counts[Response::kTable] == 0 &&
              counts[Response::kEmbeddedImage] == 0 &&
              counts[Response::kFootnote] == 0 &&
              counts[Response::kHeaderFooter] == 0 &&
              counts[Response::kPageStyle] == 0,
          "metadata-only emits no text content");

  // PAGES only: images but zero typed content.
  counts = run_selection("fodt", kTypedFodt, "1", "pages-only");
  require(counts[Response::kPageImage] >= 1, "pages-only paints pages");
  require(counts[Response::kMetadata] == 0 &&
              counts[Response::kParagraph] == 0 &&
              counts[Response::kTable] == 0 &&
              counts[Response::kEmbeddedImage] == 0,
          "pages-only emits no typed content");

  // PARAGRAPHS plus TABLES: text flow only, offsets intact.
  std::vector<std::string> payloads;
  auto outcome = run_with_parts("pages", "fodt", kTypedFodt, "3,4", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "paragraphs+tables renders ok: " + outcome.detail);
  bool saw_heading = false;
  bool saw_bold_run = false;
  bool table_ok = false;
  int forbidden = 0;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "selection event parses");
    switch (event.event_case()) {
      case Response::kParagraph: {
        const officev1::Paragraph& para = event.paragraph();
        if (!para.runs().empty() && para.runs(0).text() == "Heading One") {
          saw_heading = para.outline_level() == 1;
        }
        for (const officev1::TextRun& text_run : para.runs()) {
          if (text_run.text() == "bold" && text_run.weight() >= 150.0f &&
              text_run.char_offset() == 17) {
            saw_bold_run = true;
          }
        }
        break;
      }
      case Response::kTable:
        table_ok = event.table().rows() == 2 && event.table().columns() == 2;
        break;
      case Response::kEmbeddedImage:
      case Response::kFootnote:
      case Response::kHeaderFooter:
      case Response::kPageStyle:
      case Response::kMetadata:
        forbidden++;
        break;
      default:
        break;
    }
  }
  require(saw_heading, "selected paragraphs keep the heading");
  require(saw_bold_run, "selected paragraphs keep stable char offsets");
  require(table_ok, "selected tables keep the 2x2 grid");
  require(forbidden == 0, "unselected parts stay silent");

  // Draw gating: SHAPES without IMAGES emits shape nodes but no bytes.
  counts = run_selection("fodg", kDrawFodg, "12", "shapes-only");
  require(counts[Response::kDrawingShape] == 8, "shapes-only emits all shapes");
  require(counts[Response::kEmbeddedImage] == 0,
          "shapes-only skips image bytes");
  // IMAGES without SHAPES still finds the image shape.
  counts = run_selection("fodg", kDrawFodg, "5", "draw-images-only");
  require(counts[Response::kDrawingShape] == 0,
          "draw-images-only emits no shape nodes");
  require(counts[Response::kEmbeddedImage] == 1,
          "draw-images-only extracts the image");
}

// A flat ODT on a tiny page so content wraps and paginates: a one-line
// heading, a long paragraph that wraps and straddles the page break, a 2x2
// table, and an as-char image whose anchor line box is meaningful.
const char kLineRectsFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:page-layout style:name="pm1">
   <style:page-layout-properties fo:page-width="10cm" fo:page-height="6cm"
    fo:margin-top="1cm" fo:margin-bottom="1cm" fo:margin-left="1cm" fo:margin-right="1cm"/>
  </style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Standard" style:page-layout-name="pm1"/>
 </office:master-styles>
 <office:body><office:text>
  <text:h text:outline-level="1">Head</text:h>
  <text:p>wrap the quick brown fox jumps over the lazy dog the quick brown
   fox jumps over the lazy dog the quick brown fox jumps over the lazy dog
   the quick brown fox jumps over the lazy dog the quick brown fox jumps
   over the lazy dog the quick brown fox jumps over the lazy dog the quick
   brown fox jumps over the lazy dog the quick brown fox jumps over the
   lazy dog the quick brown fox jumps over the lazy dog the quick brown fox
   jumps over the lazy dog the quick brown fox jumps over the lazy dog the
   quick brown fox jumps over the lazy dog</text:p>
  <table:table table:name="LT">
   <table:table-column table:number-columns-repeated="2"/>
   <table:table-row>
    <table:table-cell><text:p>A1x</text:p></table:table-cell>
    <table:table-cell><text:p>B1x</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell><text:p>A2x</text:p></table:table-cell>
    <table:table-cell><text:p>B2x</text:p></table:table-cell>
   </table:table-row>
  </table:table>
  <text:p>Image line <draw:frame draw:name="LImg" text:anchor-type="as-char" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image></draw:frame> anchors here.</text:p>
 </office:text></office:body>
</office:document>
)";

void verify_line_rects() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kLineRectsFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "line rects fodt renders ok: " + outcome.detail);
  bool heading_ok = false;
  bool wrap_ok = false;
  bool same_space_ok = false;
  bool table_ok = false;
  bool image_ok = false;
  std::set<int> pages_seen;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "line rects event parses");
    if (event.has_paragraph()) {
      const officev1::Paragraph& para = event.paragraph();
      std::string text;
      for (const officev1::TextRun& text_run : para.runs()) {
        text += text_run.text();
      }
      for (const officev1::LineBox& box : para.line_rects()) {
        require(box.page_index() >= 0, "line box resolves its page");
        require(box.width_twips() > 0 && box.height_twips() > 0,
                "line box has real extent");
        pages_seen.insert(box.page_index());
      }
      if (text == "Head") {
        heading_ok = para.line_rects_size() == 1 &&
                     para.line_rects(0).height_twips() > 0 &&
                     para.line_rects(0).char_start() == 0 &&
                     para.line_rects(0).char_end() == 4;
      }
      if (text.starts_with("wrap")) {
        wrap_ok = para.line_rects_size() > 3;
        // Within one page, line boxes descend in reading order, and the
        // measured character boundaries tile the paragraph: the first line
        // starts at 0, boundaries advance monotonically (a soft wrap may
        // consume its whitespace), and the last line ends at the
        // paragraph's code-point length.
        for (int i = 0; i < para.line_rects_size(); i++) {
          const officev1::LineBox& box = para.line_rects(i);
          wrap_ok = wrap_ok && box.char_start() >= 0 &&
                    box.char_end() > box.char_start();
          if (i == 0) {
            wrap_ok = wrap_ok && box.char_start() == 0;
            continue;
          }
          // Consecutive boxes tile the text: at most the soft wrap's one
          // consumed whitespace character may separate them.
          wrap_ok = wrap_ok &&
                    box.char_start() >= para.line_rects(i - 1).char_end() &&
                    box.char_start() <= para.line_rects(i - 1).char_end() + 1;
          if (box.page_index() == para.line_rects(i - 1).page_index()) {
            wrap_ok = wrap_ok &&
                      box.y_twips() > para.line_rects(i - 1).y_twips();
          }
        }
        wrap_ok = wrap_ok &&
                  para.line_rects(para.line_rects_size() - 1).char_end() ==
                      static_cast<int64_t>(text.size());
        // The caret start and the first line box describe the same spot in
        // the same document-absolute space.
        // The caret round-trips through 1/100 mm inside the office core, so
        // allow a few twips of conversion slack.
        const officev1::LineBox& first = para.line_rects(0);
        same_space_ok =
            std::llabs(first.x_twips() - para.start().x()) <= 60 &&
            para.start().y() >= first.y_twips() - 30 &&
            para.start().y() <= first.y_twips() + first.height_twips();
      }
    }
    if (event.has_table()) {
      const officev1::TableData& table = event.table();
      table_ok = table.line_rects_size() >= 1 &&
                 table.line_rects(0).page_index() >= 0;
      // The per-cell part is never implied by the "all" default.
      for (const officev1::TableCellData& cell : table.cells()) {
        table_ok = table_ok && cell.line_rects_size() == 0;
      }
    }
    if (event.has_embedded_image()) {
      const officev1::EmbeddedImage& image = event.embedded_image();
      image_ok = image.line_rects_size() >= 1 &&
                 image.line_rects(0).page_index() == image.page_index();
    }
  }
  require(heading_ok, "single-line heading yields exactly one line box");
  require(wrap_ok, "wrapping paragraph yields ordered per-line boxes");
  require(pages_seen.size() >= 2,
          "line boxes span at least two pages across the document");
  require(same_space_ok, "caret start and first line box share one space");
  require(table_ok, "table carries its per-table line box union");
  require(image_ok, "as-char image carries its anchor line box");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "line rects last parses");
  require(last.has_status() &&
              last.status().state() == officev1::RenderStatus::STATE_OK,
          "line rects stream ends ok");
  require(last.status().warnings().empty(),
          "line rects extraction produced no warnings");

  // The explicit per-cell part: cells carry their own rectangles, the
  // table-level pool stays keyed to LINE_RECTS, and paragraph measurement
  // does not ride along.
  std::vector<std::string> cell_payloads;
  outcome = run_with_parts("pages", "fodt", kLineRectsFodt, "3,4,16",
                           &cell_payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "cell line rects render ok: " + outcome.detail);
  bool cells_ok = false;
  for (const std::string& payload : cell_payloads) {
    require(event.ParseFromString(payload), "cell line rects event parses");
    if (event.has_paragraph()) {
      require(event.paragraph().line_rects_size() == 0,
              "cell-only selection leaves paragraphs unmeasured");
    }
    if (event.has_table()) {
      const officev1::TableData& table = event.table();
      require(table.line_rects_size() == 0,
              "cell-only selection leaves the table pool empty");
      cells_ok = table.cells_size() == 4;
      for (const officev1::TableCellData& cell : table.cells()) {
        cells_ok = cells_ok && cell.line_rects_size() >= 1 &&
                   cell.line_rects(0).page_index() >= 0 &&
                   cell.line_rects(0).width_twips() > 0 &&
                   cell.line_rects(0).height_twips() > 0;
      }
    }
  }
  require(cells_ok, "every table cell carries its own line rectangles");

  // Both parts together: one measurement per cell serves both targets.
  cell_payloads.clear();
  outcome = run_with_parts("pages", "fodt", kLineRectsFodt, "4,15,16",
                           &cell_payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "combined line rects render ok: " + outcome.detail);
  bool combined_ok = false;
  for (const std::string& payload : cell_payloads) {
    require(event.ParseFromString(payload), "combined line rects event parses");
    if (event.has_table()) {
      const officev1::TableData& table = event.table();
      int cell_boxes = 0;
      for (const officev1::TableCellData& cell : table.cells()) {
        cell_boxes += cell.line_rects_size();
      }
      combined_ok = cell_boxes > 0 && table.line_rects_size() == cell_boxes;
    }
  }
  require(combined_ok, "pool and per-cell rectangles agree when both selected");
}

// A flat ODT with three embedded objects: a Math formula, a bar chart with
// three categories and two numeric series, and an embedded spreadsheet.
// Flat ODF embeds each object's document inline, keeping the fixture
// diskless and reviewable.
const char kEmbeddedFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body><office:text>
  <text:p>Objects follow.</text:p>
  <text:p>The flat XML type detector matches any office:mimetype token in
   the first four thousand bytes of the file, so this filler paragraph
   keeps the nested spreadsheet object's mimetype beyond that window and
   the document reliably detected as text. It carries no assertions of its
   own; it only pads the byte offset of the objects below, which is why it
   rambles on for a few more words than any reasonable paragraph would
   otherwise need to.</text:p>
  <text:p><draw:frame draw:name="Math1" svg:width="3cm" svg:height="1cm"><draw:object>
   <math xmlns="http://www.w3.org/1998/Math/MathML" display="block">
    <semantics>
     <mrow><msup><mi>a</mi><mn>2</mn></msup><mo>+</mo><msup><mi>b</mi><mn>2</mn></msup><mo>=</mo><msup><mi>c</mi><mn>2</mn></msup></mrow>
     <annotation encoding="StarMath 5.0">a^2 + b^2 = c^2</annotation>
    </semantics>
   </math>
  </draw:object></draw:frame></text:p>
  <text:p><draw:frame draw:name="Chart1" svg:width="8cm" svg:height="6cm"><draw:object>
   <office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.chart">
    <office:body><office:chart>
     <chart:chart chart:class="chart:bar">
      <chart:title><text:p>Sales</text:p></chart:title>
      <chart:plot-area>
       <chart:axis chart:dimension="x" chart:name="primary-x"><chart:categories table:cell-range-address="local-table.$A$2:.$A$4"/></chart:axis>
       <chart:axis chart:dimension="y" chart:name="primary-y"/>
       <chart:series chart:values-cell-range-address="local-table.$B$2:.$B$4" chart:label-cell-address="local-table.$B$1"><chart:data-point chart:repeated="3"/></chart:series>
       <chart:series chart:values-cell-range-address="local-table.$C$2:.$C$4" chart:label-cell-address="local-table.$C$1"><chart:data-point chart:repeated="3"/></chart:series>
      </chart:plot-area>
      <table:table table:name="local-table">
       <table:table-header-columns><table:table-column/></table:table-header-columns>
       <table:table-columns><table:table-column table:number-columns-repeated="2"/></table:table-columns>
       <table:table-header-rows>
        <table:table-row><table:table-cell/><table:table-cell office:value-type="string"><text:p>Alpha</text:p></table:table-cell><table:table-cell office:value-type="string"><text:p>Beta</text:p></table:table-cell></table:table-row>
       </table:table-header-rows>
       <table:table-rows>
        <table:table-row><table:table-cell office:value-type="string"><text:p>Q1</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="1"><text:p>1</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="4"><text:p>4</text:p></table:table-cell></table:table-row>
        <table:table-row><table:table-cell office:value-type="string"><text:p>Q2</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="2"><text:p>2</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="5"><text:p>5</text:p></table:table-cell></table:table-row>
        <table:table-row><table:table-cell office:value-type="string"><text:p>Q3</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="3"><text:p>3</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="1234567.89"><text:p>1234567.89</text:p></table:table-cell></table:table-row>
       </table:table-rows>
      </table:table>
     </chart:chart>
    </office:chart></office:body>
   </office:document>
  </draw:object></draw:frame></text:p>
  <text:p><draw:frame draw:name="Calc1" svg:width="6cm" svg:height="3cm"><draw:object>
   <office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
    <office:body><office:spreadsheet>
     <table:table table:name="Inner">
      <table:table-row><table:table-cell office:value-type="string"><text:p>K</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="7"><text:p>7</text:p></table:table-cell></table:table-row>
      <table:table-row><table:table-cell office:value-type="string"><text:p>L</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="8"><text:p>8</text:p></table:table-cell></table:table-row>
     </table:table>
    </office:spreadsheet></office:body>
   </office:document>
  </draw:object></draw:frame></text:p>
 </office:text></office:body>
</office:document>
)";

void verify_embedded_objects() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kEmbeddedFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "embedded fodt renders ok: " + outcome.detail);
  std::vector<officev1::EmbeddedObject> objects;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "embedded event parses");
    if (event.has_embedded_object()) objects.push_back(event.embedded_object());
  }
  require(objects.size() == 3, "three embedded objects, got " +
                                   std::to_string(objects.size()));
  bool formula_ok = false;
  bool chart_ok = false;
  bool sheet_ok = false;
  for (const officev1::EmbeddedObject& object : objects) {
    if (object.kind() == officev1::EMBEDDED_OBJECT_KIND_FORMULA) {
      formula_ok = object.formula().contains("a^2") &&
                   object.page_index() == 0 && object.width_twips() > 0;
    }
    if (object.kind() == officev1::EMBEDDED_OBJECT_KIND_CHART) {
      const officev1::EmbeddedChart& chart = object.chart();
      bool series_ok =
          chart.series_size() == 2 && chart.series(0).values_y_size() == 3 &&
          chart.series(0).values_y(0) == 1.0 &&
          chart.series(0).values_y(2) == 3.0 &&
          chart.series(1).values_y_size() == 3 &&
          chart.series(1).values_y(2) == 1234567.89 &&
          chart.series(0).label() == "Alpha" &&
          chart.series(1).label() == "Beta";
      bool categories_ok = chart.categories_size() == 3 &&
                           chart.categories(0) == "Q1" &&
                           chart.categories(2) == "Q3";
      bool tabular_ok = chart.tabular().rows() == 4 &&
                        chart.tabular().columns() == 3 &&
                        chart.tabular().cells_size() > 0;
      // The grid text of a value is its exact shortest form, never a
      // rounded one such as 1.23457e+06.
      std::string precise_text;
      for (const officev1::TableCellData& cell : chart.tabular().cells()) {
        if (cell.row() == 3 && cell.column() == 2) precise_text = cell.text();
      }
      require(precise_text == "1234567.89",
              "the tabular projection keeps the value exactly, got: "
                  + precise_text);
      // The replacement graphic of a chart is a metafile inside the office
      // core; on the wire it is a PNG or nothing, never a metafile.
      bool replacement_ok =
          object.replacement_image().empty() ||
          (object.replacement_mime_type() == "image/png" &&
           object.replacement_image().starts_with("\x89PNG"));
      chart_ok = !chart.chart_type_service().empty() &&
                 chart.kind() != officev1::EMBEDDED_CHART_KIND_UNSPECIFIED &&
                 chart.title() == "Sales" && series_ok && categories_ok &&
                 tabular_ok && replacement_ok;
    }
    if (object.kind() == officev1::EMBEDDED_OBJECT_KIND_SPREADSHEET) {
      const officev1::TableData& table = object.inner_table();
      bool sampled = false;
      for (const officev1::TableCellData& cell : table.cells()) {
        if (cell.row() == 1 && cell.column() == 1 && cell.text() == "8") {
          sampled = true;
        }
      }
      sheet_ok = table.rows() == 2 && table.columns() == 2 && sampled;
    }
  }
  require(formula_ok, "formula object with StarMath command and anchor page");
  require(chart_ok, "chart object with typed series, categories, and grid");
  require(sheet_ok, "embedded spreadsheet projected to its used grid");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "embedded last event parses");
  require(last.has_status() &&
              last.status().state() == officev1::RenderStatus::STATE_OK,
          "embedded stream ends ok");

  // Born gated: EMBEDDED_OBJECTS only emits object events and nothing else.
  std::map<int, int> counts =
      run_selection("fodt", kEmbeddedFodt, "14", "embedded-only");
  require(counts[officev1::StreamPagesResponse::kEmbeddedObject] == 3,
          "embedded-only emits the objects");
  require(counts[officev1::StreamPagesResponse::kPageImage] == 0 &&
              counts[officev1::StreamPagesResponse::kMetadata] == 0 &&
              counts[officev1::StreamPagesResponse::kParagraph] == 0,
          "embedded-only emits no pages, metadata, or paragraphs");
}

// Feeds a real worker event stream through the consumer-side docling mapper
// and checks the produced Document: page rectangles on the wire, a well
// formed ref tree, and the flagship label and layer mappings.
void verify_docling_mapping() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kTypedFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "docling source render ok: " + outcome.detail);
  grlibre::DoclingMapper mapper;
  officev1::DocumentInfo info;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "docling source event parses");
    if (event.has_document_info()) info = event.document_info();
    mapper.consume(event);
  }
  require(info.page_rects_size() == info.page_count(),
          "DocumentInfo carries one page rect per page");
  require(info.page_rects_size() > 0
              && info.page_rects(0).width_twips() > 0
              && info.page_rects(0).height_twips() > 0,
          "page rects have real dimensions");
  require(mapper.finished(), "mapper consumed the terminal status");

  const auto& document = mapper.document();
  std::vector<std::string> errors = grlibre::docling_integrity_errors(document);
  for (const std::string& error : errors) {
    std::println(stderr, "integrity: {}", error);
  }
  require(errors.empty(), "mapped document ref tree is well formed");
  require(document.pages_size() == info.page_count(),
          "one PageItem per page");

  namespace docv1 = ai::pipestream::document::v1;
  bool heading_ok = false;
  bool header_ok = false;
  bool footnote_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() == docv1::BaseTextItem::kSectionHeader) {
      const docv1::SectionHeaderItem& heading = item.section_header();
      if (heading.base().text() == "Heading One") {
        heading_ok = heading.level() == 1
            && heading.base().content_layer() == docv1::CONTENT_LAYER_BODY;
      }
    }
    if (item.item_case() == docv1::BaseTextItem::kText) {
      const docv1::TextItemBase& base = item.text().base();
      if (base.label() == docv1::DOC_ITEM_LABEL_PAGE_HEADER) {
        header_ok = base.text() == "Header text"
            && base.content_layer() == docv1::CONTENT_LAYER_FURNITURE
            && base.parent().ref() == "#/furniture";
      }
      if (base.label() == docv1::DOC_ITEM_LABEL_FOOTNOTE) {
        footnote_ok = base.text() == "Footnote text."
            && base.content_layer() == docv1::CONTENT_LAYER_BODY;
      }
    }
  }
  require(heading_ok, "mapped heading is a body SectionHeaderItem level 1");
  require(header_ok, "mapped header is furniture PAGE_HEADER");
  require(footnote_ok, "mapped footnote keeps the FOOTNOTE label in body");
  require(document.tables_size() >= 1
              && document.tables(0).data().num_rows() == 2
              && document.tables(0).data().num_cols() == 2,
          "mapped table keeps its grid dimensions");
  require(document.pictures_size() >= 1
              && document.pictures(0).image().mimetype().starts_with("image/")
              && !document.pictures(0).image().data().empty()
              && document.pictures(0).image().uri().empty(),
          "mapped picture carries its bytes in ImageRef.data");
  std::string wpg_ref;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "WPG1") wpg_ref = group.self_ref();
  }
  bool frame_chain = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() != docv1::BaseTextItem::kText) continue;
    const docv1::TextItemBase& base = item.text().base();
    if (base.shape().name() != "Frame1") continue;
    frame_chain = base.shape().chain_next() == "Frame2";
  }
  require(frame_chain, "the mapped frame item keeps its chain name");
  require(!wpg_ref.empty(), "mapped WPG group container exists");
  int nested = 0;
  for (const docv1::GroupItem& group : document.groups()) {
    if ((group.name() == "GShape1" || group.name() == "GShape2")
        && group.parent().ref() == wpg_ref) {
      nested++;
    }
  }
  require(nested == 2, "grouped shapes nest under the WPG group");

  // Every provenance box is page-local: inside its page's rectangle.
  auto box_in_page = [&](const docv1::ProvenanceItem& prov) {
    if (prov.page_no() < 1 || prov.page_no() > info.page_rects_size()) {
      return false;
    }
    const officev1::PageRect& page = info.page_rects(prov.page_no() - 1);
    return prov.bbox().l() >= 0 && prov.bbox().t() >= 0
        && prov.bbox().r() <= page.width_twips()
        && prov.bbox().b() <= page.height_twips();
  };
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() != docv1::BaseTextItem::kText) continue;
    for (const docv1::ProvenanceItem& prov : item.text().base().prov()) {
      require(box_in_page(prov), "text prov box is page-local");
    }
  }
}

// A flat ODT exercising every annotation mark: a hyperlink, a point and a
// ranged comment, point and ranged bookmarks, a tracked insertion and a
// tracked deletion, checkbox and text fieldmarks, and a draw-page form
// control. Flat XML keeps the fixture diskless and reviewable.
const char kMarkedFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 xmlns:form="urn:oasis:names:tc:opendocument:xmlns:form:1.0"
 xmlns:xml="http://www.w3.org/XML/1998/namespace"
 xmlns:field="urn:openoffice:names:experimental:ooo-ms-interop:xmlns:field:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles/>
 <office:body><office:text>
  <office:forms form:automatic-focus="false" form:apply-design-mode="false">
   <form:form form:name="F1">
    <form:checkbox form:name="CB1" form:id="ctl1" xml:id="ctl1"
     form:label="Agree" form:current-state="checked"/>
   </form:form>
  </office:forms>
  <text:tracked-changes>
   <text:changed-region xml:id="ins1" text:id="ins1">
    <text:insertion><office:change-info><dc:creator>Bob</dc:creator><dc:date>2024-02-03T04:05:06</dc:date></office:change-info></text:insertion>
   </text:changed-region>
   <text:changed-region xml:id="del1" text:id="del1">
    <text:deletion><office:change-info><dc:creator>Cara</dc:creator><dc:date>2024-02-04T05:06:07</dc:date></office:change-info><text:p>gone words</text:p></text:deletion>
   </text:changed-region>
  </text:tracked-changes>
  <text:p>Visit <text:a xlink:href="https://example.test/go" office:target-frame-name="_blank">linked words</text:a> today.</text:p>
  <text:p>Point<office:annotation office:name="cp1"><dc:creator>Alice</dc:creator><dc:date>2024-01-02T03:04:05</dc:date><text:p>A point comment</text:p></office:annotation> anchor here.</text:p>
  <text:p>Range <office:annotation office:name="cr1"><dc:creator>Bea</dc:creator><dc:date>2024-01-03T04:05:06</dc:date><text:p>A ranged comment</text:p></office:annotation>target words<office:annotation-end office:name="cr1"/> end.</text:p>
  <text:p><text:bookmark text:name="bmPoint"/>Bookmark <text:bookmark-start text:name="bmRange"/>marked words<text:bookmark-end text:name="bmRange"/> tail.</text:p>
  <text:p>Change <text:change-start text:change-id="ins1"/>added words<text:change-end text:change-id="ins1"/> and <text:change text:change-id="del1"/> after.</text:p>
  <text:p>Check: <field:fieldmark text:name="check1" field:type="vnd.oasis.opendocument.field.FORMCHECKBOX"><field:param field:name="Checkbox_Checked" field:value="true"/></field:fieldmark> Text: <field:fieldmark-start text:name="txt1" field:type="vnd.oasis.opendocument.field.FORMTEXT"/>filled value<field:fieldmark-end/> done.</text:p>
  <text:p><draw:control text:anchor-type="as-char" svg:width="2cm" svg:height="0.6cm" draw:control="ctl1"/></text:p>
 </office:text></office:body>
</office:document>
)";

void verify_marks_content() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kMarkedFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "marked fodt renders ok: " + outcome.detail);

  bool hyperlink_ok = false;
  bool point_comment_ok = false;
  bool ranged_comment_ok = false;
  bool point_bookmark_ok = false;
  bool ranged_bookmark_ok = false;
  bool insert_change_ok = false;
  bool delete_change_ok = false;
  bool checkbox_ok = false;
  bool text_field_ok = false;
  bool control_ok = false;
  std::vector<std::string> warnings;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "marked event parses");
    switch (event.event_case()) {
      case officev1::StreamPagesResponse::kParagraph: {
        for (const officev1::TextRun& run : event.paragraph().runs()) {
          if (run.text() == "linked words") {
            hyperlink_ok =
                run.hyperlink_url() == "https://example.test/go" &&
                run.hyperlink_target() == "_blank" && run.char_offset() >= 0;
          }
        }
        break;
      }
      case officev1::StreamPagesResponse::kComment: {
        const officev1::Comment& comment = event.comment();
        if (comment.author() == "Alice") {
          point_comment_ok = comment.text() == "A point comment" &&
                             comment.char_start() >= 0 &&
                             comment.char_end() == comment.char_start() &&
                             comment.epoch_ms() > 0 &&
                             comment.page_index() == 0;
        }
        if (comment.author() == "Bea") {
          ranged_comment_ok = comment.text() == "A ranged comment" &&
                              comment.char_start() >= 0 &&
                              comment.char_end() - comment.char_start() == 12 &&
                              comment.anchored_text() == "target words";
        }
        break;
      }
      case officev1::StreamPagesResponse::kBookmark: {
        const officev1::Bookmark& bookmark = event.bookmark();
        if (bookmark.name() == "bmPoint") {
          point_bookmark_ok = bookmark.char_start() >= 0 &&
                              bookmark.char_end() == bookmark.char_start();
        }
        if (bookmark.name() == "bmRange") {
          ranged_bookmark_ok =
              bookmark.char_start() >= 0 &&
              bookmark.char_end() - bookmark.char_start() == 12 &&
              bookmark.covered_text() == "marked words";
        }
        break;
      }
      case officev1::StreamPagesResponse::kTrackedChange: {
        const officev1::TrackedChange& change = event.tracked_change();
        if (change.kind() == officev1::TRACKED_CHANGE_KIND_INSERT) {
          insert_change_ok = change.author() == "Bob" &&
                             change.char_start() >= 0 &&
                             change.char_end() - change.char_start() == 11 &&
                             change.changed_text() == "added words" &&
                             change.epoch_ms() > 0;
        }
        if (change.kind() == officev1::TRACKED_CHANGE_KIND_DELETE) {
          delete_change_ok =
              change.author() == "Cara" &&
              change.changed_text().contains("gone words");
        }
        break;
      }
      case officev1::StreamPagesResponse::kFormField: {
        const officev1::FormField& field = event.form_field();
        if (field.name() == "check1") {
          checkbox_ok = field.kind() == officev1::FORM_FIELD_KIND_CHECKBOX &&
                        field.checked() && !field.control() &&
                        field.char_start() >= 0;
        }
        if (field.name() == "txt1") {
          text_field_ok = field.kind() == officev1::FORM_FIELD_KIND_TEXT &&
                          field.text() == "filled value" &&
                          field.char_start() >= 0 &&
                          field.char_end() - field.char_start() == 12;
        }
        if (field.control()) {
          control_ok = field.kind() == officev1::FORM_FIELD_KIND_CHECKBOX &&
                       field.checked() && field.label() == "Agree" &&
                       field.width_twips() > 0;
        }
        break;
      }
      case officev1::StreamPagesResponse::kStatus: {
        warnings.assign(event.status().warnings().begin(),
                        event.status().warnings().end());
        break;
      }
      default:
        break;
    }
  }
  for (const std::string& warning : warnings) {
    std::println(stderr, "marked warning: {}", warning);
  }
  require(hyperlink_ok, "hyperlink url, target, and span on the linked run");
  require(point_comment_ok, "point comment with author, date, and anchor");
  require(ranged_comment_ok, "ranged comment with span and anchored text");
  require(point_bookmark_ok, "point bookmark with a collapsed span");
  require(ranged_bookmark_ok, "ranged bookmark with span and covered text");
  require(insert_change_ok, "tracked insertion with author, span, and text");
  require(delete_change_ok, "tracked deletion with author and deleted text");
  require(checkbox_ok, "checkbox fieldmark with its checked state");
  require(text_field_ok, "text fieldmark with its content and span");
  require(control_ok, "form control with label, state, and geometry");
  require(warnings.empty(), "marked extraction produced no warnings");
}

// The edict behind the diskless path: no document-named file may exist in
// the work dir while frames are flowing or after the run. The first frame
// is emitted only after the load, by which point the upload must already be
// unlinked; in pdf mode the staged out.pdf must be gone before its chunks
// stream. The fixture carries an embedded image so the check also proves
// the core's lazy storage reads survive the unlink.
void verify_work_dir_stays_documentless() {
  for (const std::string& mode : {std::string("pages"), std::string("pdf")}) {
    std::string work_dir = make_work_dir();
    std::vector<std::string> argv = {
        worker_path(), mode, "fodt", "96", "2048",
        work_dir, lo_install_path(), "all"};
    auto document_files = [&] {
      std::vector<std::string> found;
      for (const auto& entry : std::filesystem::directory_iterator(work_dir)) {
        std::string name = entry.path().filename().string();
        if (name.starts_with("doc.") || name == "out.pdf") found.push_back(name);
      }
      return found;
    };
    int frames = 0;
    bool clean_during = true;
    auto outcome = grlibre::run_worker(
        argv, kTypedFodt, std::chrono::milliseconds(120000),
        256u * 1024 * 1024, [&](std::string&&) {
          frames++;
          clean_during = clean_during && document_files().empty();
          return true;
        });
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            mode + " documentless render ok: " + outcome.detail);
    require(frames > 0, mode + " streamed frames");
    require(clean_during, mode + " work dir holds no document file while streaming");
    require(document_files().empty(), mode + " work dir holds no document file after");
    std::error_code ignored;
    std::filesystem::remove_all(work_dir, ignored);
  }
}

// A work dir off tmpfs would put uploaded bytes on disk; the worker must
// refuse outright instead of falling back.
void verify_disk_work_dir_is_refused() {
  // The build tree's own directory is the most reliable disk-backed
  // candidate: on hosts where every temp path is tmpfs, the sources still
  // live on real storage.
  std::string base;
  for (const char* candidate : {"/var/tmp", "/tmp", "."}) {
    struct statfs fs;
    if (::statfs(candidate, &fs) == 0 && fs.f_type != TMPFS_MAGIC) {
      base = candidate;
      break;
    }
  }
  require(!base.empty(),
          "no disk-backed directory found to exercise the refusal check");
  std::string pattern = base + "/grlibre-disk-XXXXXX";
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  require(::mkdtemp(buffer.data()) != nullptr, "mkdtemp on disk");
  std::string work_dir = buffer.data();
  stage_default_options(work_dir);
  std::vector<std::string> payloads;
  std::vector<std::string> argv = {
      worker_path(), "pages", "txt", "96", "2048",
      work_dir, lo_install_path(), "all"};
  auto outcome = grlibre::run_worker(
      argv, "must not land on disk\n", std::chrono::milliseconds(120000),
      256u * 1024 * 1024, [&](std::string&& payload) {
        payloads.push_back(std::move(payload));
        return true;
      });
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kWorkDirNotTmpfs,
          "disk work dir is refused, got detail: " + outcome.detail);
  require(payloads.empty(), "refusal happens before any frame");
  require(!std::filesystem::exists(work_dir + "/doc.txt"),
          "no document bytes were written to the disk work dir");
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
}

// A stored (uncompressed) zip of the given entries: enough of the format
// for the office core to open an OOXML package built in the test.
std::string stored_zip(const std::vector<std::pair<std::string, std::string>>& entries) {
  auto crc32 = [](const std::string& data) {
    uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char byte : data) {
      crc ^= byte;
      for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
  };
  auto le16 = [](std::string* out, uint16_t v) {
    out->push_back(static_cast<char>(v & 0xFF));
    out->push_back(static_cast<char>(v >> 8));
  };
  auto le32 = [&](std::string* out, uint32_t v) {
    le16(out, static_cast<uint16_t>(v & 0xFFFF));
    le16(out, static_cast<uint16_t>(v >> 16));
  };
  std::string zip;
  std::string directory;
  for (const auto& [name, data] : entries) {
    const uint32_t offset = static_cast<uint32_t>(zip.size());
    const uint32_t crc = crc32(data);
    const auto size = static_cast<uint32_t>(data.size());
    le32(&zip, 0x04034b50u);
    le16(&zip, 20); le16(&zip, 0); le16(&zip, 0); le16(&zip, 0); le16(&zip, 0x21);
    le32(&zip, crc); le32(&zip, size); le32(&zip, size);
    le16(&zip, static_cast<uint16_t>(name.size())); le16(&zip, 0);
    zip += name;
    zip += data;
    le32(&directory, 0x02014b50u);
    le16(&directory, 20); le16(&directory, 20); le16(&directory, 0); le16(&directory, 0);
    le16(&directory, 0); le16(&directory, 0x21);
    le32(&directory, crc); le32(&directory, size); le32(&directory, size);
    le16(&directory, static_cast<uint16_t>(name.size()));
    le16(&directory, 0); le16(&directory, 0); le16(&directory, 0); le16(&directory, 0);
    le32(&directory, 0); le32(&directory, offset);
    directory += name;
  }
  const uint32_t directory_offset = static_cast<uint32_t>(zip.size());
  zip += directory;
  le32(&zip, 0x06054b50u);
  le16(&zip, 0); le16(&zip, 0);
  le16(&zip, static_cast<uint16_t>(entries.size()));
  le16(&zip, static_cast<uint16_t>(entries.size()));
  le32(&zip, static_cast<uint32_t>(directory.size()));
  le32(&zip, directory_offset);
  le16(&zip, 0);
  return zip;
}

// S3 eval finding: a note imported from an xlsx keeps its text as init data
// until a caption is built, and the kit never builds one, so every comment
// of a real workbook arrived with an author and an empty text. The text is
// split over two runs the way Excel writes it (a bold author prefix, then
// the note).
void verify_xlsx_note_text() {
  const std::string xlsx = stored_zip({
      {"[Content_Types].xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/comments1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.comments+xml"/><Default Extension="vml" ContentType="application/vnd.openxmlformats-officedocument.vmlDrawing"/></Types>)"},
      {"_rels/.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)"},
      {"xl/workbook.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="Data" sheetId="1" r:id="rId1"/></sheets></workbook>)"},
      {"xl/_rels/workbook.xml.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/></Relationships>)"},
      {"xl/worksheets/sheet1.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheetData><row r="1"><c r="A1" t="inlineStr"><is><t>Cases</t></is></c></row><row r="2"><c r="A2"><v>12</v></c></row></sheetData><legacyDrawing r:id="rId2"/></worksheet>)"},
      {"xl/worksheets/_rels/sheet1.xml.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/comments" Target="../comments1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/vmlDrawing" Target="../drawings/vmlDrawing1.vml"/></Relationships>)"},
      // Excel's hidden note box: the shape the office core reads the note's
      // place from, never shown, so its caption is never built.
      {"xl/drawings/vmlDrawing1.vml",
       R"(<xml xmlns:v="urn:schemas-microsoft-com:vml" xmlns:o="urn:schemas-microsoft-com:office:office" xmlns:x="urn:schemas-microsoft-com:office:excel"><v:shapetype id="_x0000_t202" coordsize="21600,21600" o:spt="202" path="m,l,21600r21600,l21600,xe"><v:path gradientshapeok="t" o:connecttype="rect"/></v:shapetype><v:shape id="_x0000_s1025" type="#_x0000_t202" style="position:absolute;margin-left:60pt;margin-top:2pt;width:96pt;height:55pt;z-index:1;visibility:hidden" fillcolor="#ffffe1"><v:textbox><div style="text-align:left"></div></v:textbox><x:ClientData ObjectType="Note"><x:MoveWithCells/><x:SizeWithCells/><x:Anchor>1, 15, 0, 2, 3, 15, 4, 4</x:Anchor><x:AutoFill>False</x:AutoFill><x:Row>1</x:Row><x:Column>0</x:Column></x:ClientData></v:shape></xml>)"},
      {"xl/comments1.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><comments xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><authors><author>Monitor</author></authors><commentList><comment ref="A2" authorId="0"><text><r><rPr><b/></rPr><t xml:space="preserve">Monitor: </t></r><r><t>Excludes cases between NHS bodies.</t></r></text></comment></commentList></comments>)"},
  });
  std::vector<std::string> payloads;
  auto outcome = run("pages", "xlsx", xlsx, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "note xlsx renders ok: " + outcome.detail);
  std::vector<officev1::SheetCellComment> comments;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "note xlsx event parses");
    if (event.has_sheet_cell_comment()) comments.push_back(event.sheet_cell_comment());
  }
  require(comments.size() == 1 && comments[0].row() == 1 && comments[0].column() == 0,
          "the note is reported at its cell");
  require(comments[0].text() == "Monitor: Excludes cases between NHS bodies.",
          "the note carries its text, got '" + comments[0].text() + "'");
  require(comments[0].date().empty(),
          "an Excel note stores no date, so none is made up: got '" + comments[0].date() + "'");
}

// S3 eval finding, the repeat-parse class: the office core resolves a
// relative link or a reference into another file against the folder the
// document was loaded from, which is the request's private work directory
// (file:///.../grlibre-XXXXXX/). Every parse then reported a new folder
// name. A docx hyperlink to a sibling file and an xlsx formula and named
// range that read from one must come back relative, as the files wrote them.
void verify_relative_links_name_no_work_dir() {
  const std::string docx = stored_zip({
      {"[Content_Types].xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>)"},
      {"_rels/.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)"},
      {"word/_rels/document.xml.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/hyperlink" Target="other.docx" TargetMode="External"/></Relationships>)"},
      {"word/document.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><w:body><w:p><w:r><w:t xml:space="preserve">See </w:t></w:r><w:hyperlink r:id="rId1"><w:r><w:t>the other file</w:t></w:r></w:hyperlink></w:p></w:body></w:document>)"},
  });
  std::vector<std::string> payloads;
  auto outcome = run("pages", "docx", docx, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "relative-link docx renders ok: " + outcome.detail);
  std::vector<std::string> urls;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "relative-link docx event parses");
    if (!event.has_paragraph()) continue;
    for (const officev1::TextRun& run : event.paragraph().runs()) {
      if (!run.hyperlink_url().empty()) urls.push_back(run.hyperlink_url());
    }
  }
  require(urls.size() == 1 && urls[0] == "other.docx",
          "a relative hyperlink stays relative, got '" +
              (urls.empty() ? std::string() : urls[0]) + "'");

  const std::string xlsx = stored_zip({
      {"[Content_Types].xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/externalLinks/externalLink1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.externalLink+xml"/></Types>)"},
      {"_rels/.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)"},
      {"xl/workbook.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="Data" sheetId="1" r:id="rId1"/></sheets><externalReferences><externalReference r:id="rId2"/></externalReferences><definedNames><definedName name="Ext">[1]Sheet1!$A$1:$B$2</definedName></definedNames></workbook>)"},
      {"xl/_rels/workbook.xml.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/externalLink" Target="externalLinks/externalLink1.xml"/></Relationships>)"},
      {"xl/worksheets/sheet1.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetData><row r="1"><c r="A1"><f>[1]Sheet1!A1</f><v>7</v></c></row></sheetData></worksheet>)"},
      {"xl/externalLinks/externalLink1.xml",
       R"(<?xml version="1.0" encoding="UTF-8"?><externalLink xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><externalBook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships" r:id="rId1"><sheetNames><sheetName val="Sheet1"/></sheetNames><sheetDataSet><sheetData sheetId="0"><row r="1"><cell r="A1"><v>7</v></cell></row></sheetData></sheetDataSet></externalBook></externalLink>)"},
      {"xl/externalLinks/_rels/externalLink1.xml.rels",
       R"(<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/externalLinkPath" Target="other.xlsx" TargetMode="External"/></Relationships>)"},
  });
  payloads.clear();
  outcome = run("pages", "xlsx", xlsx, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "external-reference xlsx renders ok: " + outcome.detail);
  std::string formula;
  std::string named;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "external-reference xlsx event parses");
    if (event.has_sheet_named_range() && event.sheet_named_range().name() == "Ext") {
      named = event.sheet_named_range().content();
    }
    if (!event.has_sheet_row()) continue;
    for (const officev1::SheetCell& cell : event.sheet_row().cells()) {
      if (!cell.formula().empty()) formula = cell.formula();
    }
  }
  require(formula == "='other.xlsx'#$Sheet1.A1",
          "a formula reading another file names it relative, got '" + formula + "'");
  require(named == "'other.xlsx'#$Sheet1.$A$1:$B$2",
          "a named range into another file names it relative, got '" + named + "'");
}

void verify_corrupt_zip_is_load_failure() {
  // Plain ASCII garbage would not do here: the office core content-sniffs
  // it as text and loads it. A broken zip container is genuinely unloadable
  // and, before the Batch load option, hung on the repair interaction.
  // This one is damage beyond repair (no valid entry survives), so it stays
  // a plain load failure rather than a repair refusal.
  std::string corrupt = "PK\x03\x04";
  for (int i = 0; i < 4096; i++) corrupt.push_back(static_cast<char>(i * 131 % 251));
  std::vector<std::string> payloads;
  auto outcome = run("pages", "docx", corrupt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kLoadFailure,
          "corrupt docx is a load failure, got detail: " + outcome.detail);
}

// A stored-entry OOXML zip truncated right before its central directory:
// the office core's own broken-ZIP probe classifies it as repairable, so
// loading it must surface the allow_package_repair opt-in instead of a
// generic load failure. Embedded as bytes because a broken zip cannot be a
// readable fixture; two intact local file entries ([Content_Types].xml and
// a minimal word/document.xml), no central directory.
constexpr char kRepairableDocx[] =
    "\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x72\x52\xf9\x5c\xe6\xb8\x74\x6b"
    "\x62\x00\x00\x00\x62\x00\x00\x00\x13\x00\x00\x00\x5b\x43\x6f\x6e\x74\x65"
    "\x6e\x74\x5f\x54\x79\x70\x65\x73\x5d\x2e\x78\x6d\x6c\x3c\x3f\x78\x6d\x6c"
    "\x20\x76\x65\x72\x73\x69\x6f\x6e\x3d\x22\x31\x2e\x30\x22\x3f\x3e\x3c\x54"
    "\x79\x70\x65\x73\x20\x78\x6d\x6c\x6e\x73\x3d\x22\x68\x74\x74\x70\x3a\x2f"
    "\x2f\x73\x63\x68\x65\x6d\x61\x73\x2e\x6f\x70\x65\x6e\x78\x6d\x6c\x66\x6f"
    "\x72\x6d\x61\x74\x73\x2e\x6f\x72\x67\x2f\x70\x61\x63\x6b\x61\x67\x65\x2f"
    "\x32\x30\x30\x36\x2f\x63\x6f\x6e\x74\x65\x6e\x74\x2d\x74\x79\x70\x65\x73"
    "\x22\x2f\x3e\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x72\x52\xf9\x5c\x93"
    "\x76\x4a\xd5\x8c\x00\x00\x00\x8c\x00\x00\x00\x11\x00\x00\x00\x77\x6f\x72"
    "\x64\x2f\x64\x6f\x63\x75\x6d\x65\x6e\x74\x2e\x78\x6d\x6c\x3c\x3f\x78\x6d"
    "\x6c\x20\x76\x65\x72\x73\x69\x6f\x6e\x3d\x22\x31\x2e\x30\x22\x3f\x3e\x3c"
    "\x77\x3a\x64\x6f\x63\x75\x6d\x65\x6e\x74\x20\x78\x6d\x6c\x6e\x73\x3a\x77"
    "\x3d\x22\x68\x74\x74\x70\x3a\x2f\x2f\x73\x63\x68\x65\x6d\x61\x73\x2e\x6f"
    "\x70\x65\x6e\x78\x6d\x6c\x66\x6f\x72\x6d\x61\x74\x73\x2e\x6f\x72\x67\x2f"
    "\x77\x6f\x72\x64\x70\x72\x6f\x63\x65\x73\x73\x69\x6e\x67\x6d\x6c\x2f\x32"
    "\x30\x30\x36\x2f\x6d\x61\x69\x6e\x22\x3e\x3c\x77\x3a\x62\x6f\x64\x79\x3e"
    "\x3c\x77\x3a\x70\x2f\x3e\x3c\x2f\x77\x3a\x62\x6f\x64\x79\x3e\x3c\x2f\x77"
    "\x3a\x64\x6f\x63\x75\x6d\x65\x6e\x74\x3e";

void verify_broken_package_needs_repair_opt_in() {
  std::string broken(kRepairableDocx, sizeof kRepairableDocx - 1);
  // Default: refused with the status naming the opt-in; no frame precedes
  // the refusal.
  {
    std::string work_dir = make_work_dir();
    std::vector<std::string> payloads;
    std::vector<std::string> argv = {
        worker_path(), "pages", "docx", "96", "2048",
        work_dir, lo_install_path(), "all", "no-repair"};
    auto outcome = grlibre::run_worker(
        argv, broken, std::chrono::milliseconds(120000), 256u * 1024 * 1024,
        [&](std::string&& payload) {
          payloads.push_back(std::move(payload));
          return true;
        });
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kRepairNeedsOptIn,
            "broken package needs the repair opt-in, got detail: " + outcome.detail);
    require(outcome.detail.contains("allow_package_repair"),
            "refusal names the opt-in field");
    require(payloads.empty(), "refusal happens before any frame");
    std::error_code ignored;
    std::filesystem::remove_all(work_dir, ignored);
  }
  // Opted in: the worker retries with RepairPackage=true. A package this
  // truncated may still fail to load; it must never report unimplemented.
  {
    std::string work_dir = make_work_dir();
    std::vector<std::string> payloads;
    std::vector<std::string> argv = {
        worker_path(), "pages", "docx", "96", "2048",
        work_dir, lo_install_path(), "all", "repair"};
    auto outcome = grlibre::run_worker(
        argv, broken, std::chrono::milliseconds(120000), 256u * 1024 * 1024,
        [&](std::string&& payload) {
          payloads.push_back(std::move(payload));
          return true;
        });
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk
                || outcome.kind == grlibre::WorkerOutcome::Kind::kLoadFailure,
            "opted-in repair either loads or fails as a load error, got detail: "
                + outcome.detail);
    std::error_code ignored;
    std::filesystem::remove_all(work_dir, ignored);
  }
}

// An HTML source once burned the worker's exit path twice over: this
// process never runs DeInitVCL, so exit()-time teardown crashed inside
// tcmalloc's atexit scavenge after every HTML load (turning a finished
// render into a crash report), and static destruction of the office
// core's BufferedDecompositionFlusher stalled the exit in exact 2 s
// steps after the terminal frame. The worker now ends with _exit, so an
// HTML render must succeed and the outcome must follow the final frame
// far inside the flusher's 2 s wait quantum.
// Runs the worker with password candidates staged in the work dir the way
// the service stages them, and reports whether the worker left the file
// behind (it must unlink it before loading anything).
grlibre::WorkerOutcome run_with_passwords(const std::string& extension,
                                          const std::string& document,
                                          const std::vector<std::string>& passwords,
                                          std::vector<std::string>* payloads,
                                          bool* passwords_file_left) {
  std::string work_dir = make_work_dir();
  const std::string passwords_path = work_dir + "/" + std::string(grlibre::kPasswordsFileName);
  if (!passwords.empty()) {
    std::ofstream out(passwords_path, std::ios::binary);
    out << grlibre::encode_passwords(passwords);
    out.close();
    require(!out.fail(), "stage passwords");
  }
  std::vector<std::string> argv = {
      worker_path(), "pages", extension, "96", "2048",
      work_dir, lo_install_path(), "all"};
  grlibre::WorkerOutcome outcome = grlibre::run_worker(
      argv, document, std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&& payload) {
        payloads->push_back(std::move(payload));
        return true;
      });
  *passwords_file_left = std::filesystem::exists(passwords_path);
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return outcome;
}

void verify_encrypted_document_passwords() {
  const std::string locked(kEncryptedDocx, sizeof kEncryptedDocx - 1);
  bool left = false;
  {
    // No candidates: the Batch load fails as it always has.
    std::vector<std::string> payloads;
    auto outcome = run_with_passwords("docx", locked, {}, &payloads, &left);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kLoadFailure,
            "encrypted docx without passwords is a load failure, got: " + outcome.detail);
  }
  {
    // Only wrong candidates: password-required, naming the count and never
    // a candidate.
    std::vector<std::string> payloads;
    auto outcome =
        run_with_passwords("docx", locked, {"wrong-one", "wrong-two"}, &payloads, &left);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kPasswordRequired,
            "wrong passwords are password-required, got: " + outcome.detail);
    require(!left, "worker unlinks the passwords file");
    require(payloads.empty(), "no frames before a password refusal");
  }
  {
    // A wrong candidate then the right one: the document loads and renders.
    std::vector<std::string> payloads;
    auto outcome = run_with_passwords("docx", locked, {"wrong-one", kEncryptedDocxPassword},
                                      &payloads, &left);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "right password renders: " + outcome.detail);
    require(!left, "worker unlinks the passwords file after a good load");
    PagesRun pages = fold_pages(payloads);
    require(pages.got_status && pages.status.state() == officev1::RenderStatus::STATE_OK,
            "decrypted render status ok");
    require(!pages.pages.empty(), "decrypted document has a page");
    std::string text;
    for (const auto& paragraph : pages.paragraphs) {
      for (const auto& text_run : paragraph.runs()) text += text_run.text();
    }
    require(text.find(kEncryptedDocxText) != std::string::npos,
            "decrypted text reaches the paragraphs: " + text);
  }
  {
    // A plain document with candidates still loads on the first, Batch,
    // attempt; the candidates are never consulted.
    std::vector<std::string> payloads;
    auto outcome = run_with_passwords("txt", "Plain text.\n", {"unused"}, &payloads, &left);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "plain document with passwords renders: " + outcome.detail);
  }
}

void verify_html_renders_and_exits_promptly() {
  std::string work_dir = make_work_dir();
  std::vector<std::string> argv = {
      worker_path(), "pages", "html", "96", "2048",
      work_dir, lo_install_path(), "all"};
  std::vector<std::string> payloads;
  auto last_frame = std::chrono::steady_clock::now();
  auto outcome = grlibre::run_worker(
      argv, "<html><body><h1>Title</h1><p>Hello over HTML.</p></body></html>\n",
      std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&& payload) {
        payloads.push_back(std::move(payload));
        last_frame = std::chrono::steady_clock::now();
        return true;
      });
  auto settled = std::chrono::steady_clock::now();
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "html renders ok: " + outcome.detail);
  require(payloads.size() >= 3, "html info + page + status events");
  officev1::StreamPagesResponse first;
  require(first.ParseFromString(payloads.front()), "html info parses");
  require(first.has_document_info() &&
              first.document_info().document_type() == "text",
          "html loads as a text document");
  officev1::StreamPagesResponse last;
  require(last.ParseFromString(payloads.back()), "html last event parses");
  require(last.has_status() &&
              last.status().state() == officev1::RenderStatus::STATE_OK,
          "html stream ends with STATE_OK");
  auto lag = std::chrono::duration_cast<std::chrono::milliseconds>(
      settled - last_frame);
  require(lag.count() < 1000,
          "outcome follows the final frame inside the 2 s teardown quantum, "
          "took " + std::to_string(lag.count()) + " ms");
}

// The completion signal is the terminal status frame backed by the exit
// code: exit 0 is trusted to mean the terminal frame was written because
// run_render only returns kExitOk after that frame's write succeeded. The
// parent side of the contract: a worker that dies mid-stream, before the
// terminal frame, must surface as a crash, never as kOk. A stub stands in
// for the worker so the death is deterministic.
void verify_death_before_status_is_crash() {
  int frames = 0;
  auto outcome = grlibre::run_worker(
      {"/bin/sh", "-c", "printf '\\0\\0\\0\\0'; kill -9 $$"}, "",
      std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&&) {
        frames++;
        return true;
      });
  require(frames == 1, "the stub's one frame arrived before it died");
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kCrash,
          "death before the terminal frame is a crash, got: " + outcome.detail);
  require(outcome.detail.contains("signal"),
          "the crash names the killing signal");
}

// A worker that hangs producing nothing must still die at the task
// deadline: with the office core in an unknown state, the parent's kill
// path is the only way the RPC ends. A sleeping stub stands in for a hung
// office core.
void verify_hung_worker_is_killed_at_deadline() {
  auto begin = std::chrono::steady_clock::now();
  // exec, not fork: the deadline SIGKILL goes to the pid run_worker
  // spawned, and a forked sleep would survive its shell and hold the
  // inherited output descriptors open long past this test.
  auto outcome = grlibre::run_worker(
      {"/bin/sh", "-c", "exec sleep 600"}, "", std::chrono::milliseconds(500),
      256u * 1024 * 1024, [&](std::string&&) { return true; });
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kTimeout,
          "hung worker times out, got: " + outcome.detail);
  require(elapsed.count() < 5000,
          "the deadline kill returns promptly, took "
              + std::to_string(elapsed.count()) + " ms");
}

// A worker that closes its stream but never exits must not hold the caller
// (and its concurrency slot) forever: finish() reaps it after a bounded
// grace and reports the abnormal exit. A stub that closes stdout then
// sleeps stands in for a wedged process.
void verify_eof_without_exit_is_reaped() {
  auto begin = std::chrono::steady_clock::now();
  auto outcome = grlibre::run_worker(
      {"/bin/sh", "-c", "exec 1>&-; exec sleep 600"}, "",
      std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&](std::string&&) { return true; });
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kCrash,
          "eof-without-exit surfaces as a crash, got: " + outcome.detail);
  require(outcome.detail.contains("did not exit"),
          "the reap detail names the condition, got: " + outcome.detail);
  require(elapsed.count() >= 1900 && elapsed.count() < 8000,
          "reap happens at the grace bound, took "
              + std::to_string(elapsed.count()) + " ms");
}

}  // namespace

// The per-request extras that ride options.pb: fit-to-width, grayscale,
// and the SVG vector format, each against a plain text upload.
void verify_stream_option_extras() {
  const std::string doc = "Hello from the extras render.\n";
  {
    officev1::StreamOptions extras;
    extras.set_max_width_px(200);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "txt", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "max_width render ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(!run.pages.empty(), "max_width page painted");
    require(run.pages[0].width_px() > 0 && run.pages[0].width_px() <= 200,
            "max_width_px bounds the page width");
    require(run.pages[0].dpi() >= 1 && run.pages[0].dpi() < 96,
            "fit-to-width derives a smaller effective dpi");
  }
  {
    officev1::StreamOptions extras;
    extras.set_grayscale(true);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "txt", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "grayscale render ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(!run.pages.empty(), "grayscale page painted");
    require(run.pages[0].png().starts_with("\x89PNG"),
            "grayscale page still encodes PNG");
  }
  {
    officev1::StreamOptions extras;
    extras.set_vector_format(officev1::PAGE_VECTOR_FORMAT_SVG);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "txt", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "svg render ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(!run.pages.empty(), "svg page emitted");
    require(run.pages[0].format() == officev1::PAGE_IMAGE_FORMAT_SVG,
            "svg page format named");
    require(run.pages[0].png().contains("<svg"),
            "svg payload carries an <svg tag");
    // The raster fallback (PNG wrapped in an SVG) must announce itself in
    // the status warnings, exactly once; a true vector page must not.
    const bool wrapped =
        run.pages[0].png().contains("data:image/png;base64,");
    int downgrade_warnings = 0;
    require(run.got_status, "svg render carries a final status");
    for (const std::string& warning : run.status.warnings()) {
      if (warning.contains("vector SVG unavailable")) {
        downgrade_warnings++;
      }
    }
    require(downgrade_warnings == (wrapped ? 1 : 0),
            "raster-fallback warning matches the payload kind");
  }
  {
    // PAGE_VECTOR_FORMAT_NONE forces raster even when page_format names
    // SVG; the implied-SVG mapping must not override the explicit NONE.
    officev1::StreamOptions extras;
    extras.set_vector_format(officev1::PAGE_VECTOR_FORMAT_NONE);
    extras.set_page_format(officev1::PAGE_IMAGE_FORMAT_SVG);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "txt", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "vector none render ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(!run.pages.empty(), "vector none page painted");
    require(run.pages[0].format() != officev1::PAGE_IMAGE_FORMAT_SVG,
            "explicit NONE keeps raster despite page_format SVG");
    require(run.pages[0].png().starts_with("\x89PNG"),
            "vector none page is PNG");
  }
}

// The all-but-pages parts token, ToDocument's default: typed content
// streams, page images do not.
void verify_all_but_pages_token() {
  std::vector<std::string> payloads;
  auto outcome = run_with_parts("pages", "txt", "Text without page images.\n",
                                "all-but-pages", &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "all-but-pages renders ok: " + outcome.detail);
  PagesRun run = fold_pages(payloads);
  require(run.pages.empty(), "all-but-pages emits no page images");
  require(!run.paragraphs.empty(), "all-but-pages still emits paragraphs");
  require(run.info.page_count() >= 1, "page count still reported");
  require(run.got_status && run.status.state() == officev1::RenderStatus::STATE_OK,
          "all-but-pages status ok");
}

// Trips the worker's test-only fault points (src/fault_injection.h) for
// the worker runs inside its scope; the worker inherits the environment.
struct FaultScope {
  explicit FaultScope(const char* points) {
    require(::setenv("GRLIBRE_TEST_FAULT", points, 1) == 0, "set fault points");
  }
  ~FaultScope() { ::unsetenv("GRLIBRE_TEST_FAULT"); }
  FaultScope(const FaultScope&) = delete;
  FaultScope& operator=(const FaultScope&) = delete;
};

// Typed content the caller asked for that could not be extracted is a
// failed render, never STATE_OK over an empty or cut-short event list: an
// office core whose UNO context or loaded model cannot be reached, and a
// walk that throws half way, each end the worker with a failure and no
// terminal status frame. A request for page images alone asked for no
// typed content, so the same faults lose nothing and the render stands.
void verify_failed_extraction_fails_the_render() {
  const std::string doc = "First paragraph.\nSecond paragraph.\n";
  for (const char* fault : {"typed-content-no-uno-context",
                            "typed-content-no-model",
                            "typed-content-walk-throws"}) {
    const std::string name = fault;
    FaultScope scope(fault);
    std::vector<std::string> payloads;
    auto outcome = run_with_parts("pages", "txt", doc, "all", &payloads);
    PagesRun run = fold_pages(payloads);
    require(!run.got_status,
            name + ": no terminal status follows a failed extraction, got "
                "state " + std::to_string(run.status.state()));
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kExtractionFailed,
            name + ": the worker reports the failed extraction, got: "
                + outcome.detail);
    require(run.paragraphs.empty(),
            name + ": the fault really cut the paragraphs off");

    std::vector<std::string> pages_only;
    auto pages_outcome = run_with_parts("pages", "txt", doc, "1", &pages_only);
    PagesRun pages_run = fold_pages(pages_only);
    require(pages_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            name + ": a pages-only render asked for no typed content and "
                "stands: " + pages_outcome.detail);
    require(pages_run.got_status &&
                pages_run.status.state() == officev1::RenderStatus::STATE_OK &&
                !pages_run.pages.empty(),
            name + ": the pages-only render ends STATE_OK with its pages");
  }
}

// The ExtractionGap an event carries, or null for an event kind that has
// none or an event read in full.
const officev1::ExtractionGap* gap_of(const officev1::StreamPagesResponse& event) {
  const officev1::ExtractionGap* gap = nullptr;
  switch (event.event_case()) {
    case officev1::StreamPagesResponse::kParagraph:
      if (event.paragraph().has_gap()) gap = &event.paragraph().gap();
      break;
    case officev1::StreamPagesResponse::kTable:
      if (event.table().has_gap()) gap = &event.table().gap();
      break;
    case officev1::StreamPagesResponse::kEmbeddedImage:
      if (event.embedded_image().has_gap()) gap = &event.embedded_image().gap();
      break;
    case officev1::StreamPagesResponse::kTextFrame:
      if (event.text_frame().has_gap()) gap = &event.text_frame().gap();
      break;
    case officev1::StreamPagesResponse::kFootnote:
      if (event.footnote().has_gap()) gap = &event.footnote().gap();
      break;
    case officev1::StreamPagesResponse::kDocumentIndex:
      if (event.document_index().has_gap()) gap = &event.document_index().gap();
      break;
    case officev1::StreamPagesResponse::kEmbeddedObject:
      if (event.embedded_object().has_gap()) gap = &event.embedded_object().gap();
      break;
    case officev1::StreamPagesResponse::kSheetRow:
      for (const officev1::SheetCell& cell : event.sheet_row().cells()) {
        if (cell.has_gap()) gap = &cell.gap();
      }
      break;
    default:
      break;
  }
  return gap;
}

// The joined problems of a gap, for assertion messages and matching.
std::string gap_text(const officev1::ExtractionGap* gap) {
  std::string text;
  if (gap == nullptr) return text;
  for (const std::string& problem : gap->problems()) text += problem + "\n";
  return text;
}

// An item the office core fails part way through reading is still sent
// with what was read, and says so on the event itself: a table whose cell
// walk stops after one cell, an image that cannot be encoded, a text frame
// whose text stops answering, a paragraph that loses a text portion, and a
// spreadsheet cell that stops answering after it was added each carry an
// ExtractionGap naming the failure, and RenderStatus.incomplete_items
// counts them. The render itself still completes. The same document read
// without faults carries no gap anywhere.
void verify_cut_short_items_carry_a_gap() {
  auto pages_of = [](const char* fault, const char* extension,
                     const std::string& doc) {
    std::vector<std::string> payloads;
    grlibre::WorkerOutcome outcome;
    if (fault != nullptr) {
      FaultScope scope(fault);
      outcome = run("pages", extension, doc, &payloads);
    } else {
      outcome = run("pages", extension, doc, &payloads);
    }
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            std::string(fault == nullptr ? "no fault" : fault)
                + ": an item cut short does not fail the render: "
                + outcome.detail);
    std::vector<officev1::StreamPagesResponse> events;
    for (const std::string& payload : payloads) {
      officev1::StreamPagesResponse event;
      require(event.ParseFromString(payload), "pages event parses");
      events.push_back(std::move(event));
    }
    return events;
  };
  auto status_of = [](const std::vector<officev1::StreamPagesResponse>& events) {
    require(!events.empty() && events.back().has_status(),
            "the render ends with a status");
    return events.back().status();
  };

  for (const auto& [extension, doc] :
       {std::pair<const char*, std::string>{"fodt", kTypedFodt},
        std::pair<const char*, std::string>{"fods", kTypedFods}}) {
    auto events = pages_of(nullptr, extension, doc);
    for (const auto& event : events) {
      require(gap_of(event) == nullptr,
              std::string(extension) + ": an item read in full carries no "
                  "gap, got: " + gap_text(gap_of(event)));
    }
    require(status_of(events).incomplete_items() == 0,
            std::string(extension) + ": nothing is counted incomplete");
  }

  struct Case {
    const char* fault;
    const char* extension;
    const char* doc;
    officev1::StreamPagesResponse::EventCase kind;
    const char* problem;
    // Another item kind the same fault reaches, when there is one.
    officev1::StreamPagesResponse::EventCase also =
        officev1::StreamPagesResponse::EVENT_NOT_SET;
  };
  const Case cases[] = {
      {"table-cell-walk-throws", "fodt", kTypedFodt,
       officev1::StreamPagesResponse::kTable, "table 0 extraction failed"},
      {"image-encode-fails", "fodt", kTypedFodt,
       officev1::StreamPagesResponse::kEmbeddedImage,
       "could not be encoded at all"},
      {"text-frame-throws", "fodt", kTypedFodt,
       officev1::StreamPagesResponse::kTextFrame,
       "the frame text stopped answering"},
      {"text-portion-throws", "fodt", kTypedFodt,
       officev1::StreamPagesResponse::kParagraph, "lost its run",
       // The frame's text holds a bold run too.
       officev1::StreamPagesResponse::kTextFrame},
      {"sheet-cell-throws", "fods", kTypedFods,
       officev1::StreamPagesResponse::kSheetRow, "extraction failed"},
  };
  for (const Case& c : cases) {
    const std::string name = c.fault;
    auto events = pages_of(c.fault, c.extension, c.doc);
    int marked = 0;
    const officev1::StreamPagesResponse* marked_event = nullptr;
    for (const auto& event : events) {
      const officev1::ExtractionGap* gap = gap_of(event);
      if (gap == nullptr) continue;
      marked++;
      require(event.event_case() == c.kind || event.event_case() == c.also,
              name + ": the gap is on the item that failed, got event case "
                  + std::to_string(event.event_case()));
      require(gap_text(gap).contains(c.problem),
              name + ": the gap names the failure, got: " + gap_text(gap));
      if (event.event_case() == c.kind) marked_event = &event;
    }
    require(marked_event != nullptr,
            name + ": the item cut short carries a gap");
    const officev1::RenderStatus status = status_of(events);
    require(status.state() == officev1::RenderStatus::STATE_OK,
            name + ": the render completes");
    require(status.incomplete_items() == marked,
            name + ": incomplete_items counts the marked items, got "
                + std::to_string(status.incomplete_items()) + " for "
                + std::to_string(marked));
    bool warned = false;
    for (const std::string& warning : status.warnings()) {
      if (warning.contains(c.problem)) warned = true;
    }
    require(warned, name + ": the failure is also in the status warnings");

    if (c.kind == officev1::StreamPagesResponse::kTable) {
      require(marked_event->table().cells_size() == 1,
              name + ": the table holds the one cell read before the failure");
    } else if (c.kind == officev1::StreamPagesResponse::kEmbeddedImage) {
      require(marked_event->embedded_image().data().empty() &&
                  marked_event->embedded_image().mime_type().empty(),
              name + ": the image holds no bytes it could not encode");
    } else if (c.kind == officev1::StreamPagesResponse::kParagraph) {
      for (const officev1::TextRun& text_run :
           marked_event->paragraph().runs()) {
        require(text_run.text() != "bold",
                name + ": the lost portion is not in the runs");
      }
    }
  }
}

// Redaction on page images: a span in the middle of the text must change
// the painted page. Guards the span-overlap fix; the old fallback only
// looked at a paragraph's first character.
void verify_redact_spans_change_pages() {
  const std::string doc =
      "First line of the document.\n"
      "Second line holds the SECRET-VALUE to hide.\n"
      "Third line stays visible.\n";
  std::vector<std::string> baseline_payloads;
  auto baseline_outcome =
      run_with_parts("pages", "txt", doc, "1", &baseline_payloads);
  require(baseline_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "baseline render ok: " + baseline_outcome.detail);
  PagesRun baseline = fold_pages(baseline_payloads);
  require(!baseline.pages.empty(), "baseline page painted");

  officev1::StreamOptions extras;
  officev1::TextSpan* span = extras.add_redact_spans();
  // Inside the second paragraph, nowhere near a paragraph start.
  const std::string flat =
      "First line of the document.Second line holds the SECRET-VALUE";
  span->set_char_start(static_cast<int64_t>(flat.find("SECRET-VALUE")));
  span->set_char_end(span->char_start() + 12);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pages", "txt", doc, extras, &payloads, "1");
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "redacted render ok: " + outcome.detail);
  PagesRun redacted = fold_pages(payloads);
  require(!redacted.pages.empty(), "redacted page painted");
  require(redacted.pages[0].png() != baseline.pages[0].png(),
          "mid-paragraph redact span changes the painted page");
}

// The redaction span over the first length code points of the first
// occurrence of needle in a pages-mode run's body paragraphs, in the
// annotation text space the spans address (all of needle by default).
officev1::TextSpan span_over(const PagesRun& run, const std::string& needle,
                             size_t length = std::string::npos) {
  for (const officev1::Paragraph& paragraph : run.paragraphs) {
    std::string text;
    for (const officev1::TextRun& text_run : paragraph.runs()) {
      text += text_run.text();
    }
    size_t at = text.find(needle);
    if (paragraph.char_offset() < 0 || at == std::string::npos) continue;
    // ASCII up to the needle, so bytes count code points.
    officev1::TextSpan span;
    span.set_char_start(paragraph.char_offset() + static_cast<int64_t>(at));
    span.set_char_end(span.char_start()
                      + static_cast<int64_t>(std::min(length, needle.size())));
    return span;
  }
  require(false, "the body carries \"" + needle + "\"");
  return {};
}

// Every event of a pages-mode run, page images aside, as text: where any
// string the stream carries would show up.
std::string typed_event_text(const std::vector<std::string>& payloads) {
  std::string all;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "event parses");
    if (event.has_page_image()) continue;
    all += event.DebugString();
  }
  return all;
}

// The PDF's document information dictionary as pdfinfo reports it.
std::string pdf_info_text(const std::string& pdf) {
  std::string work_dir = make_work_dir();
  {
    std::ofstream out(work_dir + "/doc.pdf", std::ios::binary);
    out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
  }
  std::string command = "pdfinfo -enc UTF-8 '" + work_dir + "/doc.pdf' > '"
      + work_dir + "/info.txt' 2>/dev/null";
  require(std::system(command.c_str()) == 0, "pdfinfo runs");
  std::ifstream in(work_dir + "/info.txt", std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  return text;
}

// A text document carrying one name in every region a reader can see: the
// body (the occurrence the span addresses), a table cell, the page header,
// the first-page header, and the footer, a footnote and an endnote, a text
// frame, a drawing shape and one inside a group, a comment, a hyperlink
// target, a field that shows the title, a content control and a dropdown
// content control's entry, the name of a user-defined paragraph style, and
// the title, subject, and keywords themselves.
constexpr char kRedactionFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:meta="urn:oasis:names:tc:opendocument:xmlns:meta:1.0"
 xmlns:loext="urn:org:documentfoundation:names:experimental:office:xmlns:loext:1.0"
 office:version="1.3"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:meta>
  <dc:title>Report on SECRET-VALUE</dc:title>
  <dc:subject>About SECRET-VALUE</dc:subject>
  <meta:keyword>SECRET-VALUE</meta:keyword>
 </office:meta>
 <office:styles>
  <style:style style:name="Style_20_SECRET-VALUE"
   style:display-name="Style SECRET-VALUE" style:family="paragraph"/>
 </office:styles>
 <office:automatic-styles>
  <style:page-layout style:name="pm1">
   <style:page-layout-properties fo:page-width="21cm" fo:page-height="29.7cm"
    fo:margin-left="2cm" fo:margin-right="2cm" fo:margin-top="2cm"
    fo:margin-bottom="2cm"/>
   <style:header-style/>
   <style:footer-style/>
  </style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Standard" style:page-layout-name="pm1">
   <style:header><text:p>Header SECRET-VALUE</text:p></style:header>
   <style:header-first><text:p>First-page header SECRET-VALUE</text:p></style:header-first>
   <style:footer><text:p>Footer SECRET-VALUE</text:p></style:footer>
  </style:master-page>
 </office:master-styles>
 <office:body>
  <office:text>
   <text:p>Visible opening line.</text:p>
   <text:p>The SECRET-VALUE sits in the body<text:note text:id="n1" text:note-class="footnote"><text:note-citation>1</text:note-citation><text:note-body><text:p>Footnote SECRET-VALUE</text:p></text:note-body></text:note>.</text:p>
   <table:table table:name="T1">
    <table:table-column/>
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>Cell SECRET-VALUE</text:p></table:table-cell>
    </table:table-row>
   </table:table>
   <text:p><draw:frame draw:name="Frame1" text:anchor-type="paragraph" svg:width="8cm" svg:height="2cm"><draw:text-box><text:p>Frame SECRET-VALUE</text:p></draw:text-box></draw:frame>Frame anchor.</text:p>
   <text:p><draw:rect text:anchor-type="paragraph" svg:x="1cm" svg:y="3cm" svg:width="8cm" svg:height="2cm"><text:p>Shape SECRET-VALUE</text:p></draw:rect>Shape anchor.</text:p>
   <text:p><draw:g text:anchor-type="paragraph"><draw:rect svg:x="1cm" svg:y="6cm" svg:width="8cm" svg:height="2cm"><text:p>Grouped SECRET-VALUE</text:p></draw:rect></draw:g>Group anchor.<text:note text:id="n2" text:note-class="endnote"><text:note-citation>i</text:note-citation><text:note-body><text:p>Endnote SECRET-VALUE</text:p></text:note-body></text:note></text:p>
   <text:p>Control: <loext:content-control>Controlled SECRET-VALUE</loext:content-control> and <loext:content-control loext:dropdown="true"><loext:list-item loext:display-text="Pick SECRET-VALUE" loext:value="SECRET-VALUE"/>a choice</loext:content-control>.</text:p>
   <text:p>Commented<office:annotation><dc:creator>Reviewer</dc:creator><text:p>Comment on SECRET-VALUE</text:p></office:annotation> text.</text:p>
   <text:p>A <text:a xlink:type="simple" xlink:href="https://example.com/SECRET-VALUE">link</text:a> and a title field: <text:title>Report on SECRET-VALUE</text:title></text:p>
   <text:p text:style-name="Style_20_SECRET-VALUE">Visible closing line.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// Redaction removes the addressed text from the document model, and every
// other occurrence of it with it, before anything is painted, exported, or
// extracted: the typed events, the PDF's text layer and document
// information, and SVG pages no longer carry it anywhere, while the text
// around it survives.
void verify_redaction_removes_text_everywhere() {
  const std::string secret = "SECRET-VALUE";
  std::vector<std::string> baseline_payloads;
  auto baseline = run("pages", "fodt", kRedactionFodt, &baseline_payloads);
  require(baseline.kind == grlibre::WorkerOutcome::Kind::kOk,
          "redaction fixture renders ok: " + baseline.detail);
  const std::string before = typed_event_text(baseline_payloads);
  // The fixture really puts the name everywhere it claims to: in the typed
  // events where extraction reaches, and in the PDF where only the page
  // does (first-page header, content controls).
  for (const char* region :
       {"Header SECRET-VALUE", "Footer SECRET-VALUE", "Cell SECRET-VALUE",
        "Footnote SECRET-VALUE", "Endnote SECRET-VALUE", "Frame SECRET-VALUE",
        "Shape SECRET-VALUE", "Grouped SECRET-VALUE", "Comment on SECRET-VALUE",
        "example.com/SECRET-VALUE", "Report on SECRET-VALUE",
        "About SECRET-VALUE", "Style SECRET-VALUE"}) {
    require(before.contains(region),
            std::string("the unredacted stream carries ") + region);
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run("pdf", "fodt", kRedactionFodt, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "unredacted pdf ok: " + outcome.detail);
    // pdftotext may break the content control's text across lines.
    const std::string text = pdf_text(fold_pdf(payloads));
    require(text.contains("First-page header SECRET-VALUE"),
            "the unredacted PDF carries the first-page header");
    const size_t control = text.find("Controlled");
    require(control != std::string::npos
                && text.find("SECRET-VALUE", control) < control + 20,
            "the unredacted PDF carries the content control's text");
  }
  officev1::StreamOptions extras;
  // The body occurrence only; the span covers the name and nothing else.
  *extras.add_redact_spans() =
      span_over(fold_pages(baseline_payloads), "SECRET-VALUE sits",
                secret.size());

  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", kRedactionFodt, extras,
                                   &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted render ok: " + outcome.detail);
    const std::string after = typed_event_text(payloads);
    require(!after.contains(secret),
            "no typed event carries the redacted text");
    PagesRun run_result = fold_pages(payloads);
    const std::string body = all_paragraph_text(run_result);
    require(body.contains("Visible opening line."),
            "unredacted body text survives");
    require(body.contains("███████"
                          "█████ sits in the body"),
            "the addressed text became redaction glyphs, body: " + body);
    require(!run_result.pages.empty(), "pages still paint");
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pdf", "fodt", kRedactionFodt, extras,
                                   &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted pdf ok: " + outcome.detail);
    const std::string pdf = fold_pdf(payloads);
    const std::string text = pdf_text(pdf);
    require(text.contains("Visible opening line."),
            "the PDF text layer keeps the unredacted text");
    require(!text.contains(secret),
            "the PDF text layer no longer holds the redacted text: " + text);
    require(!pdf_info_text(pdf).contains(secret),
            "the PDF document information no longer holds it");
    require(!pdf.contains(secret), "no PDF byte run spells it out either");
  }
  {
    // Text documents have no SVG store filter, so their SVG pages wrap a
    // raster painted from the model; the redacted model must be what got
    // painted, and no SVG text may spell the redacted text out.
    officev1::StreamOptions plain_svg;
    plain_svg.set_vector_format(officev1::PAGE_VECTOR_FORMAT_SVG);
    std::vector<std::string> baseline_svg;
    auto baseline_outcome = run_with_extras("pages", "fodt", kRedactionFodt,
                                            plain_svg, &baseline_svg);
    require(baseline_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "unredacted svg render ok: " + baseline_outcome.detail);
    officev1::StreamOptions svg = extras;
    svg.set_vector_format(officev1::PAGE_VECTOR_FORMAT_SVG);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", kRedactionFodt, svg,
                                   &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted svg render ok: " + outcome.detail);
    PagesRun run_result = fold_pages(payloads);
    PagesRun baseline_run = fold_pages(baseline_svg);
    require(!run_result.pages.empty(), "svg pages emitted");
    require(run_result.pages.size() == baseline_run.pages.size(),
            "redaction keeps the page count");
    for (size_t i = 0; i < run_result.pages.size(); i++) {
      const officev1::PageImage& page = run_result.pages[i];
      require(page.format() == officev1::PAGE_IMAGE_FORMAT_SVG,
              "the page is an svg page");
      require(!page.png().contains(secret),
              "the svg page no longer holds the redacted text");
      require(page.png() != baseline_run.pages[i].png(),
              "the svg page was painted from the redacted model");
    }
  }
}

// The PDF a redaction exports holds glyphs where the text was, so its text
// layer has no trace of it, and the glyphs, drawn black on black, still
// read as a solid bar on the rendered page.
void verify_pdf_redaction_removes_text() {
  const std::string doc = "The account SECRET-VALUE-1234 belongs here.\n";
  std::vector<std::string> baseline_payloads;
  auto baseline_outcome = run("pdf", "txt", doc, &baseline_payloads);
  require(baseline_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "baseline pdf ok: " + baseline_outcome.detail);
  const std::string baseline_pdf = fold_pdf(baseline_payloads);
  require(pdf_text(baseline_pdf).contains("SECRET-VALUE-1234"),
          "the baseline PDF text layer holds the account");
  std::vector<std::string> baseline_pages = rasterize_pdf(baseline_pdf);
  require(!baseline_pages.empty(), "baseline pdf rasterizes");
  require(longest_black_run(baseline_pages[0]) < 50,
          "un-redacted pdf has no long black run");

  officev1::StreamOptions extras;
  officev1::TextSpan* span = extras.add_redact_spans();
  span->set_char_start(12);
  span->set_char_end(29);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pdf", "txt", doc, extras, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "redacted pdf ok: " + outcome.detail);
  const std::string pdf = fold_pdf(payloads);
  const std::string text = pdf_text(pdf);
  require(!text.contains("SECRET") && !text.contains("1234"),
          "the PDF text layer no longer holds the account: " + text);
  require(text.contains("The account") && text.contains("belongs here."),
          "the rest of the line survives: " + text);
  std::vector<std::string> pages = rasterize_pdf(pdf);
  require(!pages.empty(), "redacted pdf rasterizes");
  require(longest_black_run(pages[0]) >= 50,
          "the redacted stretch reads as a solid black bar");
}

// A tracked change by an author named like the redacted text: the office
// core does not let the service rewrite a change's author, so with the
// change in place the redaction is refused before anything is emitted.
// Accepting the changes first (tracked_changes=FINAL) drops the change, and
// the same redaction then succeeds.
constexpr char kRedactedAuthorFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:dc="http://purl.org/dc/elements/1.1/"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:tracked-changes>
    <text:changed-region xml:id="ct1" text:id="ct1">
     <text:insertion>
      <office:change-info>
       <dc:creator>SECRET-VALUE</dc:creator>
       <dc:date>2024-01-01T00:00:00</dc:date>
      </office:change-info>
     </text:insertion>
    </text:changed-region>
   </text:tracked-changes>
   <text:p>Written by SECRET-VALUE: <text:change-start text:change-id="ct1"/>an inserted remark<text:change-end text:change-id="ct1"/>.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// A text document embedding another text document as an object whose body
// is inner_text. The service inspects an embedded document but never
// rewrites it: the object's picture on the page is drawn from that
// content. (An embedded drawing would do as well, but a flat ODT naming
// the graphics media type anywhere is detected as a drawing.)
std::string embedded_document_fodt(const std::string& inner_text) {
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:p>The SECRET-VALUE heads an embedded document.</text:p>
   <text:p><draw:frame draw:name="Object1" text:anchor-type="as-char" svg:width="4cm" svg:height="2cm"><draw:object><office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text"><office:body><office:text><text:p>)"
      + inner_text + R"(</text:p></office:text></office:body></office:document></draw:object></draw:frame></text:p>
  </office:text>
 </office:body>
</office:document>
)";
}

// Redaction fails closed: a document kind without an annotation text space,
// a span past its end, a region the service cannot rewrite, and an embedded
// object it cannot inspect each refuse the request before a single frame
// goes out, rather than returning output that still carries the text.
void verify_redaction_fails_closed() {
  auto refused = [](const std::string& what, const std::string& extension,
                    const std::string& document,
                    const officev1::StreamOptions& extras,
                    const std::string& mode, const std::string& reason) {
    std::vector<std::string> payloads;
    std::string refusal;
    auto outcome = run_with_extras(mode, extension, document, extras, &payloads,
                                   "all", &refusal);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kRedactionRefused,
            what + " is refused, got: " + outcome.detail);
    require(payloads.empty(), what + " is refused before any frame");
    require(refusal.contains(reason),
            what + " gives its reason, got: " + refusal);
    require(!refusal.contains("SECRET-VALUE"),
            what + ": the reason never quotes the redacted text");
  };
  officev1::StreamOptions first_chars;
  first_chars.add_redact_spans()->set_char_end(5);
  for (const std::string& mode : {std::string("pages"), std::string("pdf")}) {
    refused("a spreadsheet redaction (" + mode + ")", "fods", kTwoSheetFods,
            first_chars, mode, "only text documents");
    refused("a presentation redaction (" + mode + ")", "fodp", kNotesFodp,
            first_chars, mode, "only text documents");
  }
  officev1::StreamOptions past_end;
  officev1::TextSpan* span = past_end.add_redact_spans();
  span->set_char_start(100);
  span->set_char_end(105);
  refused("a span past the annotation text space", "txt", "Short.\n", past_end,
          "pages", "ends past");

  officev1::StreamOptions author;
  author.add_redact_spans()->set_char_start(11);
  author.mutable_redact_spans(0)->set_char_end(23);
  refused("a redaction a change author would leak", "fodt", kRedactedAuthorFodt,
          author, "pdf", "tracked_change.author");
  author.set_tracked_changes(officev1::TRACKED_CHANGE_DISPLAY_FINAL);
  std::vector<std::string> payloads;
  auto accepted = run_with_extras("pages", "fodt", kRedactedAuthorFodt, author,
                                  &payloads);
  require(accepted.kind == grlibre::WorkerOutcome::Kind::kOk,
          "with the changes accepted the redaction succeeds: "
              + accepted.detail);
  require(!typed_event_text(payloads).contains("SECRET-VALUE"),
          "with the changes accepted no event carries the redacted text");

  officev1::StreamOptions embedded;
  embedded.add_redact_spans()->set_char_start(4);
  embedded.mutable_redact_spans(0)->set_char_end(16);
  refused("a redaction the embedded document would leak", "fodt",
          embedded_document_fodt("SECRET-VALUE inside"), embedded, "pages",
          "embedded object 0, which the service cannot rewrite, fails the "
          "check: redacted text remains in the document body");
  std::vector<std::string> clean_payloads;
  auto clean = run_with_extras("pdf", "fodt",
                               embedded_document_fodt("Nothing to hide"),
                               embedded, &clean_payloads);
  require(clean.kind == grlibre::WorkerOutcome::Kind::kOk,
          "an embedded document without the text does not block the "
          "redaction: " + clean.detail);
  require(!pdf_text(fold_pdf(clean_payloads)).contains("SECRET-VALUE"),
          "and the host's occurrence is redacted");
}

// A hyperlink inside a drawing shape's text is a URL field of the drawing
// text, not a character attribute of the kind a Writer paragraph carries,
// and the PDF export writes its target as a link annotation. A text frame
// carries its link the Writer way, for contrast.
constexpr char kShapeLinkFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:p>The SECRET-VALUE sits in the body.</text:p>
   <text:p><draw:rect text:anchor-type="paragraph" svg:x="1cm" svg:y="3cm" svg:width="8cm" svg:height="2cm"><text:p>Shape <text:a xlink:type="simple" xlink:href="https://example.com/shape/SECRET-VALUE">link</text:a> here</text:p></draw:rect>Shape anchor.</text:p>
   <text:p><draw:frame draw:name="Frame1" text:anchor-type="paragraph" svg:width="8cm" svg:height="2cm"><draw:text-box><text:p>Frame <text:a xlink:type="simple" xlink:href="https://example.com/frame/SECRET-VALUE">link</text:a> here</text:p></draw:text-box></draw:frame>Frame anchor.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// Redaction drops a hyperlink target inside a drawing shape's text with
// everything else: the exported PDF carries no link annotation naming it,
// the shape's visible text survives, and no typed event names it either.
void verify_redaction_drops_shape_text_links() {
  const std::string secret = "SECRET-VALUE";
  std::vector<std::string> baseline_payloads;
  auto baseline = run("pdf", "fodt", kShapeLinkFodt, &baseline_payloads);
  require(baseline.kind == grlibre::WorkerOutcome::Kind::kOk,
          "shape link fixture exports ok: " + baseline.detail);
  const std::string before = fold_pdf(baseline_payloads);
  require(before.contains("example.com/shape/SECRET-VALUE")
              && before.contains("example.com/frame/SECRET-VALUE"),
          "the unredacted PDF carries both link targets");
  std::vector<std::string> baseline_pages;
  auto painted = run("pages", "fodt", kShapeLinkFodt, &baseline_pages);
  require(painted.kind == grlibre::WorkerOutcome::Kind::kOk,
          "shape link fixture renders ok: " + painted.detail);
  officev1::StreamOptions extras;
  *extras.add_redact_spans() =
      span_over(fold_pages(baseline_pages), "SECRET-VALUE sits", secret.size());
  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pdf", "fodt", kShapeLinkFodt, extras,
                                   &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted pdf ok: " + outcome.detail);
    const std::string pdf = fold_pdf(payloads);
    require(!pdf.contains(secret),
            "no PDF byte run names the redacted text, link annotations "
            "included");
    const std::string text = pdf_text(pdf);
    require(text.contains("Shape link here") && text.contains("Frame link here"),
            "the link texts survive in the PDF text layer: " + text);
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", kShapeLinkFodt, extras,
                                   &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted render ok: " + outcome.detail);
    require(!typed_event_text(payloads).contains(secret),
            "no typed event carries the redacted text");
  }
}

// A text document whose list labels spell the name beside their numbers:
// an automatic list style, a named list style, and the outline numbering
// of headings each carry it as a number prefix.
constexpr char kListLabelFodt[] = R"fodt(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:styles>
  <text:list-style style:name="Named">
   <text:list-level-style-number text:level="1" style:num-prefix="Named-SECRET-VALUE " style:num-suffix=")" style:num-format="a"/>
  </text:list-style>
  <text:outline-style style:name="Outline">
   <text:outline-level-style text:level="1" style:num-prefix="Chapter-SECRET-VALUE " style:num-suffix=" " style:num-format="I"/>
  </text:outline-style>
 </office:styles>
 <office:automatic-styles>
  <text:list-style style:name="L1">
   <text:list-level-style-number text:level="1" style:num-prefix="Auto-SECRET-VALUE " style:num-suffix="." style:num-format="1"/>
  </text:list-style>
 </office:automatic-styles>
 <office:body>
  <office:text>
   <text:p>The SECRET-VALUE sits in the body.</text:p>
   <text:h text:outline-level="1">A heading</text:h>
   <text:list text:style-name="L1"><text:list-item><text:p>First auto item.</text:p></text:list-item></text:list>
   <text:list text:style-name="Named"><text:list-item><text:p>First named item.</text:p></text:list-item></text:list>
  </office:text>
 </office:body>
</office:document>
)fodt";

// List labels are painted and exported like any text, so redaction must
// rewrite the label text of every numbering rule a document carries:
// automatic and named list styles and the outline numbering alike. The
// numbers themselves and the list text stay.
void verify_redaction_rewrites_list_labels() {
  const std::string secret = "SECRET-VALUE";
  std::vector<std::string> baseline_payloads;
  auto baseline = run("pdf", "fodt", kListLabelFodt, &baseline_payloads);
  require(baseline.kind == grlibre::WorkerOutcome::Kind::kOk,
          "list label fixture exports ok: " + baseline.detail);
  const std::string before = pdf_text(fold_pdf(baseline_payloads));
  for (const char* label :
       {"Auto-SECRET-VALUE 1.", "Named-SECRET-VALUE a)", "Chapter-SECRET-VALUE I"}) {
    require(before.contains(label),
            std::string("the unredacted PDF text layer carries ") + label);
  }
  std::vector<std::string> baseline_pages;
  auto painted = run("pages", "fodt", kListLabelFodt, &baseline_pages);
  require(painted.kind == grlibre::WorkerOutcome::Kind::kOk,
          "list label fixture renders ok: " + painted.detail);
  officev1::StreamOptions extras;
  *extras.add_redact_spans() =
      span_over(fold_pages(baseline_pages), "SECRET-VALUE sits", secret.size());
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pdf", "fodt", kListLabelFodt, extras,
                                 &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "redacted pdf ok: " + outcome.detail);
  const std::string text = pdf_text(fold_pdf(payloads));
  require(!text.contains(secret),
          "no list label spells the redacted text in the PDF text layer: "
              + text);
  for (const char* kept : {"1.First auto item.", "a)First named item.",
                           "I A heading"}) {
    require(text.contains(kept),
            std::string("the number and the list text survive: ") + kept
                + " in " + text);
  }
}

// A text document that names SECRET-VALUE in its body and embeds one
// object, frame_xml (a draw:frame), behind enough filler that the flat XML
// type detector, which matches any office:mimetype token in the first four
// thousand bytes, still sees a text document when the object is a
// spreadsheet.
std::string embedding_fodt(const std::string& frame_xml) {
  std::string filler;
  for (int i = 0; i < 20; i++) {
    filler += "  <text:p>This filler paragraph pads the byte offset of the "
              "embedded object below past the window the flat XML type "
              "detector reads, so the nested office:mimetype token does not "
              "decide the type of the whole document. It carries no "
              "assertions of its own and says the same thing twenty times "
              "over.</text:p>\n";
  }
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body><office:text>
  <text:p>The SECRET-VALUE heads an embedded object.</text:p>
)" + filler + "  <text:p>" + frame_xml + R"(</text:p>
 </office:text></office:body>
</office:document>
)";
}

std::string object_frame(const std::string& name, const std::string& inner) {
  return "<draw:frame draw:name=\"" + name
      + "\" text:anchor-type=\"as-char\" svg:width=\"6cm\" svg:height=\"4cm\">"
        "<draw:object>" + inner + "</draw:object></draw:frame>";
}

// An inline chart document titled title, with a subtitle when one is
// given.
std::string chart_document(const std::string& title, const std::string& subtitle) {
  return R"(<office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.chart"><office:body><office:chart>
 <chart:chart chart:class="chart:bar">
  <chart:title><text:p>)" + title + "</text:p></chart:title>"
      + (subtitle.empty() ? std::string()
                          : "<chart:subtitle><text:p>" + subtitle
                                + "</text:p></chart:subtitle>")
      + R"(
  <chart:plot-area>
   <chart:axis chart:dimension="x" chart:name="primary-x"><chart:categories table:cell-range-address="local-table.$A$2:.$A$3"/></chart:axis>
   <chart:axis chart:dimension="y" chart:name="primary-y"/>
   <chart:series chart:values-cell-range-address="local-table.$B$2:.$B$3" chart:label-cell-address="local-table.$B$1"><chart:data-point chart:repeated="2"/></chart:series>
  </chart:plot-area>
  <table:table table:name="local-table">
   <table:table-header-columns><table:table-column/></table:table-header-columns>
   <table:table-columns><table:table-column/></table:table-columns>
   <table:table-header-rows>
    <table:table-row><table:table-cell/><table:table-cell office:value-type="string"><text:p>Alpha</text:p></table:table-cell></table:table-row>
   </table:table-header-rows>
   <table:table-rows>
    <table:table-row><table:table-cell office:value-type="string"><text:p>Q1</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="1"><text:p>1</text:p></table:table-cell></table:table-row>
    <table:table-row><table:table-cell office:value-type="string"><text:p>Q2</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="2"><text:p>2</text:p></table:table-cell></table:table-row>
   </table:table-rows>
  </table:table>
 </chart:chart>
</office:chart></office:body></office:document>)";
}

// An inline two-sheet spreadsheet: the first sheet, the one the object
// shows, holds shapes_xml and a clean cell; the second holds second_cell.
std::string spreadsheet_document(const std::string& second_cell,
                                 const std::string& shapes_xml) {
  return R"(<office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet"><office:body><office:spreadsheet>
 <table:table table:name="Shown">)" + shapes_xml + R"(
  <table:table-row><table:table-cell office:value-type="string"><text:p>Nothing here</text:p></table:table-cell></table:table-row>
 </table:table>
 <table:table table:name="Second">
  <table:table-row><table:table-cell office:value-type="string"><text:p>)"
      + second_cell + R"(</text:p></table:table-cell></table:table-row>
 </table:table>
</office:spreadsheet></office:body></office:document>)";
}

std::string base64(const std::string& bytes) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const size_t n = std::min<size_t>(3, bytes.size() - i);
    uint32_t chunk = 0;
    for (size_t j = 0; j < 3; j++) {
      chunk = (chunk << 8) | (j < n ? static_cast<uint8_t>(bytes[i + j]) : 0u);
    }
    for (size_t j = 0; j < 4; j++) {
      out += j <= n ? kAlphabet[(chunk >> (18 - 6 * j)) & 63] : '=';
    }
  }
  return out;
}

// The smallest compound file an OLE object can be: a header, one FAT
// sector, and one directory sector whose root entry names a class no
// office core knows, so the object loads as foreign OLE with no office
// model behind it.
std::string foreign_ole_storage() {
  std::string file(3 * 512, '\0');
  auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&file[at], &v, 2); };
  auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&file[at], &v, 4); };
  const uint32_t kFree = 0xFFFFFFFF, kEnd = 0xFFFFFFFE, kFatSector = 0xFFFFFFFD;
  std::memcpy(&file[0], "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8);
  put16(24, 0x003E);  // minor version
  put16(26, 3);       // major version: 512-byte sectors
  put16(28, 0xFFFE);  // byte order
  put16(30, 9);       // sector shift
  put16(32, 6);       // mini sector shift
  put32(44, 1);       // FAT sectors
  put32(48, 1);       // first directory sector
  put32(56, 4096);    // mini stream cutoff
  put32(60, kEnd);    // no mini FAT
  put32(68, kEnd);    // no DIFAT sectors
  put32(76, 0);       // the FAT is sector 0
  for (size_t i = 1; i < 109; i++) put32(76 + 4 * i, kFree);
  for (size_t at = 512; at < 1024; at += 4) put32(at, kFree);
  put32(512, kFatSector);
  put32(516, kEnd);  // the directory chain
  const size_t root = 1024;
  const std::u16string name = u"Root Entry";
  for (size_t i = 0; i < name.size(); i++) put16(root + 2 * i, name[i]);
  put16(root + 64, static_cast<uint16_t>(2 * (name.size() + 1)));
  file[root + 66] = 5;  // root storage
  file[root + 67] = 1;  // black
  for (size_t entry = 0; entry < 4; entry++) {
    for (size_t link = 0; link < 3; link++) {
      put32(root + 128 * entry + 68 + 4 * link, kFree);
    }
  }
  std::memcpy(&file[root + 80],
              "\x2a\x3e\x1f\x6d\x4c\x8b\x5e\x4f\x9a\x7b\x0c\x1d\x2e\x3f\x4a\x5b",
              16);
  put32(root + 116, kEnd);  // no stream data
  return file;
}

// Redaction reaches every part of every object a page can show, or
// refuses: an embedded chart's subtitle, a sheet of an embedded
// spreadsheet other than the one shown, a chart nested inside an embedded
// spreadsheet, and a foreign OLE object, whose content cannot be inspected
// at all, each refuse the request before a frame goes out; links on
// images and frames, a form control's label and help text, and spans
// counted across characters outside the BMP are rewritten.
void verify_redaction_reaches_every_object() {
  officev1::StreamOptions body;
  body.add_redact_spans()->set_char_start(4);
  body.mutable_redact_spans(0)->set_char_end(16);
  auto refused = [&](const std::string& what, const std::string& document,
                     const std::string& reason) {
    for (const std::string& mode : {std::string("pages"), std::string("pdf")}) {
      std::vector<std::string> payloads;
      std::string refusal;
      auto outcome = run_with_extras(mode, "fodt", document, body, &payloads,
                                     "all", &refusal);
      require(outcome.kind == grlibre::WorkerOutcome::Kind::kRedactionRefused,
              what + " (" + mode + ") is refused, got: " + outcome.detail);
      require(payloads.empty(), what + " (" + mode + ") is refused before any frame");
      require(refusal.contains(reason),
              what + " (" + mode + ") gives its reason, got: " + refusal);
      require(!refusal.contains("SECRET-VALUE"),
              what + ": the reason never quotes the redacted text");
    }
  };
  refused("a chart subtitle",
          embedding_fodt(object_frame(
              "Chart1", chart_document("Sales", "Sub SECRET-VALUE"))),
          "embedded object 0, which the service cannot rewrite, fails the "
          "check: redacted text remains in the chart subtitle");
  refused("a second sheet of an embedded spreadsheet",
          embedding_fodt(object_frame(
              "Calc1", spreadsheet_document("Second SECRET-VALUE", ""))),
          "redacted text remains in a sheet cell");
  refused("a chart nested in an embedded spreadsheet",
          embedding_fodt(object_frame(
              "Calc1",
              spreadsheet_document(
                  "Clean",
                  "<table:shapes>"
                      + object_frame("InnerChart",
                                     chart_document("Nested SECRET-VALUE", ""))
                      + "</table:shapes>"))),
          "redacted text remains in the chart title");
  refused("a foreign OLE object",
          embedding_fodt(
              "<draw:frame draw:name=\"Foreign1\" text:anchor-type=\"as-char\" "
              "svg:width=\"4cm\" svg:height=\"2cm\"><draw:object-ole>"
              "<office:binary-data>" + base64(foreign_ole_storage())
              + "</office:binary-data></draw:object-ole></draw:frame>"),
          "embedded object 0");
  {
    // The same objects without the text do not block the redaction.
    std::vector<std::string> payloads;
    auto clean = run_with_extras(
        "pdf", "fodt",
        embedding_fodt(object_frame(
            "Calc1",
            spreadsheet_document(
                "Clean", "<table:shapes>"
                             + object_frame("InnerChart",
                                            chart_document("Sales", "Quarterly"))
                             + "</table:shapes>"))),
        body, &payloads);
    require(clean.kind == grlibre::WorkerOutcome::Kind::kOk,
            "clean nested objects do not block the redaction: " + clean.detail);
  }

  // Links on an image and on a text frame, which the PDF export writes as
  // link annotations, and a form control's label and help text.
  const std::string links = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 xmlns:ooo="http://openoffice.org/2004/office"
 xmlns:form="urn:oasis:names:tc:opendocument:xmlns:form:1.0"
 office:version="1.3"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:style style:name="gr1" style:family="graphic"/>
 </office:automatic-styles>
 <office:body>
  <office:text>
   <office:forms form:automatic-focus="false" form:apply-design-mode="false">
    <form:form form:name="Form" form:control-implementation="ooo:com.sun.star.form.component.Form">
     <form:checkbox form:name="Box" form:control-implementation="ooo:com.sun.star.form.component.CheckBox" xml:id="control1" form:id="control1" form:label="Label SECRET-VALUE">
      <form:properties>
       <form:property form:property-name="HelpText" office:value-type="string" office:string-value="Help SECRET-VALUE"/>
      </form:properties>
     </form:checkbox>
    </form:form>
   </office:forms>
   <text:p>Mail SECRET-VALUE about the picture.</text:p>
   <text:p><draw:a xlink:type="simple" xlink:href="mailto:SECRET-VALUE@example.com"><draw:frame draw:name="LinkedImage" text:anchor-type="as-char" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image></draw:frame></draw:a> linked image.</text:p>
   <text:p><draw:a xlink:type="simple" xlink:href="https://example.com/SECRET-VALUE/frame"><draw:frame draw:name="LinkedFrame" text:anchor-type="paragraph" svg:width="6cm" svg:height="1cm"><draw:text-box><text:p>Plain frame text.</text:p></draw:text-box></draw:frame></draw:a>Linked frame anchor.</text:p>
   <text:p><draw:control draw:style-name="gr1" draw:control="control1" text:anchor-type="as-char" svg:width="6cm" svg:height="0.8cm"/> form control.</text:p>
  </office:text>
 </office:body>
</office:document>
)";
  officev1::StreamOptions mail;
  mail.add_redact_spans()->set_char_start(5);
  mail.mutable_redact_spans(0)->set_char_end(17);
  {
    std::vector<std::string> payloads;
    auto outcome = run("pdf", "fodt", links, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "unredacted links pdf ok: " + outcome.detail);
    const std::string pdf = fold_pdf(payloads);
    require(pdf.contains("mailto:SECRET-VALUE@example.com")
                && pdf.contains("example.com/SECRET-VALUE/frame"),
            "the unredacted PDF links the image and the frame");
    require(pdf_text(pdf).contains("Label SECRET-VALUE"),
            "the unredacted PDF shows the form control's label");
    std::vector<std::string> pages_payloads;
    auto pages = run("pages", "fodt", links, &pages_payloads);
    require(pages.kind == grlibre::WorkerOutcome::Kind::kOk,
            "unredacted links pages ok: " + pages.detail);
    require(typed_event_text(pages_payloads).contains("Label SECRET-VALUE"),
            "the unredacted stream carries the form control's label");
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pdf", "fodt", links, mail, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted links pdf ok: " + outcome.detail);
    const std::string pdf = fold_pdf(payloads);
    require(!pdf.contains("SECRET-VALUE"),
            "no link annotation of the redacted PDF names the text");
    require(pdf.contains("@example.com") && pdf.contains("/frame"),
            "the links stay, rewritten");
    const std::string text = pdf_text(pdf);
    require(!text.contains("SECRET-VALUE") && text.contains("Label "),
            "the form control's label is redacted, got: " + text);
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", links, mail, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "redacted links pages ok: " + outcome.detail);
    require(!typed_event_text(payloads).contains("SECRET-VALUE"),
            "no typed event carries the form control's label");
  }

  // Spans count code points: two emoji before the name are two, not four
  // UTF-16 units, and a span over the emoji covers both of them whole.
  const std::string astral = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body><office:text>
  <text:p>Emoji 😀😀 then SECRET-VALUE here.</text:p>
 </office:text></office:body>
</office:document>
)";
  officev1::StreamOptions spans;
  spans.add_redact_spans()->set_char_start(6);
  spans.mutable_redact_spans(0)->set_char_end(8);
  spans.add_redact_spans()->set_char_start(14);
  spans.mutable_redact_spans(1)->set_char_end(26);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pages", "fodt", astral, spans, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "non-BMP redaction ok: " + outcome.detail);
  const std::string text = all_paragraph_text(fold_pages(payloads));
  require(text.contains("Emoji ██ then ████████████ here."),
          "the spans covered the emoji and the name exactly, got: " + text);
}

// The PDF page range: a multi-page document exported 1:1 yields exactly
// one page.
void verify_pdf_page_range() {
  std::string doc;
  for (int line = 0; line < 200; line++) {
    doc += "Line " + std::to_string(line) + " pads the document out.\n";
  }
  std::vector<std::string> full_payloads;
  auto full_outcome = run("pdf", "txt", doc, &full_payloads);
  require(full_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "full pdf ok: " + full_outcome.detail);
  std::vector<std::string> full_pages = rasterize_pdf(fold_pdf(full_payloads));
  require(full_pages.size() >= 2, "padded document spans multiple pages");

  officev1::StreamOptions extras;
  extras.set_first_page(1);
  extras.set_last_page(1);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pdf", "txt", doc, extras, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "ranged pdf ok: " + outcome.detail);
  std::vector<std::string> pages = rasterize_pdf(fold_pdf(payloads));
  require(pages.size() == 1, "1:1 range exports exactly one page, got "
                                 + std::to_string(pages.size()));

  // A range with only a first page runs through the real end of the
  // document, however long: no page number stands in for "the end".
  require(grlibre::pdf_page_range(5, 0) == "5-",
          "an open-ended range has no last page, got "
              + grlibre::pdf_page_range(5, 0));
  require(grlibre::pdf_page_range(0, 3) == "1-3" &&
              grlibre::pdf_page_range(2, 4) == "2-4" &&
              grlibre::pdf_page_range(0, 0).empty(),
          "closed ranges and the whole document are unchanged");
  extras.set_first_page(2);
  extras.set_last_page(0);
  std::vector<std::string> tail_payloads;
  auto tail = run_with_extras("pdf", "txt", doc, extras, &tail_payloads);
  require(tail.kind == grlibre::WorkerOutcome::Kind::kOk,
          "open-ended pdf ok: " + tail.detail);
  require(rasterize_pdf(fold_pdf(tail_payloads)).size() == full_pages.size() - 1,
          "an open-ended range from page 2 exports every page after the "
          "first");
}

// skip_hidden on the pdf path. The office core's pdf filter never exports
// the hidden sheet, flag or no flag; what skip_hidden adds is a
// DocumentInfo that describes only the visible set, so page_count matches
// the PDF instead of counting sheets the PDF does not contain.
void verify_pdf_skip_hidden() {
  {
    std::vector<std::string> payloads;
    auto outcome = run("pdf", "fods", kTwoSheetFods, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "default pdf ok: " + outcome.detail);
    require(pdf_info(payloads).page_count() == 2,
            "default DocumentInfo counts the hidden sheet");
    require(rasterize_pdf(fold_pdf(payloads)).size() == 1,
            "pdf filter omits the hidden sheet by default");
  }
  {
    officev1::StreamOptions extras;
    extras.set_skip_hidden(true);
    std::vector<std::string> payloads;
    auto outcome =
        run_with_extras("pdf", "fods", kTwoSheetFods, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "skip_hidden pdf ok: " + outcome.detail);
    require(pdf_info(payloads).page_count() == 1,
            "skip_hidden DocumentInfo matches the exported PDF");
    require(rasterize_pdf(fold_pdf(payloads)).size() == 1,
            "skip_hidden PDF has one page");
  }
}

// Sheet visibility and used-range cropping on a flat ODS with a hidden
// second sheet and data away from A1.
void verify_sheet_visibility_and_used_range() {
  const std::string doc = kTwoSheetFods;
  std::vector<std::string> default_payloads;
  auto default_outcome = run("pages", "fods", doc, &default_payloads);
  require(default_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "fods renders ok: " + default_outcome.detail);
  PagesRun everything = fold_pages(default_payloads);
  require(everything.info.page_count() == 2, "both sheets are pages");

  {
    officev1::StreamOptions extras;
    extras.set_skip_hidden(true);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fods", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "skip_hidden renders ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(run.info.page_count() == 1, "hidden sheet dropped from pages");
    require(run.pages.size() == 1, "one page image painted");
  }
  {
    officev1::StreamOptions extras;
    extras.set_paint_used_range(true);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fods", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "used range renders ok: " + outcome.detail);
    PagesRun run = fold_pages(payloads);
    require(!run.info.page_rects().empty(), "used-range page rect present");
    // Data sits at C5, so the crop's origin must shift right and down
    // past the empty leading columns and rows.
    require(run.info.page_rects(0).x_twips() > 0,
            "used range shifts the crop origin right");
    require(run.info.page_rects(0).y_twips() > 0,
            "used range shifts the crop origin down");
    require(run.info.page_rects(0).width_twips()
                < everything.info.page_rects(0).width_twips(),
            "used range narrows the painted sheet");
  }
}

// skip_hidden and paint_used_range are applied or the render is refused,
// never accepted and quietly dropped. When the parts cannot be described at
// all, or one sheet's visibility or used range cannot be read, the worker
// cannot tell a hidden sheet from a shown one (or where the used cells
// are), so it refuses before anything is emitted instead of painting the
// hidden sheet under STATE_OK. The same faults leave a request that set
// neither option alone.
void verify_unreadable_parts_refuse_the_options() {
  const std::string doc = kTwoSheetFods;
  struct Case {
    const char* fault;
    bool skip_hidden;
    bool paint_used_range;
    const char* names;
  };
  const Case cases[] = {
      {"describe-parts-no-model", true, false, "skip_hidden"},
      {"describe-parts-visibility-throws", true, false, "skip_hidden"},
      {"describe-parts-no-model", false, true, "paint_used_range"},
      {"describe-parts-used-range-throws", false, true, "paint_used_range"},
  };
  for (const Case& c : cases) {
    const std::string name = std::string(c.fault) + " with " + c.names;
    FaultScope scope(c.fault);
    officev1::StreamOptions extras;
    extras.set_skip_hidden(c.skip_hidden);
    extras.set_paint_used_range(c.paint_used_range);
    std::vector<std::string> payloads;
    std::string refusal;
    auto outcome = run_with_extras("pages", "fods", doc, extras, &payloads,
                                   "all", &refusal);
    require(payloads.empty(),
            name + ": nothing is emitted, got "
                + std::to_string(payloads.size()) + " events");
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOptionRefused,
            name + ": the worker refuses the option, got: " + outcome.detail);
    require(refusal.contains(c.names),
            name + ": the refusal names the option, got: " + refusal);

    std::vector<std::string> plain;
    auto plain_outcome = run("pages", "fods", doc, &plain);
    PagesRun plain_run = fold_pages(plain);
    require(plain_outcome.kind == grlibre::WorkerOutcome::Kind::kOk &&
                plain_run.pages.size() == 2 && plain_run.got_status,
            name + ": a request with neither option still renders both "
                "sheets: " + plain_outcome.detail);
  }
  // A used range that cannot be read does not stop skip_hidden, which
  // needs only the visibility.
  {
    FaultScope scope("describe-parts-used-range-throws");
    officev1::StreamOptions extras;
    extras.set_skip_hidden(true);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fods", doc, extras, &payloads);
    PagesRun run = fold_pages(payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk &&
                run.pages.size() == 1,
            "skip_hidden needs no used range: " + outcome.detail);
  }
}

// A page image names the sheet it shows, not its place among the pages
// that were painted: with the hidden middle sheet left out, the last
// sheet's image still carries the last sheet's ordinal, the one its Sheet
// event and its rows carry, so image and typed content join on it.
void verify_skip_hidden_keeps_sheet_ordinals() {
  officev1::StreamOptions extras;
  extras.set_skip_hidden(true);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pages", "fods", kHiddenMiddleSheetFods,
                                 extras, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "hidden-middle fods renders ok: " + outcome.detail);
  PagesRun run = fold_pages(payloads);
  std::vector<int> sheet_ordinals;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "pages event parses");
    if (event.has_sheet()) sheet_ordinals.push_back(event.sheet().index());
  }
  require(sheet_ordinals == std::vector<int>({0, 1, 2}),
          "typed content still covers all three sheets");
  require(run.info.page_count() == 2 && run.pages.size() == 2,
          "the hidden sheet is not painted");
  require(run.pages[0].index() == 0,
          "the first sheet's image carries ordinal 0");
  require(run.pages[1].index() == 2,
          "the last sheet's image carries its own ordinal 2, not the hidden "
          "sheet's, got " + std::to_string(run.pages[1].index()));
  require(run.info.page_rects_size() == 2 &&
              run.info.page_rects(0).has_page_index() &&
              run.info.page_rects(0).page_index() == 0 &&
              run.info.page_rects(1).has_page_index() &&
              run.info.page_rects(1).page_index() == 2,
          "each page rectangle names the page it lays out");

  // Folded into a Document, the last sheet's table sits on the page that
  // holds its own image and its own size; the hidden sheet has no image.
  grlibre::DoclingMapper mapper;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "pages event parses");
    mapper.consume(event);
  }
  const auto& document = mapper.document();
  require(document.pages().contains(1) && document.pages().contains(3),
          "the two painted sheets are pages 1 and 3");
  require(!document.pages().contains(2) ||
              document.pages().at(2).image().data().empty(),
          "the hidden sheet's page holds no image");
  const auto& last_page = document.pages().at(3);
  require(!last_page.image().data().empty(), "page 3 holds an image");
  require(last_page.size().width() ==
              static_cast<double>(run.info.page_rects(1).width_twips()) &&
              last_page.size().height() ==
                  static_cast<double>(run.info.page_rects(1).height_twips()),
          "page 3 has the last sheet's size");
  bool last_table_on_page_3 = false;
  for (const auto& table : document.tables()) {
    for (const auto& cell : table.data().table_cells()) {
      if (cell.text() == "last data") {
        last_table_on_page_3 =
            table.prov_size() > 0 && table.prov(0).page_no() == 3;
      }
    }
  }
  require(last_table_on_page_3,
          "the last sheet's table is on the page that shows it");
}

// Notes pages ride behind their slides as extra page images.
void verify_notes_pages() {
  const std::string doc = kNotesFodp;
  std::vector<std::string> default_payloads;
  auto default_outcome = run("pages", "fodp", doc, &default_payloads);
  require(default_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "fodp renders ok: " + default_outcome.detail);
  PagesRun slides_only = fold_pages(default_payloads);
  require(slides_only.info.page_count() == 1, "one slide by default");

  officev1::StreamOptions extras;
  extras.set_include_notes_pages(true);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pages", "fodp", doc, extras, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "notes render ok: " + outcome.detail);
  PagesRun run = fold_pages(payloads);
  require(run.info.page_count() == 2, "slide plus its notes page");
  require(run.pages.size() == 2, "both pages painted");
  require(run.pages[0].png() != run.pages[1].png(),
          "notes page differs from its slide");
  // A notes page follows every slide: the slide count plus its slide's
  // ordinal, and its rectangle says the same.
  require(run.pages[0].index() == 0 && run.pages[1].index() == 1,
          "the slide is page 0 and its notes page is page 1");
  require(run.info.page_rects_size() == 2 &&
              run.info.page_rects(0).page_index() == 0 &&
              run.info.page_rects(1).page_index() == 1,
          "the notes page's rectangle names it");
}

// Tracked-change display resolves before extraction: FINAL keeps the
// tracked insertion, ORIGINAL rejects it.
void verify_tracked_change_display() {
  const std::string doc = kTrackedChangeFodt;
  {
    officev1::StreamOptions extras;
    extras.set_tracked_changes(officev1::TRACKED_CHANGE_DISPLAY_FINAL);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", doc, extras, &payloads, "3");
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "final display renders ok: " + outcome.detail);
    std::string text = all_paragraph_text(fold_pages(payloads));
    require(text.contains("INSERTED"),
            "FINAL keeps the tracked insertion");
  }
  {
    officev1::StreamOptions extras;
    extras.set_tracked_changes(officev1::TRACKED_CHANGE_DISPLAY_ORIGINAL);
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", doc, extras, &payloads, "3");
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "original display renders ok: " + outcome.detail);
    std::string text = all_paragraph_text(fold_pages(payloads));
    require(!text.contains("INSERTED"),
            "ORIGINAL rejects the tracked insertion");
    require(text.contains("Alpha"),
            "ORIGINAL keeps the stored text");
  }
}

// Each page names the page style the layout put on it, not the style a
// header block belongs to: a two-style document reports two different names
// on its two pages, both of them declared in the page style catalogue, and
// the fold lands them on the pages.
void verify_per_page_style() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kTwoPageStyleFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "two-style document renders ok: " + outcome.detail);
  PagesRun pages_run = fold_pages(payloads);
  require(pages_run.pages.size() == 2, "the style change opened a second page");
  require(pages_run.pages[0].page_style() == "First Page",
          "the first page is on the first-page style, not "
          + pages_run.pages[0].page_style());
  require(pages_run.pages[0].page_style() != pages_run.pages[1].page_style(),
          "the two pages name different page styles");
  require(pages_run.pages[1].page_style() == "Standard",
          "the page after the break is on the default page style, not "
          + pages_run.pages[1].page_style());
  // Every name a page carries has to be one of the declarations, or nothing
  // downstream can resolve it into a geometry.
  for (const officev1::PageImage& page : pages_run.pages) {
    bool declared = false;
    for (const officev1::PageStyleInfo& style : pages_run.page_styles) {
      if (style.name() == page.page_style()) declared = true;
    }
    require(declared, "page " + std::to_string(page.index() + 1)
                          + " names a declared page style");
  }

  grlibre::DoclingMapper mapper;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "page style event parses");
    mapper.consume(event);
  }
  require(mapper.finished(), "mapper consumed the terminal status");
  const auto& document = mapper.document();
  require(document.pages().contains(1) && document.pages().contains(2),
          "both pages folded");
  require(document.pages().at(1).style_name() == pages_run.pages[0].page_style(),
          "the first page keeps its style name through the fold");
  require(document.pages().at(2).style_name() == "Standard",
          "the second page keeps its style name through the fold");
  for (const std::string& warning : mapper.warnings()) {
    require(!warning.contains("style catalogue does not declare"),
            "every folded page style resolves into the catalogue: " + warning);
  }

  // The other document classes answer per part, not per page: a sheet names
  // its own page style, a slide names its master, and a notes page has
  // neither.
  {
    std::vector<std::string> sheets;
    auto sheet_outcome = run("pages", "fods", kTwoSheetFods, &sheets);
    require(sheet_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "sheets render ok: " + sheet_outcome.detail);
    PagesRun sheet_run = fold_pages(sheets);
    require(sheet_run.pages.size() == 2, "one page image per sheet");
    for (const officev1::PageImage& page : sheet_run.pages) {
      require(page.page_style() == "Default",
              "a sheet names its own page style, not "
              + page.page_style());
    }
  }
  {
    officev1::StreamOptions extras;
    extras.set_include_notes_pages(true);
    std::vector<std::string> slides;
    auto slide_outcome =
        run_with_extras("pages", "fodp", kNotesFodp, extras, &slides);
    require(slide_outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "slides render ok: " + slide_outcome.detail);
    PagesRun slide_run = fold_pages(slides);
    require(slide_run.pages.size() == 2, "the slide and its notes page");
    require(slide_run.pages[0].page_style() == "Default",
            "a slide names its master, not " + slide_run.pages[0].page_style());
    require(slide_run.pages[1].page_style().empty(),
            "a notes page has no page style of its own");
  }
}

// The form fields of a pages-mode run, by name; a draw-page control is
// keyed by its own name too.
std::map<std::string, officev1::FormField> form_fields_of(
    const std::vector<std::string>& payloads) {
  std::map<std::string, officev1::FormField> fields;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "pages event parses");
    if (event.has_form_field()) {
      fields[event.form_field().name()] = event.form_field();
    }
  }
  return fields;
}

// form_values and tracked_changes are applied or the render is refused,
// never accepted and quietly dropped. Values that name real fields land in
// the document the pages and the typed events come from. A name no field
// carries, a value the field cannot take, a document the worker cannot
// reach, and a tracked-change command with nothing to dispatch it each
// refuse the request before anything is emitted, naming what failed.
void verify_options_are_applied_or_refused() {
  const std::string doc = kMarkedFodt;
  {
    std::vector<std::string> payloads;
    auto outcome = run("pages", "fodt", doc, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "the form document renders: " + outcome.detail);
    auto fields = form_fields_of(payloads);
    require(fields["txt1"].text() == "filled value" &&
                fields["check1"].checked() && fields["CB1"].checked(),
            "the stored form values are the starting point");
  }
  {
    officev1::StreamOptions extras;
    auto add = [&](const char* name, const char* value) {
      officev1::FormFillValue* fill = extras.add_form_values();
      fill->set_name(name);
      fill->set_value(value);
    };
    add("txt1", "typed by the caller");
    add("check1", "false");
    add("CB1", "false");
    std::vector<std::string> payloads;
    auto outcome = run_with_extras("pages", "fodt", doc, extras, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "form values that name real fields render: " + outcome.detail);
    auto fields = form_fields_of(payloads);
    require(fields["txt1"].text() == "typed by the caller",
            "the text fieldmark holds the written text, got: "
                + fields["txt1"].text());
    require(!fields["check1"].checked(),
            "the checkbox fieldmark is unchecked");
    require(!fields["CB1"].checked(), "the checkbox control is unchecked");
  }

  struct Refusal {
    const char* what;
    const char* fault;
    const char* field;
    const char* value;
    officev1::TrackedChangeDisplay display;
    const char* names;
  };
  const Refusal refusals[] = {
      {"a name no field carries", nullptr, "no-such-field", "ignored",
       officev1::TRACKED_CHANGE_DISPLAY_UNSPECIFIED, "no-such-field"},
      {"a checkbox value that is no flag", nullptr, "check1", "maybe",
       officev1::TRACKED_CHANGE_DISPLAY_UNSPECIFIED, "check1"},
      {"a control value that is no flag", nullptr, "CB1", "maybe",
       officev1::TRACKED_CHANGE_DISPLAY_UNSPECIFIED, "CB1"},
      {"form values with no reachable document", "document-options-no-model",
       "txt1", "x", officev1::TRACKED_CHANGE_DISPLAY_UNSPECIFIED,
       "form_values"},
      {"tracked changes with no reachable document",
       "document-options-no-model", nullptr, nullptr,
       officev1::TRACKED_CHANGE_DISPLAY_FINAL, "tracked_changes"},
      {"tracked changes with no dispatcher", "tracked-changes-no-dispatcher",
       nullptr, nullptr, officev1::TRACKED_CHANGE_DISPLAY_ORIGINAL,
       "tracked_changes"},
  };
  for (const Refusal& refusal : refusals) {
    const std::string what = refusal.what;
    officev1::StreamOptions extras;
    if (refusal.field != nullptr) {
      officev1::FormFillValue* fill = extras.add_form_values();
      fill->set_name(refusal.field);
      fill->set_value(refusal.value);
    }
    extras.set_tracked_changes(refusal.display);
    std::vector<std::string> payloads;
    std::string reason;
    grlibre::WorkerOutcome outcome;
    if (refusal.fault != nullptr) {
      FaultScope scope(refusal.fault);
      outcome = run_with_extras("pages", "fodt", doc, extras, &payloads, "all",
                                &reason);
    } else {
      outcome = run_with_extras("pages", "fodt", doc, extras, &payloads, "all",
                                &reason);
    }
    require(payloads.empty(),
            what + ": nothing is emitted, got "
                + std::to_string(payloads.size()) + " events");
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOptionRefused,
            what + ": the worker refuses the request, got: " + outcome.detail);
    require(reason.contains(refusal.names),
            what + ": the refusal names what failed, got: " + reason);
  }
  // The same document without options is untouched by those faults.
  for (const char* fault :
       {"document-options-no-model", "tracked-changes-no-dispatcher"}) {
    FaultScope scope(fault);
    std::vector<std::string> payloads;
    auto outcome = run_with_parts("pages", "fodt", doc, "1", &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            std::string(fault) + ": a request with no options renders: "
                + outcome.detail);
  }
}

// A document whose reader-visible text comes largely from fields, whose
// picture carries alt text, and whose table is vertically merged: the three
// places a text walk used to lose content outright.
const char kFieldsFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:font-face-decls>
  <style:font-face style:name="Liberation Mono" svg:font-family="'Liberation Mono'" style:font-family-generic="modern" style:font-pitch="fixed"/>
 </office:font-face-decls>
 <office:automatic-styles>
  <style:style style:name="SUP" style:family="text">
   <style:text-properties style:text-position="super 58%"/>
  </style:style>
  <style:style style:name="DE" style:family="text">
   <style:text-properties fo:language="de" fo:country="DE"/>
  </style:style>
  <style:style style:name="HL" style:family="text">
   <style:text-properties fo:background-color="#ffff00" style:text-overline-style="solid"/>
  </style:style>
  <style:style style:name="SC" style:family="text">
   <style:text-properties fo:font-variant="small-caps" style:font-name="Liberation Mono"/>
  </style:style>
 </office:automatic-styles>
 <office:body><office:text>
  <text:p>Page <text:page-number text:select-page="current">1</text:page-number> of the report.</text:p>
  <text:p>File <text:file-name text:display="full">C:\\old\\report.odt</text:file-name> and <text:file-name text:display="name">report</text:file-name>.</text:p>
  <text:p>See <text:bookmark-ref text:reference-format="text" text:ref-name="mark1">Target</text:bookmark-ref> below.</text:p>
  <text:p>E = mc<text:span text:style-name="SUP">2</text:span> und <text:span text:style-name="DE">Wasser</text:span>. <text:span text:style-name="SC">caps</text:span> <text:span text:style-name="HL">lit</text:span></text:p>
  <text:p><text:bookmark-start text:name="mark1"/>Target section<text:bookmark-end text:name="mark1"/></text:p>
  <table:table table:name="Merged">
   <table:table-column table:number-columns-repeated="2"/>
   <table:table-row>
    <table:table-cell table:number-rows-spanned="2"><text:p>spanning</text:p></table:table-cell>
    <table:table-cell><text:p>right one</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:covered-table-cell/>
    <table:table-cell><text:p>right two</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell table:number-columns-spanned="2"><text:p>wide</text:p></table:table-cell>
    <table:covered-table-cell/>
   </table:table-row>
  </table:table>
  <text:p><draw:frame draw:name="Img2" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image><svg:title>Revenue chart</svg:title><svg:desc>Quarterly revenue, rising</svg:desc></draw:frame></text:p>
 </office:text></office:body>
</office:document>
)";

// A flat ODT whose table has a three-cell header over five columns: the
// docx shape whose cell names count per row. Its last two rows open with a
// block merged across two columns and two rows, so the second of them names
// only the cells beside the covered block ("B5" is the third column's box).
// A second table ends in a column a fraction of a percent wide, the shape a
// Word gridAfter leaves.
const char kGridFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:style style:name="Narrow" style:family="table">
   <style:table-properties style:width="10.02cm" table:align="left"/>
  </style:style>
  <style:style style:name="NarrowWide" style:family="table-column">
   <style:table-column-properties style:column-width="5cm"/>
  </style:style>
  <style:style style:name="NarrowThin" style:family="table-column">
   <style:table-column-properties style:column-width="0.02cm"/>
  </style:style>
 </office:automatic-styles>
 <office:body><office:text>
  <text:p>Complex table.</text:p>
  <table:table table:name="Grid">
   <table:table-column table:number-columns-repeated="5"/>
   <table:table-row>
    <table:table-cell><text:p></text:p></table:table-cell>
    <table:table-cell table:number-columns-spanned="2"><text:p>May 2012</text:p></table:table-cell>
    <table:covered-table-cell/>
    <table:table-cell table:number-columns-spanned="2"><text:p>September 2010</text:p></table:table-cell>
    <table:covered-table-cell/>
   </table:table-row>
   <table:table-row>
    <table:table-cell><text:p>Screen Reader</text:p></table:table-cell>
    <table:table-cell><text:p>Responses</text:p></table:table-cell>
    <table:table-cell><text:p>Share</text:p></table:table-cell>
    <table:table-cell><text:p>Responses</text:p></table:table-cell>
    <table:table-cell><text:p>Share</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell><text:p>JAWS</text:p></table:table-cell>
    <table:table-cell><text:p>853</text:p></table:table-cell>
    <table:table-cell><text:p>49%</text:p></table:table-cell>
    <table:table-cell><text:p>727</text:p></table:table-cell>
    <table:table-cell><text:p>59%</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:table-cell table:number-columns-spanned="2" table:number-rows-spanned="2"><text:p>block</text:p></table:table-cell>
    <table:covered-table-cell/>
    <table:table-cell><text:p>c4</text:p></table:table-cell>
    <table:table-cell><text:p>d4</text:p></table:table-cell>
    <table:table-cell><text:p>e4</text:p></table:table-cell>
   </table:table-row>
   <table:table-row>
    <table:covered-table-cell table:number-columns-repeated="2"/>
    <table:table-cell><text:p>c5</text:p></table:table-cell>
    <table:table-cell><text:p>d5</text:p></table:table-cell>
    <table:table-cell><text:p>e5</text:p></table:table-cell>
   </table:table-row>
  </table:table>
  <table:table table:name="Narrow" table:style-name="Narrow">
   <table:table-column table:style-name="NarrowWide" table:number-columns-repeated="2"/>
   <table:table-column table:style-name="NarrowThin"/>
   <table:table-row>
    <table:table-cell><text:p>left</text:p></table:table-cell>
    <table:table-cell><text:p>right</text:p></table:table-cell>
    <table:table-cell><text:p></text:p></table:table-cell>
   </table:table-row>
  </table:table>
 </office:text></office:body>
</office:document>
)";

// A flat ODT whose header holds a logo and a text frame, with one more
// image in the body.
const char kHeaderObjectsFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0"
 xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:automatic-styles>
  <style:page-layout style:name="pm1">
   <style:page-layout-properties fo:page-width="21cm" fo:page-height="29.7cm"
    fo:margin-top="1cm" fo:margin-bottom="2cm" fo:margin-left="2cm" fo:margin-right="2cm"/>
   <style:header-style><style:header-footer-properties fo:min-height="2cm"/></style:header-style>
  </style:page-layout>
 </office:automatic-styles>
 <office:master-styles>
  <style:master-page style:name="Standard" style:page-layout-name="pm1">
   <style:header><text:p>Letterhead<draw:frame draw:name="HeaderLogo" text:anchor-type="paragraph" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image></draw:frame><draw:frame draw:name="HeaderBox" text:anchor-type="paragraph" svg:x="8cm" svg:width="4cm" svg:height="1cm"><draw:text-box><text:p>boxed</text:p></draw:text-box></draw:frame></text:p></style:header>
  </style:master-page>
 </office:master-styles>
 <office:body><office:text>
  <text:p>Body text.<draw:frame draw:name="BodyImage" text:anchor-type="paragraph" svg:width="1cm" svg:height="1cm"><draw:image><office:binary-data>iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==</office:binary-data></draw:image></draw:frame></text:p>
 </office:text></office:body>
</office:document>
)";

void verify_header_objects_are_flagged() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kHeaderObjectsFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "header objects fodt renders ok: " + outcome.detail);
  std::map<std::string, bool> flagged;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "header objects event parses");
    if (event.has_embedded_image()) {
      flagged[event.embedded_image().name()] = event.embedded_image().in_header_footer();
    }
    if (event.has_text_frame()) {
      flagged[event.text_frame().name()] = event.text_frame().in_header_footer();
    }
  }
  require(flagged.count("HeaderLogo") && flagged["HeaderLogo"],
          "an image anchored in the header is flagged");
  require(flagged.count("HeaderBox") && flagged["HeaderBox"],
          "a frame anchored in the header is flagged");
  require(flagged.count("BodyImage") && !flagged["BodyImage"],
          "an image anchored in the body is not");
}

void verify_table_grid_from_column_separators() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kGridFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "grid fodt renders ok: " + outcome.detail);
  bool seen = false;
  bool narrow_seen = false;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "grid event parses");
    if (!event.has_table()) continue;
    const officev1::TableData& table = event.table();
    std::map<std::string, const officev1::TableCellData*> by_name;
    for (const officev1::TableCellData& cell : table.cells()) by_name[cell.name()] = &cell;
    if (table.index() == 1) {
      narrow_seen = true;
      require(table.columns() == 3,
              "a column a fraction of a percent wide is still a column, got " +
                  std::to_string(table.columns()));
      require(by_name.count("C1") && by_name["C1"]->column() == 2 &&
                  by_name["C1"]->column_span() == 1,
              "the narrow last cell sits inside the grid");
      continue;
    }
    seen = true;
    require(table.rows() == 5 && table.columns() == 5,
            "the grid is 5x5, got " + std::to_string(table.rows()) + "x" +
                std::to_string(table.columns()));
    require(by_name.count("A4") && by_name["A4"]->column() == 0 &&
                by_name["A4"]->column_span() == 2 && by_name["A4"]->row_span() == 2,
            "the merged block spans two columns and two rows");
    const officev1::TableCellData* beside = nullptr;
    for (const officev1::TableCellData& cell : table.cells()) {
      if (cell.text() == "c5") beside = &cell;
    }
    require(beside != nullptr && beside->row() == 4 && beside->column() == 2 &&
                beside->column_span() == 1,
            "a cell beside a covered block keeps its own column, got " +
                (beside == nullptr ? std::string("none")
                                   : beside->name() + " at column " +
                                         std::to_string(beside->column())));
    require(by_name.count("B1") && by_name["B1"]->column() == 1 &&
                by_name["B1"]->column_span() == 2 && by_name["B1"]->text() == "May 2012",
            "the first header cell spans columns 1-2");
    require(by_name.count("C1") && by_name["C1"]->column() == 3 &&
                by_name["C1"]->column_span() == 2,
            "the second header cell spans columns 3-4");
    require(by_name.count("E2") && by_name["E2"]->column() == 4 &&
                by_name["E2"]->column_span() == 1 && by_name["E2"]->text() == "Share",
            "a full row keeps one cell per column");
    require(by_name.count("A1") && by_name["A1"]->column() == 0 &&
                by_name["A1"]->column_span() == 1,
            "the empty corner cell stays one column wide");
  }
  require(seen, "the grid table was emitted");
  require(narrow_seen, "the narrow-column table was emitted");
}

void verify_field_and_structure_content() {
  std::vector<std::string> payloads;
  auto outcome = run("pages", "fodt", kFieldsFodt, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "fields fodt renders ok: " + outcome.detail);
  bool page_field_ok = false;
  bool reference_field_ok = false;
  bool superscript_ok = false;
  bool language_ok = false;
  bool caps_ok = false;
  bool highlight_ok = false;
  bool alt_text_ok = false;
  bool merge_anchor_ok = false;
  bool merge_wide_ok = false;
  std::vector<std::string> file_names;
  bool offsets_monotonic = true;
  int64_t next_offset = 0;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "fields event parses");
    switch (event.event_case()) {
      case officev1::StreamPagesResponse::kParagraph: {
        for (const officev1::TextRun& run : event.paragraph().runs()) {
          if (run.char_offset() >= 0) {
            // Field runs are part of the annotation text space, so the
            // offsets stay contiguous across them.
            offsets_monotonic =
                offsets_monotonic && run.char_offset() == next_offset;
            next_offset = run.char_offset() + run.char_length();
          }
          if (run.field_code() == "FileName") file_names.push_back(run.text());
          if (run.field_code() == "PageNumber") {
            page_field_ok = !run.text().empty() && run.char_length() > 0;
          }
          if (run.field_code() == "GetReference") {
            reference_field_ok =
                run.field_target() == "mark1" && !run.text().empty();
          }
          if (run.text() == "2" && run.escapement() > 0) superscript_ok = true;
          if (run.text() == "Wasser" && run.language() == "de-DE") {
            language_ok = true;
          }
          if (run.text() == "caps" && run.small_caps() && run.monospace()) {
            caps_ok = true;
          }
          if (run.text() == "lit" && run.overline() &&
              run.highlight_rgb() == 0xffff00) {
            highlight_ok = true;
          }
        }
        // Paragraphs are separated by one newline in the same space.
        if (event.paragraph().char_offset() >= 0) next_offset++;
        break;
      }
      case officev1::StreamPagesResponse::kEmbeddedImage:
        if (event.embedded_image().name() == "Img2") {
          alt_text_ok =
              event.embedded_image().description() == "Quarterly revenue, rising"
              && event.embedded_image().title() == "Revenue chart";
        }
        break;
      case officev1::StreamPagesResponse::kTable:
        for (const officev1::TableCellData& cell : event.table().cells()) {
          if (cell.name() == "A1") merge_anchor_ok = cell.row_span() == 2;
          if (cell.name() == "A3") merge_wide_ok = cell.column_span() == 2;
        }
        break;
      default:
        break;
    }
  }
  require(page_field_ok,
          "a page number field contributes its rendered text as a run");
  require(reference_field_ok,
          "a cross-reference field names the anchor it points at");
  require(offsets_monotonic,
          "field runs keep the annotation text space contiguous");
  require(superscript_ok, "a superscript run reports its escapement");
  require(language_ok, "a run in another language reports its locale");
  require(caps_ok, "a run reports its case mapping and font pitch");
  require(highlight_ok, "a run reports its highlight and its overline");
  require(alt_text_ok, "an image reports its title and alt text");
  require(merge_anchor_ok, "a vertical merge anchor reports its row span");
  require(merge_wide_ok, "a horizontal merge reports its column span");
  // The worker loads a copy named doc.<ext> in its work dir; a file-name
  // field prints the upload's name (here none was staged, so the copy's
  // bare name), never the work dir path.
  require(file_names == std::vector<std::string>{"doc.fodt", "doc"},
          "file-name fields print the document's name without the work dir");
}

// A spreadsheet page is its whole used sheet, so one far-away cell makes a
// page millions of twips tall. Spreadsheet SVG pages fall back to a painted
// raster wrapped in SVG, and that raster must obey the same per-side pixel
// bound as plain raster pages instead of sizing its buffer from the sheet's
// twips extent (here tens of gigabytes at the requested 96 dpi).
void verify_svg_fallback_raster_is_clamped() {
  const std::string tall_sheet = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
 <office:body>
  <office:spreadsheet>
   <table:table table:name="Tall">
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>top</text:p></table:table-cell>
    </table:table-row>
    <table:table-row table:number-rows-repeated="299998">
     <table:table-cell/>
    </table:table-row>
    <table:table-row>
     <table:table-cell office:value-type="string"><text:p>bottom</text:p></table:table-cell>
    </table:table-row>
   </table:table>
  </office:spreadsheet>
 </office:body>
</office:document>
)";
  officev1::StreamOptions extras;
  extras.set_vector_format(officev1::PAGE_VECTOR_FORMAT_SVG);
  std::vector<std::string> payloads;
  auto outcome = run_with_extras("pages", "fods", tall_sheet, extras, &payloads,
                                 "1");
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "tall sheet svg render ok: " + outcome.detail);
  PagesRun run = fold_pages(payloads);
  require(run.pages.size() == 1, "tall sheet emits its one page");
  const std::string& svg = run.pages[0].png();
  require(svg.contains("data:image/png;base64,"),
          "spreadsheet svg pages take the raster fallback");
  auto attribute = [&](const std::string& name) {
    const std::string key = " " + name + "=\"";
    size_t at = svg.find(key);
    require(at != std::string::npos, "svg wrapper carries " + name);
    return std::atoi(svg.c_str() + at + key.size());
  };
  const int width = attribute("width");
  const int height = attribute("height");
  require(height > width, "the tall sheet stays tall, got " +
                              std::to_string(width) + "x" +
                              std::to_string(height));
  require(width <= 2048 && height <= 2048,
          "the fallback raster obeys the per-side bound, got " +
              std::to_string(width) + "x" + std::to_string(height));

  // A fallback raster that fails to encode is a failed render, never an
  // SVG wrapper around an empty image sent as a good page.
  {
    FaultScope scope("svg-fallback-png-fails");
    std::vector<std::string> failed;
    auto broken = run_with_extras("pages", "fods", tall_sheet, extras, &failed,
                                  "1");
    require(broken.kind != grlibre::WorkerOutcome::Kind::kOk,
            "a fallback raster that will not encode fails the render");
    PagesRun broken_run = fold_pages(failed);
    require(broken_run.pages.empty() && !broken_run.got_status,
            "no page image and no status follow an encode failure, got "
                + std::to_string(broken_run.pages.size()) + " pages");
  }
}

// One text shape buried under `depth` nested groups, in a text document, a
// presentation, or a drawing, as flat ODF.
std::string nested_groups_document(const std::string& kind, int depth) {
  std::string groups;
  for (int i = 0; i < depth; i++) groups += "<draw:g>";
  groups += "<draw:rect svg:x=\"1cm\" svg:y=\"1cm\" svg:width=\"4cm\" "
            "svg:height=\"2cm\"><text:p>DEEP-LEAF</text:p></draw:rect>";
  for (int i = 0; i < depth; i++) groups += "</draw:g>";
  std::string body;
  std::string mimetype;
  if (kind == "text") {
    mimetype = "application/vnd.oasis.opendocument.text";
    // Only the outermost group carries the paragraph anchor.
    groups.replace(0, 8, "<draw:g text:anchor-type=\"paragraph\">");
    body = "<office:text><text:p>Anchor" + groups + "</text:p></office:text>";
  } else if (kind == "presentation") {
    mimetype = "application/vnd.oasis.opendocument.presentation";
    body = "<office:presentation><draw:page draw:name=\"page1\">" + groups +
           "</draw:page></office:presentation>";
  } else {
    mimetype = "application/vnd.oasis.opendocument.graphics";
    body = "<office:drawing><draw:page draw:name=\"page1\">" + groups +
           "</draw:page></office:drawing>";
  }
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 office:version="1.2" office:mimetype=")" +
         mimetype + "\"><office:body>" + body +
         "</office:body></office:document>\n";
}

// Shape-group recursion is capped: a shape buried past the cap is not
// reached and the stream says so once, while the same shape under fewer
// groups than the cap is extracted normally. Covers the three group walks:
// Writer draw-page shapes, presentation slide shapes, and drawing shapes.
void verify_shape_group_depth_is_capped() {
  struct Kind {
    std::string name;
    std::string extension;
    std::string parts;
  };
  const std::vector<Kind> kinds = {{"text", "fodt", "12"},
                                   {"presentation", "fodp", "11"},
                                   {"drawing", "fodg", "12"}};
  for (const Kind& kind : kinds) {
    for (int depth : {60, 80}) {
      std::vector<std::string> payloads;
      auto outcome =
          run_with_parts("pages", kind.extension,
                         nested_groups_document(kind.name, depth), kind.parts,
                         &payloads);
      const std::string what =
          kind.name + " with " + std::to_string(depth) + " nested groups";
      require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
              what + " renders ok: " + outcome.detail);
      bool reached_leaf = false;
      int capped_warnings = 0;
      officev1::StreamPagesResponse event;
      for (const std::string& payload : payloads) {
        require(event.ParseFromString(payload), what + " event parses");
        // Any typed event carrying the leaf's text means the walk got there.
        if ((event.has_shape() || event.has_slide_shape() ||
             event.has_drawing_shape()) &&
            event.DebugString().contains("DEEP-LEAF")) {
          reached_leaf = true;
        }
        if (event.has_status()) {
          for (const std::string& warning : event.status().warnings()) {
            if (warning.contains("nested deeper than 64")) capped_warnings++;
          }
        }
      }
      if (depth < 64) {
        require(reached_leaf, what + ": the leaf under the cap is extracted");
        require(capped_warnings == 0, what + ": no cap warning under the cap");
      } else {
        require(!reached_leaf, what + ": the leaf past the cap is not reached");
        require(capped_warnings == 1,
                what + ": the cap is reported exactly once");
      }
    }
  }
}

// A text document carrying an embedded Basic library whose macro is bound
// to the document's load event: run, it appends a marker to the body
// text. Flat ODF, so the macro source sits in the fixture in plain sight.
// With macro execution switched on in the engine, the marker does appear
// in both the extracted text and the PDF, so the assertions below cannot
// pass vacuously on a fixture that never runs.
constexpr char kAutoRunMacroFodt[] = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:script="urn:oasis:names:tc:opendocument:xmlns:script:1.0"
 xmlns:ooo="http://openoffice.org/2004/office"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 xmlns:dom="http://www.w3.org/2001/xml-events"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:scripts>
  <office:script script:language="ooo:Basic">
   <ooo:libraries>
    <ooo:library-embedded ooo:name="Standard">
     <ooo:module ooo:name="AutoRun">
      <ooo:source-code>Sub OnLoadMarker
  ThisComponent.getText().getEnd().setString("MACRO-RAN")
End Sub
</ooo:source-code>
     </ooo:module>
    </ooo:library-embedded>
   </ooo:libraries>
  </office:script>
  <office:event-listeners>
   <script:event-listener script:language="ooo:script" script:event-name="dom:load"
    xlink:href="vnd.sun.star.script:Standard.AutoRun.OnLoadMarker?language=Basic&amp;location=document"/>
  </office:event-listeners>
 </office:scripts>
 <office:body>
  <office:text>
   <text:p>Macro carrier.</text:p>
  </office:text>
 </office:body>
</office:document>
)";

// Document macros never run: the load-event macro above must stay inert,
// in pages mode (whose typed extraction pumps the office core's event
// queue, where a posted load event would be dispatched) and in pdf mode.
void verify_document_macros_never_run() {
  {
    std::vector<std::string> payloads;
    auto outcome = run("pages", "fodt", kAutoRunMacroFodt, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "macro document renders ok: " + outcome.detail);
    PagesRun run_result = fold_pages(payloads);
    const std::string text = all_paragraph_text(run_result);
    require(text.contains("Macro carrier."), "the document body is extracted");
    require(!text.contains("MACRO-RAN"),
            "the load-event macro did not run, body: " + text);
  }
  {
    std::vector<std::string> payloads;
    auto outcome = run("pdf", "fodt", kAutoRunMacroFodt, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "macro document exports ok: " + outcome.detail);
    const std::string text = pdf_text(fold_pdf(payloads));
    require(text.contains("Macro carrier."), "the PDF carries the body");
    require(!text.contains("MACRO-RAN"),
            "the load-event macro did not run before export, text: " + text);
  }
}

// Listens on an ephemeral loopback port and counts the connections made to
// it, standing in for any host an uploaded document links to.
class ConnectionCounter {
 public:
  ConnectionCounter() {
    fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd_ >= 0, "listener socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0,
            "listener bind");
    require(::listen(fd_, 16) == 0, "listener listen");
    socklen_t length = sizeof addr;
    require(::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &length) == 0,
            "listener port");
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] {
      while (!stop_) {
        pollfd waiter{.fd = fd_, .events = POLLIN, .revents = 0};
        if (::poll(&waiter, 1, 50) <= 0) continue;
        int client = ::accept(fd_, nullptr, nullptr);
        if (client >= 0) {
          connections_++;
          ::close(client);
        }
      }
    });
  }
  ~ConnectionCounter() {
    stop_ = true;
    thread_.join();
    ::close(fd_);
  }
  int port() const { return port_; }
  int connections() const { return connections_; }

 private:
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> connections_{0};
  std::thread thread_;
};

// A document that links a picture from a web host must not make the worker
// fetch it: the worker runs inside the service's network, so a fetch would
// let an upload reach hosts behind it. Without the profile's referer block
// the office core requests the picture on every render of this fixture.
void verify_linked_resources_are_not_fetched() {
  ConnectionCounter counter;
  const std::string doc = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:p>A linked picture follows.<draw:frame draw:name="Linked" text:anchor-type="as-char" svg:width="2cm" svg:height="2cm"><draw:image xlink:href="http://127.0.0.1:)"
      + std::to_string(counter.port()) + R"(/probe.png" xlink:type="simple" xlink:show="embed" xlink:actuate="onLoad"/></draw:frame></text:p>
  </office:text>
 </office:body>
</office:document>
)";
  for (const std::string& mode : {std::string("pages"), std::string("pdf")}) {
    std::vector<std::string> payloads;
    auto outcome = run(mode, "fodt", doc, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            "the linked-picture document renders ok (" + mode + "): "
                + outcome.detail);
  }
  // Give a connection attempt that raced the worker's exit time to land.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  require(counter.connections() == 0,
          "the worker fetched a linked picture "
              + std::to_string(counter.connections()) + " time(s)");
}

// A picture whose graphic the office core cannot give (a linked file that
// is not there, a web link the profile blocks) is still a picture in the
// document. It must reach the caller as an EmbeddedImage at its place, with
// no bytes and an ExtractionGap naming the link, never be skipped with no
// event and no warning.
void verify_picture_without_graphic_is_reported() {
  const std::string link = "file:///nonexistent/grlibre-missing-picture.png";
  const std::string fodt = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 office:version="1.2"
 office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body>
  <office:text>
   <text:p>A missing picture follows.<draw:frame draw:name="Missing" text:anchor-type="as-char" svg:width="2cm" svg:height="2cm"><draw:image xlink:href=")"
      + link + R"(" xlink:type="simple" xlink:show="embed" xlink:actuate="onLoad"/></draw:frame></text:p>
  </office:text>
 </office:body>
</office:document>
)";
  const std::string fodg = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:xlink="http://www.w3.org/1999/xlink"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.graphics">
 <office:body><office:drawing>
  <draw:page draw:name="page1">
   <draw:frame draw:name="Missing" svg:x="2cm" svg:y="2cm" svg:width="2cm" svg:height="2cm"><draw:image xlink:href=")"
      + link + R"(" xlink:type="simple" xlink:show="embed" xlink:actuate="onLoad"/></draw:frame>
  </draw:page>
 </office:drawing></office:body>
</office:document>
)";
  for (const auto& [extension, doc] :
       {std::pair<const char*, const std::string*>{"fodt", &fodt},
        std::pair<const char*, const std::string*>{"fodg", &fodg}}) {
    const std::string name = extension;
    std::vector<std::string> payloads;
    auto outcome = run("pages", extension, *doc, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            name + ": a missing picture does not fail the render: "
                + outcome.detail);
    int images = 0;
    const officev1::EmbeddedImage* missing = nullptr;
    officev1::RenderStatus status;
    std::vector<officev1::StreamPagesResponse> events(payloads.size());
    for (size_t i = 0; i < payloads.size(); i++) {
      require(events[i].ParseFromString(payloads[i]), "pages event parses");
      if (events[i].has_embedded_image()) {
        images++;
        missing = &events[i].embedded_image();
      }
      if (events[i].has_status()) status = events[i].status();
    }
    require(images == 1 && missing != nullptr,
            name + ": the missing picture is still an image event, got "
                + std::to_string(images));
    require(missing->name() == "Missing" && missing->data().empty(),
            name + ": the event is the picture, with no bytes, got name "
                + missing->name() + " and "
                + std::to_string(missing->data().size()) + " bytes");
    require(missing->width_twips() > 0 && missing->height_twips() > 0,
            name + ": the event keeps the picture's size");
    require(missing->has_gap() &&
                gap_text(&missing->gap()).contains("has no graphic") &&
                gap_text(&missing->gap()).contains(link),
            name + ": the gap says why and names the link, got: "
                + gap_text(missing->has_gap() ? &missing->gap() : nullptr));
    require(status.incomplete_items() == 1,
            name + ": the picture is counted incomplete, got "
                + std::to_string(status.incomplete_items()));
  }

  // The office core handing back no graphic at all, on a slide (the third
  // picture walk): the slide picture still goes out, marked.
  std::vector<std::string> payloads;
  grlibre::WorkerOutcome outcome;
  {
    FaultScope scope("picture-graphic-missing");
    outcome = run("pages", "fodp", kTypedFodp, &payloads);
  }
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "fodp: a picture with no graphic does not fail the render: "
              + outcome.detail);
  int marked = 0;
  for (const std::string& payload : payloads) {
    officev1::StreamPagesResponse event;
    require(event.ParseFromString(payload), "pages event parses");
    if (!event.has_embedded_image()) continue;
    const officev1::EmbeddedImage& image = event.embedded_image();
    require(image.data().empty() && image.has_gap() &&
                gap_text(&image.gap()).contains("has no graphic"),
            "fodp: a slide picture with no graphic is marked, got "
                + std::to_string(image.data().size()) + " bytes and: "
                + gap_text(image.has_gap() ? &image.gap() : nullptr));
    marked++;
  }
  require(marked > 0, "fodp: the slide pictures are still image events");
}

// Embedded objects the walk used to miss in part. A chart whose category
// axis holds numbers (years) keeps them as category labels.
// An embedded workbook keeps every non-empty sheet, not just the first. An
// object inside a group shape on a drawing page is still found.
void verify_embedded_object_coverage() {
  const std::string math = R"(<draw:object>
   <math xmlns="http://www.w3.org/1998/Math/MathML" display="block">
    <semantics><mrow><mi>x</mi></mrow><annotation encoding="StarMath 5.0">x</annotation></semantics>
   </math>
  </draw:object>)";
  const std::string fodt = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 xmlns:chart="urn:oasis:names:tc:opendocument:xmlns:chart:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body><office:text>
  <text:p>Objects follow.</text:p>
  <text:p>The flat XML type detector matches any office:mimetype token in
   the first four thousand bytes of the file, so this filler paragraph
   keeps the nested objects' mimetypes beyond that window and the document
   reliably detected as text. It carries no assertions of its own; it only
   pads the byte offset of the objects below, which is why it rambles on
   for a few more words than any reasonable paragraph would otherwise need
   to, and then for a few more again, just to be safe about the window.</text:p>
  <text:p>The flat XML type detector matches any office:mimetype token in
   the first four thousand bytes of the file, so this filler paragraph
   keeps the nested objects' mimetypes beyond that window and the document
   reliably detected as text. It carries no assertions of its own; it only
   pads the byte offset of the objects below, which is why it rambles on
   for a few more words than any reasonable paragraph would otherwise need
   to, and then for a few more again, just to be safe about the window.</text:p>
  <text:p>The flat XML type detector matches any office:mimetype token in
   the first four thousand bytes of the file, so this filler paragraph
   keeps the nested objects' mimetypes beyond that window and the document
   reliably detected as text. It carries no assertions of its own; it only
   pads the byte offset of the objects below, which is why it rambles on
   for a few more words than any reasonable paragraph would otherwise need
   to, and then for a few more again, just to be safe about the window.</text:p>
  <text:p><draw:frame draw:name="Years" svg:width="8cm" svg:height="6cm"><draw:object>
   <office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.chart">
    <office:body><office:chart>
     <chart:chart chart:class="chart:bar">
      <chart:plot-area>
       <chart:axis chart:dimension="x" chart:name="primary-x"><chart:categories table:cell-range-address="local-table.$A$2:.$A$4"/></chart:axis>
       <chart:axis chart:dimension="y" chart:name="primary-y"/>
       <chart:series chart:values-cell-range-address="local-table.$B$2:.$B$4" chart:label-cell-address="local-table.$B$1"><chart:data-point chart:repeated="3"/></chart:series>
      </chart:plot-area>
      <table:table table:name="local-table">
       <table:table-header-columns><table:table-column/></table:table-header-columns>
       <table:table-columns><table:table-column/></table:table-columns>
       <table:table-header-rows>
        <table:table-row><table:table-cell/><table:table-cell office:value-type="string"><text:p>Sales</text:p></table:table-cell></table:table-row>
       </table:table-header-rows>
       <table:table-rows>
        <table:table-row><table:table-cell office:value-type="float" office:value="2020"><text:p>2020</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="1"><text:p>1</text:p></table:table-cell></table:table-row>
        <table:table-row><table:table-cell office:value-type="float" office:value="2021"><text:p>2021</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="2"><text:p>2</text:p></table:table-cell></table:table-row>
        <table:table-row><table:table-cell office:value-type="float" office:value="2022.5"><text:p>2022.5</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="3"><text:p>3</text:p></table:table-cell></table:table-row>
       </table:table-rows>
      </table:table>
     </chart:chart>
    </office:chart></office:body>
   </office:document>
  </draw:object></draw:frame></text:p>
  <text:p><draw:frame draw:name="Book" svg:width="6cm" svg:height="3cm"><draw:object>
   <office:document office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.spreadsheet">
    <office:body><office:spreadsheet>
     <table:table table:name="Summary">
      <table:table-row><table:table-cell office:value-type="string"><text:p>K</text:p></table:table-cell><table:table-cell office:value-type="float" office:value="7"><text:p>7</text:p></table:table-cell></table:table-row>
     </table:table>
     <table:table table:name="Empty"><table:table-row><table:table-cell/></table:table-row></table:table>
     <table:table table:name="Detail">
      <table:table-row><table:table-cell office:value-type="string"><text:p>M</text:p></table:table-cell></table:table-row>
      <table:table-row><table:table-cell office:value-type="string"><text:p>N</text:p></table:table-cell></table:table-row>
     </table:table>
    </office:spreadsheet></office:body>
   </office:document>
  </draw:object></draw:frame></text:p>
 </office:text></office:body>
</office:document>
)";
  std::vector<officev1::EmbeddedObject> objects;
  auto objects_of = [&](const char* extension, const std::string& doc) {
    std::vector<std::string> payloads;
    auto outcome = run("pages", extension, doc, &payloads);
    require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
            std::string(extension) + " renders ok: " + outcome.detail);
    objects.clear();
    for (const std::string& payload : payloads) {
      officev1::StreamPagesResponse event;
      require(event.ParseFromString(payload), "embedded event parses");
      if (event.has_embedded_object()) {
        objects.push_back(event.embedded_object());
      }
    }
  };

  objects_of("fodt", fodt);
  const officev1::EmbeddedObject* years = nullptr;
  const officev1::EmbeddedObject* book = nullptr;
  for (const officev1::EmbeddedObject& object : objects) {
    if (object.name() == "Years") years = &object;
    if (object.name() == "Book") book = &object;
  }
  require(years != nullptr && book != nullptr,
          "both embedded objects are found, got "
              + std::to_string(objects.size()));
  const officev1::EmbeddedChart& chart = years->chart();
  std::string categories;
  for (const std::string& category : chart.categories()) {
    categories += category + ";";
  }
  require(categories == "2020;2021;2022.5;",
          "numeric categories are kept as their text, got: " + categories);

  std::string sheets;
  for (const officev1::EmbeddedSheet& sheet : book->inner_sheets()) {
    sheets += sheet.name() + "=" + std::to_string(sheet.table().rows()) + "x"
              + std::to_string(sheet.table().columns()) + ";";
  }
  require(sheets == "Summary=1x2;Detail=2x1;",
          "every non-empty sheet of the embedded workbook is kept, got: "
              + sheets);
  require(book->inner_table().rows() == 1 &&
              book->inner_table().columns() == 2,
          "inner_table stays the first non-empty sheet");

  const std::string fodg = R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0"
 xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.graphics">
 <office:body><office:drawing>
  <draw:page draw:name="page1">
   <draw:frame draw:name="Loose" svg:x="1cm" svg:y="1cm" svg:width="3cm" svg:height="1cm">)"
      + math + R"(</draw:frame>
   <draw:g draw:name="Caption">
    <draw:rect draw:name="Box" svg:x="1cm" svg:y="4cm" svg:width="4cm" svg:height="1cm"/>
    <draw:frame draw:name="Grouped" svg:x="1cm" svg:y="6cm" svg:width="3cm" svg:height="1cm">)"
      + math + R"(</draw:frame>
   </draw:g>
  </draw:page>
 </office:drawing></office:body>
</office:document>
)";
  objects_of("fodg", fodg);
  std::string names;
  for (const officev1::EmbeddedObject& object : objects) {
    names += object.name() + ";";
  }
  require(names == "Loose;Grouped;",
          "an embedded object inside a group shape is found, got: " + names);
}

int main() {
  if (!std::filesystem::exists(lo_install_path())) {
    std::println(stderr, "SKIP: no LibreOffice at {}", lo_install_path());
    return 77;
  }
  verify_text_pages();
  verify_csv_is_spreadsheet();
  verify_tsv_is_spreadsheet();
  verify_pdf_mode();
  verify_pdf_chunk_streaming();
  verify_typed_content();
  verify_field_and_structure_content();
  verify_table_grid_from_column_separators();
  verify_header_objects_are_flagged();
  verify_typed_spreadsheet();
  verify_draw_shapes();
  verify_typed_presentation();
  verify_part_selection();
  verify_document_category();
  verify_characters_are_counted_from_the_text();
  verify_dates_before_1970();
  verify_embedded_objects();
  verify_embedded_object_coverage();
  verify_line_rects();
  verify_docling_mapping();
  verify_marks_content();
  verify_work_dir_stays_documentless();
  verify_disk_work_dir_is_refused();
  verify_corrupt_zip_is_load_failure();
  verify_xlsx_note_text();
  verify_relative_links_name_no_work_dir();
  verify_broken_package_needs_repair_opt_in();
  verify_encrypted_document_passwords();
  verify_html_renders_and_exits_promptly();
  verify_stream_option_extras();
  verify_all_but_pages_token();
  verify_failed_extraction_fails_the_render();
  verify_cut_short_items_carry_a_gap();
  verify_redact_spans_change_pages();
  verify_pdf_redaction_removes_text();
  verify_redaction_removes_text_everywhere();
  verify_redaction_fails_closed();
  verify_redaction_drops_shape_text_links();
  verify_redaction_rewrites_list_labels();
  verify_redaction_reaches_every_object();
  verify_pdf_page_range();
  verify_pdf_skip_hidden();
  verify_sheet_visibility_and_used_range();
  verify_unreadable_parts_refuse_the_options();
  verify_skip_hidden_keeps_sheet_ordinals();
  verify_notes_pages();
  verify_tracked_change_display();
  verify_per_page_style();
  verify_options_are_applied_or_refused();
  verify_svg_fallback_raster_is_clamped();
  verify_shape_group_depth_is_capped();
  verify_document_macros_never_run();
  verify_linked_resources_are_not_fetched();
  verify_picture_without_graphic_is_reported();
  verify_sheet_chart_is_one_picture();
  verify_sheet_table_starts_at_used_range();
  verify_death_before_status_is_crash();
  verify_hung_worker_is_killed_at_deadline();
  verify_eof_without_exit_is_reaped();
  std::println("worker-render-test passed");
  return 0;
}
